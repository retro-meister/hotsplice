// Crash recovery on macOS and Linux. A signal handler catches the fault on the crashing thread and asks what to
// do: skip the instruction, switch it off, return from the function, or let the crash happen. Reloads keep working
// meanwhile, so the usual use is: crash, fix the code, save, then leave the function and carry on.

#include <poll.h>

#ifdef __APPLE__
#include <libunwind.h>
#include <sys/ucontext.h>
#else
#include <ucontext.h>
#include <unwind.h>
#endif

static Hotsplice_Crash_Fn *crash_handler;
static void *crash_user;
static struct sigaction crash_previous[32];
static bool crash_installed;

// The registers of the crashed thread that recovery reads and changes.
struct Crash_Registers
{
    u64 *instruction;
    u64 *frame;
    u64 *stack;
    u64 *result;
    u64 *link; // arm64 only: where a return goes.
};

static Crash_Registers crash_registers(ucontext_t *context)
{
    Crash_Registers registers = {};
#if defined(__APPLE__) && defined(__aarch64__)
    registers.instruction = (u64 *)&context->uc_mcontext->__ss.__pc;
    registers.frame = (u64 *)&context->uc_mcontext->__ss.__fp;
    registers.stack = (u64 *)&context->uc_mcontext->__ss.__sp;
    registers.result = (u64 *)&context->uc_mcontext->__ss.__x[0];
    registers.link = (u64 *)&context->uc_mcontext->__ss.__lr;
#elif defined(__APPLE__)
    registers.instruction = (u64 *)&context->uc_mcontext->__ss.__rip;
    registers.frame = (u64 *)&context->uc_mcontext->__ss.__rbp;
    registers.stack = (u64 *)&context->uc_mcontext->__ss.__rsp;
    registers.result = (u64 *)&context->uc_mcontext->__ss.__rax;
#elif defined(__aarch64__)
    registers.instruction = (u64 *)&context->uc_mcontext.pc;
    registers.frame = (u64 *)&context->uc_mcontext.regs[29];
    registers.stack = (u64 *)&context->uc_mcontext.sp;
    registers.result = (u64 *)&context->uc_mcontext.regs[0];
    registers.link = (u64 *)&context->uc_mcontext.regs[30];
#else
    registers.instruction = (u64 *)&context->uc_mcontext.gregs[REG_RIP];
    registers.frame = (u64 *)&context->uc_mcontext.gregs[REG_RBP];
    registers.stack = (u64 *)&context->uc_mcontext.gregs[REG_RSP];
    registers.result = (u64 *)&context->uc_mcontext.gregs[REG_RAX];
#endif
    return registers;
}

// The name of the function containing an address, or nullptr. Walks the whole table; crashes are rare.
static const char *crash_function_name(u64 address)
{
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
            if (entry <= address && entry > best && address - entry < (1u << 20))
            {
                best = entry;
                name = symbol->name;
            }
        }
    }
#ifdef __APPLE__
    if (name && name[0] == '_')
        name++;
#endif
    return name;
}

#if defined(__linux__) && defined(__x86_64__)
// What the compiler's unwind tables say about the crashed thread's stack: the functions on it, and the state the
// caller of the crashing function would be in had that function returned.
struct Crash_Unwind
{
    u64 crash_instruction;
    bool found;        // The walk reached the crashing function.
    bool caller_known; // The fields below are filled in.
    u64 caller_stack, caller_instruction;
    u64 caller_saved[6]; // rbx, rbp, r12..r15
    uintptr_t frames[64];
    u32 frame_count;
};

static _Unwind_Reason_Code crash_unwind_step(struct _Unwind_Context *step, void *raw)
{
    Crash_Unwind *unwind = (Crash_Unwind *)raw;
    u64 instruction = (u64)_Unwind_GetIP(step);
    if (!unwind->found)
    {
        // Frames of the signal handler come first. The crashing function is the one stopped at the very
        // instruction the signal reported.
        if (instruction != unwind->crash_instruction)
            return _URC_NO_REASON;
        unwind->found = true;
    }
    else if (!unwind->caller_known)
    {
        // At each step the unwinder describes a function as it will be when the call it made returns: where it
        // continues, its stack pointer (which the unwinder calls the frame address) and its saved registers.
        static const int saved_registers[6] = {3, 6, 12, 13, 14, 15}; // DWARF numbers of rbx, rbp, r12..r15
        for (int i = 0; i < 6; i++)
            unwind->caller_saved[i] = (u64)_Unwind_GetGR(step, saved_registers[i]);
        unwind->caller_stack = (u64)_Unwind_GetCFA(step);
        unwind->caller_instruction = instruction;
        unwind->caller_known = instruction != 0;
    }
    if (!instruction || unwind->frame_count == 64)
        return _URC_END_OF_STACK;
    unwind->frames[unwind->frame_count++] = (uintptr_t)instruction;
    return _URC_NO_REASON;
}

