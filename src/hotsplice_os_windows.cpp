// What hotsplice needs from the operating system on Windows:
// files, time, threads, child processes, loading libraries and writing into code.
//
// Paths are UTF-8 on the way in and out, with either kind of slash on the way in and forward slashes on the way out.

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <process.h>

static wchar_t *os_wide(const char *text)
{
    int count = MultiByteToWideChar(CP_UTF8, 0, text, -1, nullptr, 0);
    wchar_t *wide = (wchar_t *)mem_alloc(sizeof(wchar_t) * ((size_t)count + 1));
    MultiByteToWideChar(CP_UTF8, 0, text, -1, wide, count);
    return wide;
}

static char *os_utf8(const wchar_t *wide)
{
    int count = WideCharToMultiByte(CP_UTF8, 0, wide, -1, nullptr, 0, nullptr, nullptr);
    char *text = (char *)mem_alloc((size_t)count + 1);
    WideCharToMultiByte(CP_UTF8, 0, wide, -1, text, count, nullptr, nullptr);
    return text;
}

// A path the way Win32 wants it: UTF-16 with backslashes.
static wchar_t *os_wide_path(const char *path)
{
    wchar_t *wide = os_wide(path);
    for (wchar_t *c = wide; *c; c++)
        if (*c == L'/')
            *c = L'\\';
    return wide;
}

// What Windows has to say about an error code, without the line break it ends with.
static char *os_error_text(DWORD code)
{
    wchar_t wide[512];
    DWORD length = FormatMessageW(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, nullptr, code, 0, wide, 512, nullptr);
    while (length && (wide[length - 1] == L'\n' || wide[length - 1] == L'\r' || wide[length - 1] == L' '))
        length--;
    wide[length] = 0;
    if (!length)
        return str_printf("error %lu", (unsigned long)code);
    return os_utf8(wide);
}

// Milliseconds that never go backwards. They count from a date rather than from when Windows started, because
// hotsplice also names its files after the time a run began, and two runs must not come out the same.
static u64 os_now_ms()
{
    static u64 offset;
    if (!offset)
    {
        FILETIME now;
        GetSystemTimeAsFileTime(&now);
        offset = (((u64)now.dwHighDateTime << 32) | now.dwLowDateTime) / 10000 - GetTickCount64();
    }
    return GetTickCount64() + offset;
}

static void os_sleep_ms(u32 milliseconds)
{
    Sleep(milliseconds);
}

// Modification time in nanoseconds, or 0 if the file is missing.
static u64 os_file_time(const char *path)
{
    wchar_t *wide = os_wide_path(path);
    WIN32_FILE_ATTRIBUTE_DATA info;
    BOOL found = GetFileAttributesExW(wide, GetFileExInfoStandard, &info);
    free(wide);
    if (!found)
        return 0;
    return (((u64)info.ftLastWriteTime.dwHighDateTime << 32) | info.ftLastWriteTime.dwLowDateTime) * 100;
}

static bool os_file_exists(const char *path)
{
    wchar_t *wide = os_wide_path(path);
    DWORD attributes = GetFileAttributesW(wide);
    free(wide);
    return attributes != INVALID_FILE_ATTRIBUTES;
}

static void os_delete_file(const char *path)
{
    wchar_t *wide = os_wide_path(path);
    DeleteFileW(wide);
    free(wide);
}

// The names of the files in a folder, without the folder.
static void os_list_folder(const char *path, Array<char *> *names)
{
    char *pattern = str_printf("%s/*", path);
    wchar_t *wide = os_wide_path(pattern);
    WIN32_FIND_DATAW found;
    HANDLE search = FindFirstFileW(wide, &found);
    free(wide);
    free(pattern);
    if (search == INVALID_HANDLE_VALUE)
        return;
    do
    {
        if (found.cFileName[0] != L'.')
            array_push(names, os_utf8(found.cFileName));
    } while (FindNextFileW(search, &found));
    FindClose(search);
}

