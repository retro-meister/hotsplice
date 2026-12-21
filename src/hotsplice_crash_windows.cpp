// Crash recovery on Windows. An exception handler catches the fault on the crashing thread and asks what to do: skip
// the instruction, switch it off, return from the function, or let the crash happen. Reloads keep working
// meanwhile, so the usual use is: crash, fix the code, save, then leave the function and carry on.

static Hotsplice_Crash_Fn *crash_handler;
static void *crash_user;
static void *crash_installed;
static HOTSPLICE_THREAD_LOCAL bool crash_being_handled;

// The name of the function containing an address, or nullptr. Walks the whole table; crashes are rare.
static const char *crash_function_name(u64 address)
{
    // Windows knows where every function that has a stack frame starts. Then only a symbol at that exact place is
    // the right one; the nearest symbol below could be a neighbour hotsplice does know, in code it has no names for.
    DWORD64 image_base = 0;
    RUNTIME_FUNCTION *function = RtlLookupFunctionEntry(address, &image_base, nullptr);
    u64 start = function ? image_base + function->BeginAddress : 0;
    const char *name = nullptr;
    u64 best = 0;
    for (u32 i = 0; i < program_symbols.symbols.count; i++)
    {
        const Symbol *symbol = &program_symbols.symbols.data[i];
        if (symbol->kind != SYMBOL_FUNCTION)
            continue;
        for (u32 e = 0; e < symbol->entries.count; e++)
        {
            u64 entry = symbol->entries.data[e];
            if (start ? entry != start : !(entry <= address && entry > best && address - entry < (1u << 20)))
                continue;
            best = entry;
            name = symbol->name;
        }
    }
    return name;
}

// Prints a function's name. A C++ name is stored the way the linker sees it, "?update@Player@@QEAAXH@Z"; the
// readable part is everything up to "@@", innermost name first.
static void crash_print_name(const char *name)
{
    const char *end = name && name[0] == '?' ? strstr(name, "@@") : nullptr;
    if (!end || name[1] == '?')
    {
        fprintf(stderr, "%s", name ? name : "(unknown)");
        return;
    }
    for (const char *part_end = end; part_end > name + 1;)
    {
        const char *part = part_end;
        while (part > name + 1 && part[-1] != '@')
            part--;
        fprintf(stderr, "%s%.*s", part_end == end ? "" : "::", (int)(part_end - part), part);
        part_end = part > name + 1 ? part - 1 : part;
    }
}

// Steps `context` from a function to its caller: the stack pointer, the return address and the registers the
// function had saved, as the tables the compiler writes for every function say. Returns false at the end of the
// stack.
static bool crash_unwind(CONTEXT *context)
{
    DWORD64 image_base = 0;
    RUNTIME_FUNCTION *function = RtlLookupFunctionEntry(context->Rip, &image_base, nullptr);
    if (function)
    {
        void *handler_data = nullptr;
        DWORD64 establisher = 0;
        RtlVirtualUnwind(UNW_FLAG_NHANDLER, image_base, context->Rip, function, context, &handler_data, &establisher, nullptr);
    }
    else
    {
        // A function without a table never moves the stack pointer: the return address is on top.
        if (!context->Rsp || (context->Rsp & 7))
            return false;
        context->Rip = *(const u64 *)context->Rsp;
        context->Rsp += 8;
    }
    return context->Rip != 0;
}

// The built-in handler: describes the crash on the console and reads one key. Without a console, or with the
// environment variable HOTSPLICE_CRASH_ACTION set (skip, disable, leave or pass), it does not ask.
static Hotsplice_Crash_Action crash_prompt(void *, const Hotsplice_Crash *crash)
{
    static const char *const kinds[] = {"bad memory access", "illegal instruction", "arithmetic error", "trap"};
    fprintf(stderr, "\n[hotsplice] Crash: %s at address %p\n", kinds[crash->kind], (void *)crash->fault_address);
    for (u32 i = 0; i < crash->frame_count; i++)
    {
        fprintf(stderr, "[hotsplice]   %s ", i ? "called from" : "in");
        crash_print_name(crash_function_name(crash->frames[i]));
        fprintf(stderr, "\n");
    }
    const char *preset = getenv("HOTSPLICE_CRASH_ACTION");
    HANDLE console = preset ? INVALID_HANDLE_VALUE
                            : CreateFileW(L"CONIN$", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                                          OPEN_EXISTING, 0, nullptr);
    if (preset || console == INVALID_HANDLE_VALUE)
    {
        if (preset && str_eq(preset, "skip"))
            return HOTSPLICE_CRASH_SKIP_INSTRUCTION;
        if (preset && str_eq(preset, "disable"))
            return HOTSPLICE_CRASH_DISABLE_INSTRUCTION;
        if (preset && str_eq(preset, "leave"))
            return HOTSPLICE_CRASH_LEAVE_FUNCTION;
        return HOTSPLICE_CRASH_PASS;
    }
    fprintf(stderr, "[hotsplice] You can fix the code and save now; it will be reloaded. Then choose:\n"
                    "[hotsplice]   l  leave the function    s  skip the instruction    d  disable the instruction    c  crash\n"
                    "[hotsplice] > ");
    Hotsplice_Crash_Action action = HOTSPLICE_CRASH_PASS;
    for (bool chosen = false; !chosen;)
    {
        // Keep applying reloads while waiting, without running the user's event code on a crashed thread.
        ctx.quiet = true;
        apply_ready();
        ctx.quiet = false;
        if (WaitForSingleObject(console, 100) != WAIT_OBJECT_0)
            continue;
        INPUT_RECORD input;
        DWORD count = 0;
        if (!ReadConsoleInputW(console, &input, 1, &count) || !count)
            break;
        if (input.EventType != KEY_EVENT || !input.Event.KeyEvent.bKeyDown)
            continue;
        wchar_t key = input.Event.KeyEvent.uChar.UnicodeChar;
        chosen = true;
        if (key == L'l')
            action = HOTSPLICE_CRASH_LEAVE_FUNCTION;
        else if (key == L's')
            action = HOTSPLICE_CRASH_SKIP_INSTRUCTION;
        else if (key == L'd')
            action = HOTSPLICE_CRASH_DISABLE_INSTRUCTION;
        else if (key != L'c')
            chosen = false;
    }
    fprintf(stderr, "\n");
    CloseHandle(console);
    return action;
}