static Crash_Unwind crash_unwind;
#endif

// Makes the crashed thread continue as if the current function had returned zero. The registers the function had
// saved are restored from the compiler's unwind tables (the system unwinder on macOS, the C++ runtime's on Linux).
// Failing that the frame pointer is followed, which is right for unoptimized code built with frame pointers.
static bool crash_leave_function(ucontext_t *context)
{
    Crash_Registers registers = crash_registers(context);
#if defined(__linux__) && defined(__x86_64__)
    if (crash_unwind.caller_known)
    {
        static const int saved_registers[6] = {REG_RBX, REG_RBP, REG_R12, REG_R13, REG_R14, REG_R15};
        for (int i = 0; i < 6; i++)
            context->uc_mcontext.gregs[saved_registers[i]] = (greg_t)crash_unwind.caller_saved[i];
        *registers.stack = crash_unwind.caller_stack;
        *registers.instruction = crash_unwind.caller_instruction;
        *registers.result = 0;
        return true;
    }
#endif
#if defined(__APPLE__) && defined(__aarch64__)
    unw_context_t unwind_context;
    memset(&unwind_context, 0, sizeof(unwind_context));
    // The unwinder's register block starts with x0..x28, fp, lr, sp, pc: the same order the kernel uses.
    memcpy(&unwind_context, &context->uc_mcontext->__ss, 33 * sizeof(u64));
    for (int i = 8; i < 16; i++)
        memcpy((u8 *)&unwind_context + 0x110 + i * 8, &context->uc_mcontext->__ns.__v[i], 8);
    unw_cursor_t cursor;
    if (unw_init_local(&cursor, &unwind_context) == 0 && unw_step(&cursor) > 0)
    {
        unw_word_t value;
        for (int i = 19; i <= 28; i++)
            if (unw_get_reg(&cursor, UNW_ARM64_X0 + i, &value) == 0)
                context->uc_mcontext->__ss.__x[i] = value;
        unw_word_t frame, stack, instruction;
        if (unw_get_reg(&cursor, UNW_ARM64_FP, &frame) == 0 && unw_get_reg(&cursor, UNW_REG_SP, &stack) == 0 &&
            unw_get_reg(&cursor, UNW_REG_IP, &instruction) == 0 && instruction)
        {
            *registers.frame = frame;
            *registers.stack = stack;
            *registers.instruction = instruction;
            *registers.link = instruction;
            *registers.result = 0;
            return true;
        }
    }
#endif
    u64 frame = *registers.frame;
    if (!frame || (frame & 7))
        return false;
    const u64 *record = (const u64 *)frame; // {caller's frame pointer, return address}
    *registers.instruction = record[1];
    *registers.stack = frame + 16;
    *registers.frame = record[0];
    if (registers.link)
        *registers.link = record[1];
    *registers.result = 0;
    return true;
}

// The built-in handler: describes the crash on the terminal and reads one key. With no terminal, or with the
// environment variable HOTSPLICE_CRASH_ACTION set (skip, disable, leave or pass), it does not ask.
static Hotsplice_Crash_Action crash_prompt(void *, const Hotsplice_Crash *crash)
{
    static const char *const kinds[] = {"bad memory access", "illegal instruction", "arithmetic error", "trap"};
    fprintf(stderr, "\n[hotsplice] Crash: %s at address %p\n", kinds[crash->kind], (void *)crash->fault_address);
    for (u32 i = 0; i < crash->frame_count; i++)
    {
        const char *name = crash_function_name(crash->frames[i]);
        fprintf(stderr, "[hotsplice]   %s %s\n", i ? "called from" : "in", name ? name : "(unknown)");
    }
    const char *preset = getenv("HOTSPLICE_CRASH_ACTION");
    int terminal = preset ? -1 : open("/dev/tty", O_RDONLY);
    if (preset || terminal < 0)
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
    for (;;)
    {
        // Keep applying reloads while waiting, without running the user's event code on a crashed thread.
        ctx.quiet = true;
        apply_ready();
        ctx.quiet = false;
        struct pollfd wait = {terminal, POLLIN, 0};
        if (poll(&wait, 1, 100) <= 0)
            continue;
        char key = 0;
        if (read(terminal, &key, 1) != 1)
            break;
        if (key == 'l')
            action = HOTSPLICE_CRASH_LEAVE_FUNCTION;
        else if (key == 's')
            action = HOTSPLICE_CRASH_SKIP_INSTRUCTION;
        else if (key == 'd')
            action = HOTSPLICE_CRASH_DISABLE_INSTRUCTION;
        else if (key != 'c')
            continue;
        break;
    }
    close(terminal);
    return action;
}