// Opens a file without getting in the way of whoever else has it open: compilers, editors and debuggers do.
static HANDLE os_open_for_reading(const char *path)
{
    wchar_t *wide = os_wide_path(path);
    HANDLE file = CreateFileW(wide, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                              FILE_ATTRIBUTE_NORMAL, nullptr);
    free(wide);
    return file;
}

static bool os_read_file(const char *path, u8 **data, size_t *size)
{
    HANDLE file = os_open_for_reading(path);
    if (file == INVALID_HANDLE_VALUE)
        return false;
    LARGE_INTEGER length;
    if (!GetFileSizeEx(file, &length))
    {
        CloseHandle(file);
        return false;
    }
    *data = (u8 *)mem_alloc((size_t)length.QuadPart + 1);
    *size = 0;
    while (*size < (size_t)length.QuadPart)
    {
        size_t left = (size_t)length.QuadPart - *size;
        DWORD count = 0;
        if (!ReadFile(file, *data + *size, left > (1u << 30) ? (1u << 30) : (DWORD)left, &count, nullptr) || !count)
            break;
        *size += count;
    }
    CloseHandle(file);
    return *size == (size_t)length.QuadPart;
}

static bool os_write_file(const char *path, const void *data, size_t size)
{
    wchar_t *wide = os_wide_path(path);
    HANDLE file = CreateFileW(wide, GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    free(wide);
    if (file == INVALID_HANDLE_VALUE)
        return false;
    size_t written = 0;
    while (written < size)
    {
        size_t left = size - written;
        DWORD count = 0;
        if (!WriteFile(file, (const u8 *)data + written, left > (1u << 30) ? (1u << 30) : (DWORD)left, &count, nullptr) || !count)
            break;
        written += count;
    }
    CloseHandle(file);
    return written == size;
}

static void os_make_folders(const char *path)
{
    wchar_t *wide = os_wide_path(path);
    for (wchar_t *c = wide + (wide[0] ? 1 : 0); *c; c++)
        if (*c == L'\\')
        {
            *c = 0;
            CreateDirectoryW(wide, nullptr);
            *c = L'\\';
        }
    CreateDirectoryW(wide, nullptr);
    free(wide);
}

// The one true spelling of a path: absolute, links resolved, short "PROGRA~1" names spelled out, upper and lower case
// as on disk, forward slashes. Two paths to the same file come out as the same text. A file that does not exist
// keeps the spelling it was given, made absolute.
static char *os_real_path(const char *path)
{
    wchar_t *wide = os_wide_path(path);
    wchar_t buffer[4096];
    DWORD length = 0;
    HANDLE file = CreateFileW(wide, 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                              FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (file != INVALID_HANDLE_VALUE)
    {
        length = GetFinalPathNameByHandleW(file, buffer, 4096, FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
        CloseHandle(file);
    }
    if (!length || length >= 4096)
        length = GetFullPathNameW(wide, 4096, buffer, nullptr);
    free(wide);
    if (!length || length >= 4096)
        return path_join("", path);

    // Windows answers with "\\?\C:\folder" or "\\?\UNC\server\share".
    wchar_t *start = buffer;
    if (wcsncmp(start, L"\\\\?\\UNC\\", 8) == 0)
    {
        start += 6;
        start[0] = L'\\';
    }
    else if (wcsncmp(start, L"\\\\?\\", 4) == 0)
        start += 4;
    char *result = os_utf8(start);
    for (char *c = result; *c; c++)
        if (*c == '\\')
            *c = '/';
    if (result[0] >= 'a' && result[0] <= 'z' && result[1] == ':')
        result[0] = (char)(result[0] - 'a' + 'A');
    return result;
}

static char *os_executable_path()
{
    wchar_t wide[4096];
    DWORD length = GetModuleFileNameW(nullptr, wide, 4096);
    if (!length || length >= 4096)
        return nullptr;
    char *path = os_utf8(wide);
    char *real = os_real_path(path);
    free(path);
    return real;
}

static u32 os_core_count()
{
    SYSTEM_INFO info;
    GetSystemInfo(&info);
    return info.dwNumberOfProcessors ? info.dwNumberOfProcessors : 1;
}

struct Os_Mutex
{
    CRITICAL_SECTION handle;
};

static void os_mutex_init(Os_Mutex *mutex)
{
    InitializeCriticalSection(&mutex->handle);
}

static void os_lock(Os_Mutex *mutex)
{
    EnterCriticalSection(&mutex->handle);
}

static void os_unlock(Os_Mutex *mutex)
{
    LeaveCriticalSection(&mutex->handle);
}

struct Os_Thread
{
    HANDLE handle;
    void (*run)(void *);
    void *argument;
};

static unsigned __stdcall os_thread_entry(void *argument)
{
    Os_Thread *thread = (Os_Thread *)argument;
    thread->run(thread->argument);
    return 0;
}

static bool os_thread_start(Os_Thread *thread, void (*run)(void *), void *argument)
{
    thread->run = run;
    thread->argument = argument;
    thread->handle = (HANDLE)_beginthreadex(nullptr, 0, os_thread_entry, thread, 0, nullptr);
    return thread->handle != nullptr;
}

static void os_thread_join(Os_Thread *thread)
{
    if (!thread->handle)
        return;
    WaitForSingleObject(thread->handle, INFINITE);
    CloseHandle(thread->handle);
    thread->handle = nullptr;
}

// --- Child processes ---

// A child process whose standard output and error are collected into `output`.
struct Os_Process
{
    HANDLE handle;
    HANDLE pipe;
    bool running;
    int exit_code;
    Builder output;
};

// cl.exe finds its headers through the INCLUDE variable, and that is only set in a developer prompt. A program
// started from anywhere else gets the variables from the batch file Visual Studio ships for the purpose:
// os_find_tool_environment() runs it once in the background, and every child process is then started with the
// environment it produced.
static wchar_t *os_tool_environment;     // For child processes. nullptr: the same as this process.
static HANDLE os_tool_lookup;            // The thread finding it, or nullptr if nothing was looked for.
static wchar_t *os_tool_lookup_command;
static bool os_tool_environment_missing; // Compilers are likely to fail: say why when one does.

// Adds an argument to a command line so that the program receiving it sees exactly `argument`: quotes around
// anything with a space, and backslashes doubled where they would otherwise swallow a quote.
static void os_quote_argument(Builder *line, const char *argument)
{
    if (line->count)
        builder_add(line, " ");
    if (argument[0] && !strpbrk(argument, " \t\n\v\""))
    {
        builder_add(line, argument);
        return;
    }
    builder_add(line, "\"");
    for (const char *c = argument;; c++)
    {
        size_t slashes = 0;
        while (*c == '\\')
        {
            c++;
            slashes++;
        }
        if (!*c || *c == '"')
            slashes = slashes * 2 + (*c ? 1 : 0);
        for (size_t i = 0; i < slashes; i++)
            builder_add(line, "\\");
        if (!*c)
            break;
        builder_add_n(line, c, 1);
    }
    builder_add(line, "\"");
}

// Starts a process from a finished command line. `environment` is a block of UTF-16 "NAME=value" strings or nullptr.
static bool os_process_launch(Os_Process *process, wchar_t *command_line, const char *folder, wchar_t *environment)
{
    *process = {};
    SECURITY_ATTRIBUTES inheritable = {sizeof(inheritable), nullptr, TRUE};
    HANDLE read_end, write_end;
    if (!CreatePipe(&read_end, &write_end, &inheritable, 1 << 16))
    {
        process->exit_code = 127;
        return false;
    }
    SetHandleInformation(read_end, HANDLE_FLAG_INHERIT, 0);
    HANDLE nothing = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &inheritable, OPEN_EXISTING, 0, nullptr);

    // The child gets these two handles and no others, whatever else in the program happens to be inheritable.
    HANDLE inherited[2] = {write_end, nothing};
    SIZE_T list_size = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &list_size);
    LPPROC_THREAD_ATTRIBUTE_LIST list = (LPPROC_THREAD_ATTRIBUTE_LIST)mem_alloc(list_size);
    InitializeProcThreadAttributeList(list, 1, 0, &list_size);
    UpdateProcThreadAttribute(list, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherited, sizeof(inherited), nullptr, nullptr);

    STARTUPINFOEXW startup = {};
    startup.StartupInfo.cb = sizeof(startup);
    startup.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    startup.StartupInfo.hStdInput = nothing;
    startup.StartupInfo.hStdOutput = write_end;
    startup.StartupInfo.hStdError = write_end;
    startup.lpAttributeList = list;
    wchar_t *wide_folder = folder && folder[0] ? os_wide_path(folder) : nullptr;
    PROCESS_INFORMATION info = {};
    // No console window: a game would lose focus to it every time a file is compiled.
    BOOL started = CreateProcessW(nullptr, command_line, nullptr, nullptr, TRUE,
                                  CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT | EXTENDED_STARTUPINFO_PRESENT, environment, wide_folder,
                                  &startup.StartupInfo, &info);
    DWORD failure = GetLastError();
    DeleteProcThreadAttributeList(list);
    free(list);
    free(wide_folder);
    CloseHandle(write_end);
    CloseHandle(nothing);
    if (!started)
    {
        CloseHandle(read_end);
        char *program = os_utf8(command_line);
        char *reason = os_error_text(failure);
        builder_printf(&process->output, "Could not start %s: %s\n", program, reason);
        free(program);
        free(reason);
        process->exit_code = 127;
        return false;
    }
    CloseHandle(info.hThread);
    process->handle = info.hProcess;
    process->pipe = read_end;
    process->running = true;
    return true;
}

// Collects output. Returns true once the process has ended.
static bool os_process_poll(Os_Process *process)
{
    if (!process->running)
        return true;
    // Whether it has ended is asked before reading, so that what it wrote last is not missed. The end of the pipe
    // is not a usable sign: a helper the compiler leaves running keeps the pipe open.
    bool ended = WaitForSingleObject(process->handle, 0) == WAIT_OBJECT_0;
    char buffer[4096];
    for (;;)
    {
        DWORD available = 0, count = 0;
        if (!PeekNamedPipe(process->pipe, nullptr, 0, nullptr, &available, nullptr) || !available)
            break;
        if (!ReadFile(process->pipe, buffer, sizeof(buffer), &count, nullptr) || !count)
            break;
        builder_add_n(&process->output, buffer, count);
    }
    if (!ended)
        return false;
    DWORD code = 1;
    GetExitCodeProcess(process->handle, &code);
    CloseHandle(process->handle);
    CloseHandle(process->pipe);
    process->exit_code = (int)code;
    process->running = false;
    if (code != 0 && os_tool_environment_missing)
        builder_add(&process->output, "[hotsplice] The compiler's environment (INCLUDE, LIB, PATH) is not set and could not be found. "
                                      "Start the program from a developer command prompt.\n");
    return true;
}

static void os_process_wait(Os_Process *process)
{
    while (!os_process_poll(process))
        os_sleep_ms(2);
}

static unsigned __stdcall os_tool_lookup_entry(void *)
{
    // The command prints the environment as UTF-16 lines of "NAME=value" once the batch file has run.
    Os_Process process;
    os_process_launch(&process, os_tool_lookup_command, nullptr, nullptr);
    os_process_wait(&process);
    const wchar_t *text = (const wchar_t *)process.output.data;
    size_t length = process.output.count / sizeof(wchar_t);
    wchar_t *block = (wchar_t *)mem_alloc(sizeof(wchar_t) * (length + 2));
    size_t used = 0;
    bool found = false;
    for (size_t start = 0; start < length && process.exit_code == 0;)
    {
        size_t end = start;
        while (end < length && text[end] != L'\r' && text[end] != L'\n')
            end++;
        if (end > start)
        {
            found = found || (end - start > 8 && _wcsnicmp(text + start, L"INCLUDE=", 8) == 0);
            memcpy(block + used, text + start, sizeof(wchar_t) * (end - start));
            used += end - start + 1; // The zero after each line is already there.
        }
        start = end + 1;
    }
    builder_free(&process.output);
    if (found)
        os_tool_environment = block;
    else
    {
        free(block);
        os_tool_environment_missing = true;
    }
    return 0;
}

// Starts finding the environment that `script` sets up when it is called with `argument`.
static void os_find_tool_environment(const char *script, const char *argument)
{
    if (os_tool_lookup)
        return;
    // Telemetry is switched off because it makes the batch file several times slower.
    char *windows_script = str_copy(script);
    for (char *c = windows_script; *c; c++)
        if (*c == '/')
            *c = '\\';
    char *command = str_printf("cmd.exe /u /d /c \"set VSCMD_SKIP_SENDTELEMETRY=1&& call \"%s\" %s >nul 2>&1 && set\"", windows_script,
                               argument);
    os_tool_lookup_command = os_wide(command);
    free(command);
    free(windows_script);
    os_tool_lookup = (HANDLE)_beginthreadex(nullptr, 0, os_tool_lookup_entry, nullptr, 0, nullptr);
}

static bool os_process_start(Os_Process *process, char **arguments, const char *folder)
{
    // A compile that starts before the environment is known would fail, so it waits.
    if (os_tool_lookup)
        WaitForSingleObject(os_tool_lookup, 120000);
    Builder line = {};
    for (char **argument = arguments; *argument; argument++)
        os_quote_argument(&line, *argument);
    wchar_t *wide_line = os_wide(builder_text(&line));
    bool started = os_process_launch(process, wide_line, folder, os_tool_environment);
    free(wide_line);
    builder_free(&line);
    return started;
}

// Runs a program to the end. Returns true if it exited with 0.
static bool os_run(char **arguments, const char *folder, Builder *output)
{
    Os_Process process;
    os_process_start(&process, arguments, folder);
    os_process_wait(&process);
    if (output)
        builder_add(output, builder_text(&process.output));
    builder_free(&process.output);
    return process.exit_code == 0;
}

static void *os_load_library(const char *path, Builder *error)
{
    wchar_t *wide = os_wide_path(path);
    HMODULE library = LoadLibraryW(wide);
    DWORD failure = GetLastError();
    free(wide);
    if (!library)
    {
        char *reason = os_error_text(failure);
        builder_printf(error, "Could not load %s: %s\n", path, reason);
        free(reason);
    }
    return library;
}

// The arguments this process was started with.
static char **os_original_arguments()
{
    char *line = os_utf8(GetCommandLineW());
    Array<char *> arguments = {};
    split_command_line(line, true, &arguments);
    free(line);
    array_push(&arguments, (char *)nullptr);
    return arguments.data;
}

// Windows cannot replace a running process with another, so a restart is two steps: start the program again, then
// end this process. The new process is told who started it and waits for that process to be gone, so the two never
// work side by side on the same files, windows or ports. Only returns on failure.
static void os_restart(const char *executable, char **arguments)
{
    Builder line = {};
    for (char **argument = arguments; argument && *argument; argument++)
        os_quote_argument(&line, *argument);
    wchar_t *wide_line = os_wide(builder_text(&line));
    wchar_t *wide_executable = os_wide_path(executable);
    wchar_t self[32];
    swprintf(self, 32, L"%lu", (unsigned long)GetCurrentProcessId());
    SetEnvironmentVariableW(L"HOTSPLICE_RESTARTED_BY", self);

    // The new process inherits this one's standard output, so a log file keeps being written.
    STARTUPINFOW startup = {};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION info = {};
    BOOL started = CreateProcessW(wide_executable, wide_line, nullptr, nullptr, TRUE, 0, nullptr, nullptr, &startup, &info);
    free(wide_line);
    free(wide_executable);
    builder_free(&line);
    if (!started)
    {
        SetEnvironmentVariableW(L"HOTSPLICE_RESTARTED_BY", nullptr);
        return;
    }
    // Like the exec() this stands in for, nothing of the old process runs any more: no destructors, no exit handlers.
    TerminateProcess(GetCurrentProcess(), 0);
}

// The other half of os_restart(), called early in the new process.
static void os_wait_for_restarter()
{
    wchar_t value[32];
    DWORD length = GetEnvironmentVariableW(L"HOTSPLICE_RESTARTED_BY", value, 32);
    if (!length || length >= 32)
        return;
    SetEnvironmentVariableW(L"HOTSPLICE_RESTARTED_BY", nullptr);
    HANDLE restarter = OpenProcess(SYNCHRONIZE, FALSE, (DWORD)wcstoul(value, nullptr, 10));
    if (!restarter)
        return;
    WaitForSingleObject(restarter, 10000);
    CloseHandle(restarter);
}

// --- Writing into memory that is normally read-only ---
//
// Code may be running on other threads while it is patched, so a page of code stays executable throughout: it is
// made writable as well, changed in place, and put back as it was.

struct Code_Write
{
    u64 address;
    u32 size;
    u8 bytes[16];
};

static int code_write_compare(const void *a, const void *b)
{
    u64 first = ((const Code_Write *)a)->address, second = ((const Code_Write *)b)->address;
    return first < second ? -1 : first > second;
}

static u64 os_page_size()
{
    SYSTEM_INFO info;
    GetSystemInfo(&info);
    return info.dwPageSize;
}

// Applies all the writes, a page at a time. The writes may be reordered.
static bool os_write_code(Code_Write *writes, u32 count)
{
    if (!count)
        return true;
    u64 page_size = os_page_size();
    // A write that crosses a page boundary is split in two so each page can be handled alone.
    Array<Code_Write> split = {};
    for (u32 i = 0; i < count; i++)
    {
        Code_Write write = writes[i];
        u64 page_end = (write.address & ~(page_size - 1)) + page_size;
        if (write.address + write.size > page_end)
        {
            u32 first = (u32)(page_end - write.address);
            Code_Write rest = {page_end, write.size - first, {}};
            memcpy(rest.bytes, write.bytes + first, rest.size);
            write.size = first;
            array_push(&split, rest);
        }
        array_push(&split, write);
    }
    qsort(split.data, split.count, sizeof(Code_Write), code_write_compare);

    bool ok = true;
    for (u32 start = 0; start < split.count && ok;)
    {
        u64 page = split[start].address & ~(page_size - 1);
        u32 end = start;
        while (end < split.count && (split[end].address & ~(page_size - 1)) == page)
            end++;
        DWORD before = 0;
        ok = VirtualProtect((void *)page, (SIZE_T)page_size, PAGE_EXECUTE_READWRITE, &before) != 0;
        if (ok)
        {
            for (u32 i = start; i < end; i++)
            {
                if (split[i].size == 8)
                {
                    // One store, so other threads see the old value or the new one and nothing in between.
                    u64 value;
                    memcpy(&value, split[i].bytes, 8);
                    *(volatile u64 *)split[i].address = value;
                }
                else if (split[i].size == 2)
                {
                    u16 value;
                    memcpy(&value, split[i].bytes, 2);
                    *(volatile u16 *)split[i].address = value;
                }
                else
                    memcpy((void *)split[i].address, split[i].bytes, split[i].size);
            }
            VirtualProtect((void *)page, (SIZE_T)page_size, before, &before);
            FlushInstructionCache(GetCurrentProcess(), (void *)page, (SIZE_T)page_size);
        }
        start = end;
    }
    array_free(&split);
    return ok;
}

// Writes into data that may be mapped read-only, such as a table of pointers the loader has finished with.
static bool os_write_data(u64 address, const void *bytes, u32 size)
{
    MEMORY_BASIC_INFORMATION info;
    if (!VirtualQuery((void *)address, &info, sizeof(info)))
        return false;
    if (info.Protect & (PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY))
    {
        memcpy((void *)address, bytes, size);
        return true;
    }
    u64 page_size = os_page_size();
    u64 start = address & ~(page_size - 1);
    u64 length = ((address + size + page_size - 1) & ~(page_size - 1)) - start;
    bool executable = (info.Protect & (PAGE_EXECUTE | PAGE_EXECUTE_READ)) != 0;
    DWORD before = 0;
    if (!VirtualProtect((void *)start, (SIZE_T)length, executable ? PAGE_EXECUTE_READWRITE : PAGE_READWRITE, &before))
        return false;
    memcpy((void *)address, bytes, size);
    VirtualProtect((void *)start, (SIZE_T)length, before, &before);
    return true;
}
