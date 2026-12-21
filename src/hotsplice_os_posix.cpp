// What hotsplice needs from the operating system on macOS and Linux:
// files, time, threads, child processes, loading libraries and writing into code.

#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#ifdef __APPLE__
#include <crt_externs.h>
#include <libkern/OSCacheControl.h>
#include <mach-o/dyld.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#endif

extern char **environ;

static u64 os_now_ms()
{
    timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (u64)now.tv_sec * 1000 + (u64)now.tv_nsec / 1000000;
}

static void os_sleep_ms(u32 milliseconds)
{
    usleep(milliseconds * 1000);
}

// Modification time in nanoseconds, or 0 if the file is missing.
static u64 os_file_time(const char *path)
{
    struct stat info;
    if (stat(path, &info) != 0)
        return 0;
#ifdef __APPLE__
    return (u64)info.st_mtimespec.tv_sec * 1000000000ull + (u64)info.st_mtimespec.tv_nsec;
#else
    return (u64)info.st_mtim.tv_sec * 1000000000ull + (u64)info.st_mtim.tv_nsec;
#endif
}

static bool os_file_exists(const char *path)
{
    struct stat info;
    return stat(path, &info) == 0;
}

static void os_delete_file(const char *path)
{
    unlink(path);
}

// The names of the files in a folder, without the folder.
static void os_list_folder(const char *path, Array<char *> *names)
{
    DIR *folder = opendir(path);
    if (!folder)
        return;
    while (struct dirent *entry = readdir(folder))
        if (entry->d_name[0] != '.')
            array_push(names, str_copy(entry->d_name));
    closedir(folder);
}

static bool os_read_file(const char *path, u8 **data, size_t *size)
{
    FILE *file = fopen(path, "rb");
    if (!file)
        return false;
    fseek(file, 0, SEEK_END);
    long length = ftell(file);
    fseek(file, 0, SEEK_SET);
    *data = (u8 *)mem_alloc((size_t)length + 1);
    *size = fread(*data, 1, (size_t)length, file);
    fclose(file);
    return *size == (size_t)length;
}

static bool os_write_file(const char *path, const void *data, size_t size)
{
    FILE *file = fopen(path, "wb");
    if (!file)
        return false;
    bool ok = fwrite(data, 1, size, file) == size;
    fclose(file);
    return ok;
}

static void os_make_folders(const char *path)
{
    char *copy = str_copy(path);
    for (char *c = copy + 1; *c; c++)
        if (*c == '/')
        {
            *c = 0;
            mkdir(copy, 0755);
            *c = '/';
        }
    mkdir(copy, 0755);
    free(copy);
}

// The path with symbolic links resolved, or a plain copy when the file does not exist.
static char *os_real_path(const char *path)
{
    char resolved[PATH_MAX];
    if (realpath(path, resolved))
        return str_copy(resolved);
    return str_copy(path);
}

static char *os_executable_path()
{
#ifdef __APPLE__
    char path[PATH_MAX];
    u32 size = sizeof(path);
    if (_NSGetExecutablePath(path, &size) != 0)
        return nullptr;
    return os_real_path(path);
#else
    return os_real_path("/proc/self/exe");
#endif
}

static u32 os_core_count()
{
    long count = sysconf(_SC_NPROCESSORS_ONLN);
    return count > 0 ? (u32)count : 1;
}

struct Os_Mutex
{
    pthread_mutex_t handle;
};

static void os_mutex_init(Os_Mutex *mutex)
{
    pthread_mutexattr_t attributes;
    pthread_mutexattr_init(&attributes);
    pthread_mutexattr_settype(&attributes, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&mutex->handle, &attributes);
    pthread_mutexattr_destroy(&attributes);
}

static void os_lock(Os_Mutex *mutex)
{
    pthread_mutex_lock(&mutex->handle);
}

static void os_unlock(Os_Mutex *mutex)
{
    pthread_mutex_unlock(&mutex->handle);
}

struct Os_Thread
{
    pthread_t handle;
    void (*run)(void *);
    void *argument;
};

static void *os_thread_entry(void *argument)
{
    Os_Thread *thread = (Os_Thread *)argument;
    thread->run(thread->argument);
    return nullptr;
}

static bool os_thread_start(Os_Thread *thread, void (*run)(void *), void *argument)
{
    thread->run = run;
    thread->argument = argument;
    return pthread_create(&thread->handle, nullptr, os_thread_entry, thread) == 0;
}

static void os_thread_join(Os_Thread *thread)
{
    pthread_join(thread->handle, nullptr);
}

// A child process whose standard output and error are collected into `output`.
struct Os_Process
{
    pid_t pid;
    int pipe;
    bool running;
    int exit_code;
    Builder output;
};

static bool os_process_start(Os_Process *process, char **arguments, const char *folder)
{
    *process = {};
    int ends[2];
    if (pipe(ends) != 0)
        return false;
    fcntl(ends[0], F_SETFL, fcntl(ends[0], F_GETFL) | O_NONBLOCK);
    fcntl(ends[0], F_SETFD, FD_CLOEXEC);

    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_adddup2(&actions, ends[1], 1);
    posix_spawn_file_actions_adddup2(&actions, ends[1], 2);
    posix_spawn_file_actions_addclose(&actions, ends[1]);
    posix_spawn_file_actions_addopen(&actions, 0, "/dev/null", O_RDONLY, 0);
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
    if (folder)
        posix_spawn_file_actions_addchdir_np(&actions, folder);
#pragma GCC diagnostic pop
    int result = posix_spawnp(&process->pid, arguments[0], &actions, nullptr, arguments, environ);
    posix_spawn_file_actions_destroy(&actions);
    close(ends[1]);
    if (result != 0)
    {
        close(ends[0]);
        builder_printf(&process->output, "Could not start %s: %s\n", arguments[0], strerror(result));
        process->exit_code = 127;
        return false;
    }
    process->pipe = ends[0];
    process->running = true;
    return true;
}