static void crash_signal(int signal_number, siginfo_t *info, void *raw_context)
{
    ucontext_t *context = (ucontext_t *)raw_context;
    Crash_Registers registers = crash_registers(context);

    Hotsplice_Crash crash = {};
    crash.kind = signal_number == SIGILL   ? HOTSPLICE_CRASH_ILLEGAL_INSTRUCTION
                 : signal_number == SIGFPE ? HOTSPLICE_CRASH_ARITHMETIC
                 : signal_number == SIGTRAP ? HOTSPLICE_CRASH_TRAP
                                            : HOTSPLICE_CRASH_BAD_ACCESS;
    crash.instruction = (uintptr_t)*registers.instruction;
    crash.fault_address = (uintptr_t)info->si_addr;
    uintptr_t frames[64];
    u32 frame_count = 0;
    frames[frame_count++] = crash.instruction;
    u64 frame = *registers.frame;
#if defined(__linux__) && defined(__x86_64__)
    memset(&crash_unwind, 0, sizeof(crash_unwind));
    crash_unwind.crash_instruction = crash.instruction;
    _Unwind_Backtrace(crash_unwind_step, &crash_unwind);
    if (crash_unwind.found)
    {
        frame_count = crash_unwind.frame_count;
        memcpy(frames, crash_unwind.frames, frame_count * sizeof(frames[0]));
        frame = 0; // The list is complete; no need to follow frame pointers.
    }
#endif
    while (frame && !(frame & 7) && frame_count < 64)
    {
        const u64 *record = (const u64 *)frame;
        if (!record[1] || record[0] <= frame)
        {
            if (record[1])
                frames[frame_count++] = (uintptr_t)record[1];
            break;
        }
        frames[frame_count++] = (uintptr_t)record[1];
        frame = record[0];
    }
    crash.frames = frames;
    crash.frame_count = frame_count;
    crash.function = crash_function_name(crash.instruction);

    Hotsplice_Crash_Action action = (crash_handler ? crash_handler : crash_prompt)(crash_user, &crash);
    bool handled = false;
    if (action == HOTSPLICE_CRASH_SKIP_INSTRUCTION || action == HOTSPLICE_CRASH_DISABLE_INSTRUCTION)
    {
        bool already_past = crash.kind == HOTSPLICE_CRASH_TRAP && ARCH_TRAP_REPORTS_NEXT_INSTRUCTION;
        u32 length = already_past ? 0 : arch_instruction_length((const u8 *)crash.instruction);
        if (action == HOTSPLICE_CRASH_DISABLE_INSTRUCTION && length && length <= 16)
        {
            Code_Write write = {crash.instruction, length, {}};
            arch_fill_no_ops(write.bytes, length);
            handled = os_write_code(&write, 1);
        }
        else if (length || already_past)
        {
            *registers.instruction += length;
            handled = true;
        }
    }
    else if (action == HOTSPLICE_CRASH_LEAVE_FUNCTION)
        handled = crash_leave_function(context);
    if (handled)
        return;

    // Not handled: hand the signal back to whoever had it before and let the fault happen again.
    sigaction(signal_number, &crash_previous[signal_number], nullptr);
    if (crash.kind == HOTSPLICE_CRASH_TRAP && ARCH_TRAP_REPORTS_NEXT_INSTRUCTION)
        raise(signal_number);
}

extern "C" bool hotsplice_install_crash_handler(Hotsplice_Crash_Fn *handler, void *user)
{
    crash_handler = handler;
    crash_user = user;
    if (crash_installed)
        return true;
    // A separate stack, so a stack overflow can still be reported.
    stack_t stack = {};
    stack.ss_size = 256 * 1024;
    stack.ss_sp = mem_alloc(stack.ss_size);
    sigaltstack(&stack, nullptr);
    struct sigaction action = {};
    action.sa_sigaction = crash_signal;
    action.sa_flags = SA_SIGINFO | SA_ONSTACK | SA_NODEFER;
    sigemptyset(&action.sa_mask);
    const int signals[] = {SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGTRAP};
    bool ok = true;
    for (int i = 0; i < 5; i++)
        ok = sigaction(signals[i], &action, &crash_previous[signals[i]]) == 0 && ok;
    crash_installed = ok;
    return ok;
}