// Windows calls this for every exception in the program, before the program's own handlers see it.
static LONG CALLBACK crash_exception(EXCEPTION_POINTERS *exception)
{
    const EXCEPTION_RECORD *record = exception->ExceptionRecord;
    CONTEXT *context = exception->ContextRecord;
    Hotsplice_Crash crash = {};
    switch (record->ExceptionCode)
    {
    case EXCEPTION_ACCESS_VIOLATION:
    case EXCEPTION_IN_PAGE_ERROR:
    case EXCEPTION_DATATYPE_MISALIGNMENT:
    case EXCEPTION_ARRAY_BOUNDS_EXCEEDED:
        crash.kind = HOTSPLICE_CRASH_BAD_ACCESS;
        break;
    case EXCEPTION_ILLEGAL_INSTRUCTION:
    case EXCEPTION_PRIV_INSTRUCTION:
        crash.kind = HOTSPLICE_CRASH_ILLEGAL_INSTRUCTION;
        break;
    case EXCEPTION_INT_DIVIDE_BY_ZERO:
    case EXCEPTION_INT_OVERFLOW:
    case EXCEPTION_FLT_DIVIDE_BY_ZERO:
    case EXCEPTION_FLT_INVALID_OPERATION:
    case EXCEPTION_FLT_OVERFLOW:
    case EXCEPTION_FLT_UNDERFLOW:
    case EXCEPTION_FLT_DENORMAL_OPERAND:
    case EXCEPTION_FLT_INEXACT_RESULT:
    case EXCEPTION_FLT_STACK_CHECK:
        crash.kind = HOTSPLICE_CRASH_ARITHMETIC;
        break;
    case EXCEPTION_BREAKPOINT:
        crash.kind = HOTSPLICE_CRASH_TRAP;
        break;
    default:
        // Not a crash: C++ exceptions, messages for a debugger and the like also pass through here. A stack
        // overflow is left alone too, because there is no stack left to handle it on.
        return EXCEPTION_CONTINUE_SEARCH;
    }
    // A fault inside the handler itself must not start it again.
    if (crash_being_handled)
        return EXCEPTION_CONTINUE_SEARCH;
    crash_being_handled = true;

    crash.instruction = (uintptr_t)context->Rip;
    crash.fault_address = (uintptr_t)record->ExceptionAddress;
    if ((record->ExceptionCode == EXCEPTION_ACCESS_VIOLATION || record->ExceptionCode == EXCEPTION_IN_PAGE_ERROR) &&
        record->NumberParameters >= 2)
        crash.fault_address = (uintptr_t)record->ExceptionInformation[1];
    uintptr_t frames[64];
    u32 frame_count = 0;
    CONTEXT walk = *context;
    do
        frames[frame_count++] = (uintptr_t)walk.Rip;
    while (frame_count < 64 && crash_unwind(&walk));
    crash.frames = frames;
    crash.frame_count = frame_count;
    crash.function = crash_function_name(crash.instruction);

    Hotsplice_Crash_Action action = (crash_handler ? crash_handler : crash_prompt)(crash_user, &crash);
    bool handled = false;
    if (action == HOTSPLICE_CRASH_SKIP_INSTRUCTION || action == HOTSPLICE_CRASH_DISABLE_INSTRUCTION)
    {
        // Windows reports a breakpoint at the breakpoint instruction itself, so a trap is skipped like any other.
        u32 length = arch_instruction_length((const u8 *)crash.instruction);
        if (action == HOTSPLICE_CRASH_DISABLE_INSTRUCTION && length && length <= 16)
        {
            Code_Write write = {crash.instruction, length, {}};
            arch_fill_no_ops(write.bytes, length);
            handled = os_write_code(&write, 1);
        }
        else if (length)
        {
            context->Rip += length;
            handled = true;
        }
    }
    else if (action == HOTSPLICE_CRASH_LEAVE_FUNCTION)
    {
        // Continue in the caller as if the function had returned zero, whatever type it returns.
        CONTEXT caller = *context;
        if (crash_unwind(&caller))
        {
            *context = caller;
            context->Rax = 0;
            memset(&context->Xmm0, 0, sizeof(context->Xmm0));
            handled = true;
        }
    }
    crash_being_handled = false;
    return handled ? EXCEPTION_CONTINUE_EXECUTION : EXCEPTION_CONTINUE_SEARCH;
}

extern "C" bool hotsplice_install_crash_handler(Hotsplice_Crash_Fn *handler, void *user)
{
    crash_handler = handler;
    crash_user = user;
    if (crash_installed)
        return true;
    // Last in line, so that anything else in the program that handles exceptions this way goes first.
    crash_installed = AddVectoredExceptionHandler(0, crash_exception);
    return crash_installed != nullptr;
}