// Collects output. Returns true once the process has ended.
static bool os_process_poll(Os_Process *process)
{
    if (!process->running)
        return true;
    char buffer[4096];
    for (;;)
    {
        ssize_t count = read(process->pipe, buffer, sizeof(buffer));
        if (count > 0)
        {
            builder_add_n(&process->output, buffer, (size_t)count);
            continue;
        }
        if (count < 0 && (errno == EAGAIN || errno == EINTR))
            return false;
        break;
    }
    close(process->pipe);
    int status = 0;
    while (waitpid(process->pid, &status, 0) < 0 && errno == EINTR)
    {
    }
    process->exit_code = WIFEXITED(status) ? WEXITSTATUS(status) : 1;
    process->running = false;
    return true;
}

static void os_process_wait(Os_Process *process)
{
    while (!os_process_poll(process))
        os_sleep_ms(2);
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
    void *library = dlopen(path, RTLD_NOW | RTLD_LOCAL);
    if (!library)
        builder_printf(error, "%s\n", dlerror());
    return library;
}

// The arguments this process was started with.
static char **os_original_arguments()
{
#ifdef __APPLE__
    return *_NSGetArgv();
#else
    u8 *data;
    size_t size;
    if (!os_read_file("/proc/self/cmdline", &data, &size))
        return nullptr;
    Array<char *> arguments = {};
    for (size_t i = 0; i < size; i += strlen((char *)data + i) + 1)
        array_push(&arguments, (char *)data + i);
    array_push(&arguments, (char *)nullptr);
    return arguments.data;
#endif
}

// Replaces this process with a fresh run of the same program. Only returns on failure.
static void os_restart(const char *executable, char **arguments)
{
    execv(executable, arguments);
}

// --- Writing into memory that is normally read-only ---
//
// Code may be running on other threads while it is patched, so a page of code is never made unwritable-and-
// unexecutable in between. On macOS, where a page cannot be writable and executable at once, each changed page is
// rebuilt as a private copy and mapped over the original in one step. Elsewhere the page is made writable in place.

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
    return (u64)sysconf(_SC_PAGESIZE);
}

// Applies all the writes; every page changes at once. The writes may be reordered.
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
#ifdef __APPLE__
        vm_address_t copy = 0;
        ok = vm_allocate(mach_task_self(), &copy, page_size, VM_FLAGS_ANYWHERE) == KERN_SUCCESS;
        if (ok)
        {
            memcpy((void *)copy, (void *)page, page_size);
            for (u32 i = start; i < end; i++)
                memcpy((void *)(copy + (split[i].address - page)), split[i].bytes, split[i].size);
            ok = vm_protect(mach_task_self(), copy, page_size, 0, VM_PROT_READ | VM_PROT_EXECUTE) == KERN_SUCCESS;
            vm_address_t target = page;
            vm_prot_t current, maximum;
            ok = ok && vm_remap(mach_task_self(), &target, page_size, 0, VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE, mach_task_self(),
                                copy, TRUE, &current, &maximum, VM_INHERIT_COPY) == KERN_SUCCESS;
            vm_deallocate(mach_task_self(), copy, page_size);
            sys_icache_invalidate((void *)page, page_size);
        }
#else
        ok = mprotect((void *)page, page_size, PROT_READ | PROT_WRITE | PROT_EXEC) == 0;
        if (ok)
        {
            for (u32 i = start; i < end; i++)
            {
                // An address or a jump goes in as one store, so a thread running this code sees the old bytes or
                // the new ones and nothing in between. (Within one cache line, that is; a 2-byte write across two
                // lines was split in two above only if it also crossed a page.)
                if (split[i].size == 8)
                {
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
            mprotect((void *)page, page_size, PROT_READ | PROT_EXEC);
            __builtin___clear_cache((char *)page, (char *)(page + page_size));
        }
#endif
        start = end;
    }
    array_free(&split);
    return ok;
}

// Writes into data that may be mapped read-only, such as a table of pointers the loader has finished with.
static bool os_write_data(u64 address, const void *bytes, u32 size)
{
    u64 page_size = os_page_size();
    u64 start = address & ~(page_size - 1);
    u64 length = ((address + size + page_size - 1) & ~(page_size - 1)) - start;
#ifdef __APPLE__
    mach_vm_address_t region = start;
    mach_vm_size_t region_size = 0;
    vm_region_basic_info_data_64_t info;
    mach_msg_type_number_t info_count = VM_REGION_BASIC_INFO_COUNT_64;
    mach_port_t object;
    if (mach_vm_region(mach_task_self(), &region, &region_size, VM_REGION_BASIC_INFO_64, (vm_region_info_t)&info, &info_count,
                       &object) != KERN_SUCCESS)
        return false;
    if (info.protection & VM_PROT_WRITE)
    {
        memcpy((void *)address, bytes, size);
        return true;
    }
    if (vm_protect(mach_task_self(), start, length, 0, VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY) != KERN_SUCCESS)
        return false;
    memcpy((void *)address, bytes, size);
    vm_protect(mach_task_self(), start, length, 0, info.protection);
    return true;
#else
    // Pages of a library's read-only data are either read-only or already writable; asking for both is harmless.
    if (mprotect((void *)start, length, PROT_READ | PROT_WRITE) != 0)
        return false;
    memcpy((void *)address, bytes, size);
    return true;
#endif
}
