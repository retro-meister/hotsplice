// hotsplice: reload changed C and C++ functions in a running program.
//
// This is the only file to compile. It includes the others:
//   hotsplice_base.cpp      memory, arrays, strings, paths
//   hotsplice_os_*.cpp      files, threads, child processes, writing into code
//   hotsplice_commands.cpp  compile_commands.json and dependency files
//   hotsplice_program.cpp   the table of the program's functions and variables
//   hotsplice_arm64.cpp     machine code for arm64        hotsplice_x64.cpp  for x64
//   hotsplice_macho.cpp     macOS                         hotsplice_elf.cpp  Linux        hotsplice_pe.cpp  Windows
//   hotsplice_crash_*.cpp   crash recovery
//
// How a reload works:
//   1. A thread watches the program's source files and the headers they include.
//   2. A changed file is compiled again with its original command, into a new object file.
//   3. The new objects are linked into a small shared library, the patch, which is loaded into the program.
//   4. The patch is made to use the program's existing variables instead of its own fresh copies.
//   5. The start of every old function is overwritten with a jump to the new one.

#undef HOTSPLICE_ENABLED
#define HOTSPLICE_ENABLED 1
#include "hotsplice.h"

#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "hotsplice_base.cpp"

#ifdef _WIN32
#include "hotsplice_os_windows.cpp"
#else
#include "hotsplice_os_posix.cpp"
#endif

#include "hotsplice_commands.cpp"
#include "hotsplice_program.cpp"

#if defined(__aarch64__) || defined(_M_ARM64)
#include "hotsplice_arm64.cpp"
#elif defined(__x86_64__) || defined(_M_X64)
#include "hotsplice_x64.cpp"
#else
#error "hotsplice supports arm64 and x64"
#endif

static void log_message(Hotsplice_Log_Level level, const char *format, ...);

#if defined(__APPLE__)
#include "hotsplice_macho.cpp"
#elif defined(_WIN32)
#include "hotsplice_pe.cpp"
#else
#include "hotsplice_elf.cpp"
#endif

#ifdef _WIN32
#define HOTSPLICE_THREAD_LOCAL __declspec(thread)
#else
#define HOTSPLICE_THREAD_LOCAL __thread
#endif

// A file hotsplice watches: a source file or a header. Changing it marks every unit that uses it.
struct Watched_File
{
    char *path;
    u64 time;
    Array<u32> units;
};

// An event waiting to be delivered inside hotsplice_poll(), with its own copies of the strings.
struct Queued_Event
{
    Hotsplice_Event event;
    char *file;
    char *output;
    char *message;
};

// The changed files of one module, and the library they are linked into.
struct Patch_Part
{
    u32 module;
    i32 command; // The compile command of one of the files, which names the compiler to link with.
    char *library;
    Array<Patch_Unit> units;
};

// Linked patches that have not been loaded yet: one part for every module with changed files.
struct Ready_Patch
{
    Array<Patch_Part> parts;
};

static void ready_patch_free(Ready_Patch *patch)
{
    for (u32 p = 0; p < patch->parts.count; p++)
    {
        Patch_Part *part = &patch->parts[p];
        for (u32 i = 0; i < part->units.count; i++)
            free((void *)part->units[i].object);
        array_free(&part->units);
        free(part->library);
    }
    array_free(&patch->parts);
}

// Adds an object to the part for its module, which is made if this is the module's first object.
static void ready_patch_add(Ready_Patch *patch, u32 module, i32 command, i32 unit, const char *object)
{
    Patch_Part *part = nullptr;
    for (u32 p = 0; p < patch->parts.count && !part; p++)
        if (patch->parts[p].module == module)
            part = &patch->parts[p];
    if (!part)
    {
        part = array_add(&patch->parts);
        part->module = module;
    }
    part->command = command;
    array_push(&part->units, Patch_Unit{unit, str_copy(object)});
}

// A module whose code can be replaced: the executable, or a shared library that was loaded with it.
struct Module
{
    char *path;
};

// Everything hotsplice keeps while it runs.
struct Context
{
    bool running;
    bool quit;
    Hotsplice_Config config;
    char *executable;
    char *commands_folder; // The folder holding compile_commands.json.
    char *cache;
    char build_id[33];
    u64 session; // Start time, used to keep file names of this run apart from earlier runs.

    Os_Mutex mutex;       // Guards everything below.
    Os_Mutex build_mutex; // Held while compiling and linking.
    Os_Thread worker;
    Os_Thread scanner;

    Array<Module> modules;
    Array<Unit> units;
    Array<Command> commands;
    Array<Watched_File> files;
    Symbol_Table file_index; // Path to index into `files`.

    u64 last_change_ms;
    bool reload_requested;
    bool restart_requested;
    u32 rounds; // Requested checks that have finished, so hotsplice_reload_now() knows when to stop waiting.
    bool quiet; // No events: a reload from the debugger or a crash handler must not run user code.

    bool has_ready;
    Ready_Patch ready;
    u64 ready_since_ms;
    bool warned_not_polled;
    u32 patch_count;

    Hotsplice_State state;
    u32 generation;
    u32 files_building;
    u32 files_failed;

    Array<Queued_Event> queue;
};

static Context ctx;
static HOTSPLICE_THREAD_LOCAL bool on_hotsplice_thread;

// --- Events ---

static void event_send(Hotsplice_Event event)
{
    event.generation = ctx.generation;
    if (!event.file)
        event.file = "";
    if (!event.output)
        event.output = "";
    if (!event.message)
        event.message = "";
    if (!ctx.config.on_event)
    {
        if (event.kind == HOTSPLICE_EVENT_LOG)
            fprintf(stderr, "[hotsplice] %s\n", event.message);
        return;
    }
    if (ctx.quiet)
        return;
    if (ctx.config.mode == HOTSPLICE_MODE_SYNCHRONIZED && on_hotsplice_thread)
    {
        Queued_Event queued = {event, str_copy(event.file), str_copy(event.output), str_copy(event.message)};
        os_lock(&ctx.mutex);
        array_push(&ctx.queue, queued);
        os_unlock(&ctx.mutex);
        return;
    }
    ctx.config.on_event(ctx.config.user, &event);
}

static void event_simple(Hotsplice_Event_Kind kind, bool ok, const char *file, const char *output, u32 file_count)
{
    Hotsplice_Event event = {};
    event.kind = kind;
    event.ok = ok;
    event.file = file;
    event.output = output;
    event.file_count = file_count;
    event_send(event);
}

static void log_message(Hotsplice_Log_Level level, const char *format, ...)
{
    char text[2048];
    va_list args;
    va_start(args, format);
    vsnprintf(text, sizeof(text), format, args);
    va_end(args);
    size_t length = strlen(text);
    while (length && (text[length - 1] == '\n' || text[length - 1] == '\r'))
        text[--length] = 0;
    Hotsplice_Event event = {};
    event.kind = HOTSPLICE_EVENT_LOG;
    event.log_level = level;
    event.message = text;
    event_send(event);
}

// Delivers the events the worker thread queued. Called on the user's thread.
static void events_flush()
{
    os_lock(&ctx.mutex);
    Array<Queued_Event> queue = ctx.queue;
    ctx.queue = {};
    os_unlock(&ctx.mutex);
    for (u32 i = 0; i < queue.count; i++)
    {
        Queued_Event *queued = &queue[i];
        queued->event.file = queued->file;
        queued->event.output = queued->output;
        queued->event.message = queued->message;
        if (ctx.config.on_event)
            ctx.config.on_event(ctx.config.user, &queued->event);
        free(queued->file);
        free(queued->output);
        free(queued->message);
    }
    array_free(&queue);
}

// --- Watched files ---

static bool path_is_system(const char *path)
{
#ifdef _WIN32
    return strstr(path, "Program Files") || strstr(path, "Windows Kits");
#else
    return str_starts(path, "/usr/") || str_starts(path, "/Library/") || str_starts(path, "/Applications/") ||
           str_starts(path, "/System/") || str_starts(path, "/opt/") || str_starts(path, "/nix/");
#endif
}

// Notes that `unit` must be rebuilt when `path` changes. The mutex must be held.
static void watch_file(const char *path, u32 unit)
{
    if (path_is_system(path))
        return;
    Symbol *known = symbol_find(&ctx.file_index, 0, path);
    u32 index;
    if (known)
        index = (u32)known->address;
    else
    {
        index = ctx.files.count;
        Watched_File *file = array_add(&ctx.files);
        file->path = str_copy(path);
        file->time = os_file_time(path);
        symbol_add(&ctx.file_index, 0, file->path, SYMBOL_CONST, index);
    }
    Watched_File *file = &ctx.files[index];
    for (u32 i = 0; i < file->units.count; i++)
        if (file->units[i] == unit)
            return;
    array_push(&file->units, unit);
}

static void watch_dependencies(u32 unit, const char *depfile, const char *folder)
{
    Array<char *> dependencies = {};
    depfile_read(depfile, folder, &dependencies);
    os_lock(&ctx.mutex);
    for (u32 i = 0; i < dependencies.count; i++)
    {
        watch_file(dependencies[i], unit);
        free(dependencies[i]);
    }
    if (dependencies.count)
        ctx.units[unit].dependencies_known = true;
    os_unlock(&ctx.mutex);
    array_free(&dependencies);
}

// Looks for files that changed on disk and marks their units. Returns true if any did. The mutex must be held.
static bool scan_files()
{
    bool changed = false;
    for (u32 i = 0; i < ctx.files.count; i++)
    {
        Watched_File *file = &ctx.files[i];
        u64 time = os_file_time(file->path);
        if (time == file->time)
            continue;
        file->time = time;
        if (!time)
            continue; // Editors often delete a file and write it again; wait for it to come back.
        for (u32 u = 0; u < file->units.count; u++)
            ctx.units[file->units[u]].dirty = true;
        changed = true;
    }
    if (changed)
        ctx.last_change_ms = os_now_ms();
    return changed;
}

// --- Building ---

struct Compile_Job
{
    u32 unit;
    Array<char *> arguments;
    Os_Process process;
    char *object;
    char *depfile;
    bool started;
    bool finished;
};

static bool unit_wanted(const Unit *unit)
{
    if (unit->command < 0)
        return false;
    return !ctx.config.filter || ctx.config.filter(ctx.config.user, unit->source);
}

// Links each part of a patch into its own library. The linkers' output is added to `output`.
static bool link_patch(Ready_Patch *patch, Builder *output)
{
    bool linked = true;
    for (u32 p = 0; p < patch->parts.count && linked; p++)
    {
        Patch_Part *part = &patch->parts[p];
        part->library = str_printf("%s/patch.%llx.%u%s", ctx.cache, (unsigned long long)ctx.session, ++ctx.patch_count,
                                   PLATFORM_LIBRARY_SUFFIX);
        Array<char *> link = {};
        os_lock(&ctx.mutex); // The link command may look things up in the program's symbol table.
        platform_link_command(&ctx.commands[(u32)part->command], part->module, part->units.data, part->units.count, part->library, &link);
        os_unlock(&ctx.mutex);
        linked = os_run(link.data, ctx.cache, output);
        array_free(&link);
    }
    return linked;
}

// Compiles every changed unit and links all compiled-but-not-yet-loaded objects into a patch.
static void build_changed()
{
    Array<Compile_Job> jobs = {};
    os_lock(&ctx.mutex);
    for (u32 i = 0; i < ctx.units.count; i++)
    {
        Unit *unit = &ctx.units[i];
        if (!unit->dirty)
            continue;
        unit->dirty = false;
        if (!unit_wanted(unit))
            continue;
        Compile_Job *job = array_add(&jobs);
        job->unit = i;
        char *name = path_safe_name(path_file_name(unit->source));
        job->object = str_printf("%s/%s.%llx.%u.%u%s", ctx.cache, name, (unsigned long long)ctx.session, i, ++unit->builds,
                                 PLATFORM_OBJECT_SUFFIX);
        job->depfile = str_printf("%s/%s.%u.d", ctx.cache, name, i);
        free(name);
        command_for_patch(&ctx.commands[(u32)unit->command], job->object, job->depfile, unit->deoptimized, ctx.config.extra_flags,
                          &job->arguments);
    }
    if (jobs.count)
    {
        ctx.state = HOTSPLICE_STATE_BUILDING;
        ctx.files_building = jobs.count;
    }
    os_unlock(&ctx.mutex);
    if (!jobs.count)
        return;

    event_simple(HOTSPLICE_EVENT_RELOAD_BEGIN, true, nullptr, nullptr, jobs.count);
    u32 limit = ctx.config.compile_jobs;
    u32 running = 0, finished = 0;
    while (finished < jobs.count)
    {
        for (u32 i = 0; i < jobs.count; i++)
        {
            Compile_Job *job = &jobs[i];
            Unit *unit = &ctx.units[job->unit];
            if (!job->started && running < limit)
            {
                job->started = true;
                running++;
                event_simple(HOTSPLICE_EVENT_COMPILE_BEGIN, true, unit->source, nullptr, 0);
                os_process_start(&job->process, job->arguments.data, ctx.commands[(u32)unit->command].folder);
            }
            if (!job->started || job->finished || !os_process_poll(&job->process))
                continue;
            job->finished = true;
            running--;
            finished++;
            command_clean_output(&ctx.commands[(u32)unit->command], &job->process.output);
            bool ok = job->process.exit_code == 0 && platform_prepare_object(job->object, &job->process.output);
            if (ok)
                watch_dependencies(job->unit, job->depfile, ctx.commands[(u32)unit->command].folder);
            os_lock(&ctx.mutex);
            unit->failed = !ok;
            if (ok)
            {
                free(unit->pending_object);
                unit->pending_object = str_copy(job->object);
            }
            ctx.files_building--;
            os_unlock(&ctx.mutex);
            event_simple(HOTSPLICE_EVENT_COMPILE_END, ok, unit->source, builder_text(&job->process.output), 0);
            builder_free(&job->process.output);
        }
        if (finished < jobs.count)
            os_sleep_ms(3);
    }
    for (u32 i = 0; i < jobs.count; i++)
    {
        free(jobs[i].object);
        free(jobs[i].depfile);
        array_free(&jobs[i].arguments);
    }
    array_free(&jobs);

    // A patch is only linked when nothing is broken; a half-updated program would be worse than a stale one.
    Ready_Patch patch = {};
    u32 failed = 0;
    os_lock(&ctx.mutex);
    for (u32 i = 0; i < ctx.units.count; i++)
    {
        Unit *unit = &ctx.units[i];
        failed += unit->failed;
        if (unit->pending_object)
            ready_patch_add(&patch, unit->module, unit->command, (i32)i, unit->pending_object);
    }
    ctx.files_failed = failed;
    if (failed)
        ctx.state = HOTSPLICE_STATE_FAILED;
    os_unlock(&ctx.mutex);
    if (failed || !patch.parts.count)
    {
        ready_patch_free(&patch);
        event_simple(HOTSPLICE_EVENT_RELOAD_END, false, nullptr, nullptr, 0);
        return;
    }

    Builder output = {};
    event_simple(HOTSPLICE_EVENT_LINK_BEGIN, true, nullptr, nullptr, 0);
    bool linked = link_patch(&patch, &output);
    event_simple(HOTSPLICE_EVENT_LINK_END, linked, nullptr, builder_text(&output), 0);
    builder_free(&output);

    os_lock(&ctx.mutex);
    if (linked)
    {
        if (ctx.has_ready)
            ready_patch_free(&ctx.ready);
        ctx.ready = patch;
        ctx.has_ready = true;
        ctx.ready_since_ms = os_now_ms();
        ctx.warned_not_polled = false;
        ctx.state = HOTSPLICE_STATE_READY;
    }
    else
        ctx.state = HOTSPLICE_STATE_FAILED;
    os_unlock(&ctx.mutex);
    if (!linked)
    {
        ready_patch_free(&patch);
        event_simple(HOTSPLICE_EVENT_RELOAD_END, false, nullptr, nullptr, 0);
    }
}

// --- Applying a patch ---

// True for code the compiler makes up on its own: pieces it splits off a function, copies it specialises for one
// caller, and shared helpers. Their names repeat from build to build but their contents and calling rules do not,
// and only old code that is still running calls the old ones. So the old ones are left as they are.
static bool symbol_is_compiler_piece(const char *name)
{
    // The last four are MSVC's: the catch blocks, clean-up code and exception filters it moves out of a function.
    static const char *const marks[] = {".cold", ".part.", ".isra.", ".constprop.", ".lto_priv.", "OUTLINED_FUNCTION_", "clang_call_terminate",
                                        "::catch$", "::dtor$", "::fin$", "::filt$"};
    for (u32 i = 0; i < sizeof(marks) / sizeof(marks[0]); i++)
        if (strstr(name, marks[i]))
            return true;
    return false;
}

// Records what a loaded patch for `module` defines and sends every older version of its functions to the new ones.
static void commit_patch(Image *image, u32 module)
{
    Array<Code_Write> pads = {}, entries = {};
    u32 unreachable = 0;
    for (u32 i = 0; i < image->symbols.count; i++)
    {
        Image_Symbol *found = &image->symbols[i];
        if (!found->global && found->unit < 0)
            continue;
        i32 unit = found->global ? module_scope(module) : found->unit;
        Symbol *known = symbol_find(&program_symbols, unit, found->name);
        // A variable that this module shares with another one lives in the other. The patch's code was aimed at
        // that instance, so the patch's own copy must not become the one later patches use.
        if (!known && found->global && found->kind == SYMBOL_MUTABLE && program_find_global(module, found->name))
            continue;
        if (!known)
        {
            symbol_add(&program_symbols, unit, found->name, found->kind, found->address)->exported = found->exported;
            continue;
        }
        if (found->kind == SYMBOL_CONST && known->kind == SYMBOL_CONST)
            known->address = found->address;
        if (found->kind != SYMBOL_FUNCTION || known->kind != SYMBOL_FUNCTION)
            continue;
        if (symbol_is_compiler_piece(found->name))
            continue;
        bool seen = false;
        for (u32 e = 0; e < known->entries.count; e++)
            seen = seen || known->entries[e] == found->address;
        if (seen)
            continue;
        for (u32 e = 0; e < known->entries.count; e++)
            if (!arch_redirect(known->entries[e], found->address, &pads, &entries) && !unreachable++)
                log_message(HOTSPLICE_LOG_WARNING, "%s cannot be redirected: it was built without hotsplice's compiler flags", found->name);
        array_push(&known->entries, found->address);
    }
    if (unreachable > 1)
        log_message(HOTSPLICE_LOG_WARNING, "%u functions in total could not be redirected", unreachable);
    if (!os_write_code(pads.data, pads.count) || !os_write_code(entries.data, entries.count))
        log_message(HOTSPLICE_LOG_ERROR, "Could not write into the program's code");
    array_free(&pads);
    array_free(&entries);
}

// Remembers which object is the current one for each patched file, for the next run of the program.
static void manifest_write()
{
    Builder text = {};
    builder_printf(&text, "build\t%s\n", ctx.build_id);
    for (u32 i = 0; i < ctx.units.count; i++)
        if (ctx.units[i].applied_object)
            builder_printf(&text, "unit\t%s\t%s\t%d\t%s\n", ctx.units[i].source, ctx.units[i].applied_object, ctx.units[i].deoptimized,
                           ctx.modules[ctx.units[i].module].path);
    char *path = str_printf("%s/manifest.txt", ctx.cache);
    os_write_file(path, builder_text(&text), text.count);
    free(path);
    builder_free(&text);
}

// Loads one module's part of a patch and switches the module over to it. The mutex must be held.
static bool part_load(const Patch_Part *part)
{
    Image image = {};
    Builder error = {};
    bool ok = platform_apply_patch(part->module, part->library, part->units.data, part->units.count, &image, &error);
    if (ok)
    {
        commit_patch(&image, part->module);
        for (u32 i = 0; i < part->units.count; i++)
        {
            Unit *unit = &ctx.units[(u32)part->units.data[i].unit];
            free(unit->applied_object);
            unit->applied_object = str_copy(part->units.data[i].object);
            if (unit->pending_object && str_eq(unit->pending_object, unit->applied_object))
            {
                free(unit->pending_object);
                unit->pending_object = nullptr;
            }
        }
    }
    else
        log_message(HOTSPLICE_LOG_ERROR, "Could not apply the patch for %s: %s", path_file_name(ctx.modules[part->module].path),
                    builder_text(&error));
    builder_free(&error);
    image_free(&image);
    return ok;
}

// Loads every part of a patch. Returns how many files were switched over, and in `ok` whether every part worked.
// The files of a part that failed stay waiting, and go into the next patch. The mutex must be held.
static u32 patch_load(const Ready_Patch *patch, bool *ok)
{
    // Shared libraries go first and the executable last. A new function is usually added to a library and called
    // from the program, and the caller can only be connected once the function is there.
    u32 files = 0;
    *ok = true;
    for (u32 module = ctx.modules.count; module-- > 0;)
        for (u32 p = 0; p < patch->parts.count; p++)
        {
            const Patch_Part *part = &patch->parts.data[p];
            if (part->module != module)
                continue;
            if (part_load(part))
                files += part->units.count;
            else
                *ok = false;
        }
    if (files)
    {
        ctx.generation++;
        manifest_write();
    }
    return files;
}

// Applies the waiting patch, if there is one. Returns true if the program's code changed.
static bool apply_ready()
{
    os_lock(&ctx.mutex);
    if (!ctx.has_ready)
    {
        os_unlock(&ctx.mutex);
        return false;
    }
    Ready_Patch patch = ctx.ready;
    ctx.ready = {};
    ctx.has_ready = false;
    os_unlock(&ctx.mutex);

    // The build's events may still be waiting in the queue. They go out first, so events always arrive in order.
    if (!on_hotsplice_thread && !ctx.quiet)
        events_flush();

    Array<const char *> files = {};
    for (u32 p = 0; p < patch.parts.count; p++)
        for (u32 i = 0; i < patch.parts[p].units.count; i++)
            array_push(&files, (const char *)ctx.units[(u32)patch.parts[p].units[i].unit].source);
    Hotsplice_Event event = {};
    event.kind = HOTSPLICE_EVENT_PATCH_BEGIN;
    event.ok = true;
    event.files = files.data;
    event.file_count = files.count;
    event_send(event);

    os_lock(&ctx.mutex);
    bool ok;
    u32 loaded = patch_load(&patch, &ok);
    if (!ctx.has_ready && ctx.state == HOTSPLICE_STATE_READY)
        ctx.state = ok ? HOTSPLICE_STATE_IDLE : HOTSPLICE_STATE_FAILED;
    os_unlock(&ctx.mutex);

    event.kind = HOTSPLICE_EVENT_PATCH_END;
    event.ok = ok;
    event_send(event);
    event_simple(HOTSPLICE_EVENT_RELOAD_END, ok, nullptr, nullptr, 0);
    if (loaded)
        log_message(HOTSPLICE_LOG_INFO, "Reloaded %u file%s", loaded, loaded == 1 ? "" : "s");

    array_free(&files);
    ready_patch_free(&patch);
    return loaded > 0;
}

// One round of work: look for changes, and build if there are any that have settled. `forced` skips the settling.
static void check_and_build(bool forced)
{
    os_lock(&ctx.build_mutex);
    os_lock(&ctx.mutex);
    if (!ctx.config.no_file_watching || forced)
        scan_files();
    bool dirty = false;
    for (u32 i = 0; i < ctx.units.count; i++)
        dirty = dirty || ctx.units[i].dirty;
    bool due = dirty && (forced || os_now_ms() - ctx.last_change_ms >= ctx.config.settle_ms);
    os_unlock(&ctx.mutex);
    if (due)
    {
        build_changed();
        if (ctx.config.mode == HOTSPLICE_MODE_AUTOMATIC)
            apply_ready();
    }
    os_unlock(&ctx.build_mutex);
}

static void restart_now(const char *const *arguments)
{
    event_simple(HOTSPLICE_EVENT_RESTART, true, nullptr, nullptr, 0);
    fflush(nullptr);
    os_restart(ctx.executable, arguments ? (char **)arguments : os_original_arguments());
    log_message(HOTSPLICE_LOG_ERROR, "Could not restart %s", ctx.executable);
}

static void worker_main(void *)
{
    on_hotsplice_thread = true;
    u64 next_scan_ms = 0;
    while (!ctx.quit)
    {
        u64 now = os_now_ms();
        os_lock(&ctx.mutex);
        bool forced = ctx.reload_requested;
        ctx.reload_requested = false;
        os_unlock(&ctx.mutex);
        if (forced || now >= next_scan_ms)
        {
            check_and_build(forced);
            next_scan_ms = os_now_ms() + 100;
            if (forced)
            {
                os_lock(&ctx.mutex);
                ctx.rounds++;
                os_unlock(&ctx.mutex);
            }
        }
        if (ctx.restart_requested && ctx.config.mode == HOTSPLICE_MODE_AUTOMATIC)
            restart_now(nullptr);
        if (ctx.has_ready && !ctx.warned_not_polled && os_now_ms() - ctx.ready_since_ms > 3000)
        {
            ctx.warned_not_polled = true;
            fprintf(stderr, "[hotsplice] New code has been waiting for 3 seconds. Call hotsplice_poll() once per frame, or use "
                            "HOTSPLICE_MODE_AUTOMATIC.\n");
        }
        os_sleep_ms(20);
    }
}

// --- Finding out which headers each file includes ---

static void ninja_dependency_found(const char *object, const char *dependency)
{
    // Called with the mutex held. The object names the compile command, which names the source file.
    Symbol *known = symbol_find(&ctx.file_index, 1, object);
    if (!known)
        return;
    u32 unit = (u32)known->address;
    watch_file(dependency, unit);
    ctx.units[unit].dependencies_known = true;
}

// Runs once at startup, in the background: a header change can only trigger a reload once hotsplice knows who
// includes the header. Build systems already know, so they are asked first; the compiler is the fallback.
static void scanner_main(void *)
{
    on_hotsplice_thread = true;
    char *ninja_file = str_printf("%s/build.ninja", ctx.commands_folder);
    if (os_file_exists(ninja_file))
    {
        char *arguments[] = {(char *)"ninja", (char *)"-t", (char *)"deps", nullptr};
        Builder output = {};
        if (os_run(arguments, ctx.commands_folder, &output))
        {
            os_lock(&ctx.mutex);
            ninja_deps_read(builder_text(&output), ctx.commands_folder, ninja_dependency_found);
            os_unlock(&ctx.mutex);
        }
        builder_free(&output);
    }
    free(ninja_file);

    for (u32 i = 0; i < ctx.units.count && !ctx.quit; i++)
    {
        os_lock(&ctx.mutex);
        Unit *unit = &ctx.units[i];
        bool wanted = unit->command >= 0 && !unit->dependencies_known;
        os_unlock(&ctx.mutex);
        if (!wanted)
            continue;
        const Command *command = &ctx.commands[(u32)unit->command];
        // Makefile generators leave a dependency file beside each object.
        char *beside = str_printf("%s.d", command->output);
        if (command->output[0] && os_file_exists(beside))
            watch_dependencies(i, beside, command->folder);
        free(beside);
        if (unit->dependencies_known || (compiler_is_msvc_style(command) && !compiler_is_cl(command)))
            continue;
        char *name = path_safe_name(path_file_name(unit->source));
        char *depfile = str_printf("%s/%s.%u.scan.d", ctx.cache, name, i);
        Array<char *> arguments = {};
        command_for_dependencies(command, depfile, &arguments);
        if (os_run(arguments.data, command->folder, nullptr))
            watch_dependencies(i, depfile, command->folder);
        array_free(&arguments);
        free(depfile);
        free(name);
    }
}

// --- Startup ---

// Finds compile_commands.json: where the user said, or beside the executable, or in a folder above it.
static char *find_compile_commands(const char *configured)
{
    if (configured && configured[0])
    {
        char *given = os_real_path(configured);
        if (str_ends(given, ".json"))
            return given;
        char *inside = str_printf("%s/compile_commands.json", given);
        free(given);
        return inside;
    }
    char *folder = path_folder(ctx.executable);
    for (int depth = 0; depth < 8; depth++)
    {
        const char *places[] = {"%s/compile_commands.json", "%s/build/compile_commands.json"};
        for (int p = 0; p < 2; p++)
        {
            char *candidate = str_printf(places[p], folder);
            if (os_file_exists(candidate))
            {
                free(folder);
                return candidate;
            }
            free(candidate);
        }
        char *parent = path_folder(folder);
        bool top = str_eq(parent, folder);
        free(folder);
        folder = parent;
        if (top)
            break;
    }
    free(folder);
    return nullptr;
}

// Applies the patches of the previous run again, so a restarted program starts with the newest code.
static void reuse_patches()
{
    char *path = str_printf("%s/manifest.txt", ctx.cache);
    u8 *data;
    size_t size;
    bool found = os_read_file(path, &data, &size);
    free(path);
    if (!found)
        return;
    Ready_Patch patch = {};
    bool same_build = false;
    char *line = (char *)data;
    while (*line)
    {
        char *end = line;
        while (*end && *end != '\n')
            end++;
        char *next = *end ? end + 1 : end;
        *end = 0;
        char *fields[5] = {line, nullptr, nullptr, nullptr, nullptr};
        int field_count = 1;
        for (char *c = line; *c && field_count < 5; c++)
            if (*c == '\t')
            {
                *c = 0;
                fields[field_count++] = c + 1;
            }
        if (str_eq(fields[0], "build") && field_count >= 2)
            same_build = str_eq(fields[1], ctx.build_id);
        else if (str_eq(fields[0], "unit") && field_count == 5 && same_build)
        {
            for (u32 i = 0; i < ctx.units.count; i++)
            {
                Unit *unit = &ctx.units[i];
                if (unit->command < 0 || !str_eq(unit->source, fields[1]) || !str_eq(ctx.modules[unit->module].path, fields[4]))
                    continue;
                // An object older than its source is out of date: the file was edited while the program was off.
                u64 object_time = os_file_time(fields[2]);
                if (!object_time || object_time < os_file_time(unit->source))
                    continue;
                unit->deoptimized = fields[3][0] == '1';
                ready_patch_add(&patch, unit->module, unit->command, (i32)i, fields[2]);
            }
        }
        line = next;
    }
    free(data);
    if (!patch.parts.count)
        return;

    Builder output = {};
    bool ok = false;
    u32 loaded = link_patch(&patch, &output) ? patch_load(&patch, &ok) : 0;
    if (loaded)
        log_message(HOTSPLICE_LOG_INFO, "Applied the previous run's changes to %u file%s", loaded, loaded == 1 ? "" : "s");
    else if (output.count)
        log_message(HOTSPLICE_LOG_WARNING, "Could not reuse the previous run's patches: %s", builder_text(&output));
    builder_free(&output);
    ready_patch_free(&patch);
}

// True for the names hotsplice gives the objects and patches it builds: they carry a run's number in hexadecimal
// followed by a count, as in "logic.cpp.3586ff9f.2.1.o" and "patch.3586ff9f.4.so".
static bool cache_name_is_stamped(const char *name)
{
    for (const char *dot = strchr(name, '.'); dot; dot = strchr(dot + 1, '.'))
    {
        const char *c = dot + 1;
        u32 hex_digits = 0, digits = 0;
        while ((*c >= '0' && *c <= '9') || (*c >= 'a' && *c <= 'f'))
            c++, hex_digits++;
        if (hex_digits < 6 || *c != '.')
            continue;
        for (c++; *c >= '0' && *c <= '9'; c++)
            digits++;
        if (digits && *c == '.')
            return true;
    }
    return false;
}

// Removes the objects and patches earlier runs of the program left in the cache folder. The objects the manifest
// still names stay: the next start needs them. Nothing else in the folder is touched.
static void cache_clean()
{
    static const char *const endings[] = {".o", ".obj", ".s", ".dylib", ".so", ".dll", ".pdb", ".lib", ".exp", ".ilk", ".rsp"};
    char *session = str_printf(".%llx.", (unsigned long long)ctx.session);
    Array<char *> names = {};
    os_list_folder(ctx.cache, &names);
    for (u32 i = 0; i < names.count; i++)
    {
        const char *name = names[i];
        bool ours = false;
        for (u32 e = 0; e < sizeof(endings) / sizeof(endings[0]); e++)
            ours = ours || str_ends(name, endings[e]);
        bool keep = !ours || !cache_name_is_stamped(name) || strstr(name, session) != nullptr;
        for (u32 u = 0; u < ctx.units.count && !keep; u++)
            keep = ctx.units[u].applied_object && str_eq(path_file_name(ctx.units[u].applied_object), name);
        if (!keep)
        {
            char *path = path_join(ctx.cache, name);
            os_delete_file(path);
            free(path);
        }
        free(names[i]);
    }
    array_free(&names);
    free(session);
}

#ifdef _WIN32
#include "hotsplice_crash_windows.cpp"
#else
#include "hotsplice_crash_posix.cpp"
#endif

extern "C" bool hotsplice_init(const Hotsplice_Config *config)
{
    if (ctx.running)
        return true;
    ctx = {};
    if (config)
        ctx.config = *config;
    if (ctx.config.compile_commands)
        ctx.config.compile_commands = str_copy(ctx.config.compile_commands);
    if (ctx.config.cache_dir)
        ctx.config.cache_dir = str_copy(ctx.config.cache_dir);
    if (ctx.config.extra_flags)
        ctx.config.extra_flags = str_copy(ctx.config.extra_flags);
    if (!ctx.config.compile_jobs)
        ctx.config.compile_jobs = os_core_count() > 1 ? os_core_count() - 1 : 1;
    if (!ctx.config.settle_ms)
        ctx.config.settle_ms = 100;
    os_mutex_init(&ctx.mutex);
    os_mutex_init(&ctx.build_mutex);
    ctx.session = os_now_ms();

    ctx.executable = os_executable_path();
    Builder error = {};
    Image image = {};
    if (!ctx.executable || !platform_read_program(&image, &error))
    {
        log_message(HOTSPLICE_LOG_ERROR, "hotsplice is off: %s", builder_text(&error));
        builder_free(&error);
        return false;
    }
    // The build id covers every module, so patches of an earlier run are only used again if none was linked since.
    u64 id_low = 0, id_high = 1;
    for (u32 i = 0; i < image.modules.count; i++)
    {
        array_push(&ctx.modules, Module{str_copy(image.modules[i].path)});
        id_low = str_hash(image.modules[i].build_id, str_hash(image.modules[i].path, id_low));
        id_high = str_hash(image.modules[i].path, str_hash(image.modules[i].build_id, id_high));
    }
    snprintf(ctx.build_id, sizeof(ctx.build_id), "%016llx%016llx", (unsigned long long)id_low, (unsigned long long)id_high);
    program_module_count = ctx.modules.count;
    char *commands_path = find_compile_commands(ctx.config.compile_commands);
#ifdef _WIN32
    // MSVC records every compile command in the PDB, so compile_commands.json is optional on Windows.
    bool from_pdb = !commands_path && (commands_path = platform_commands_from_pdb(&ctx.commands)) != nullptr;
    if (!from_pdb)
#endif
    if (!commands_path || !commands_read(commands_path, &ctx.commands, &error))
    {
        log_message(HOTSPLICE_LOG_ERROR, "hotsplice is off: %s",
                    commands_path ? builder_text(&error) : "compile_commands.json not found. Set CMAKE_EXPORT_COMPILE_COMMANDS, or "
                                                           "give its path in Hotsplice_Config.");
        builder_free(&error);
        return false;
    }
#if defined(__linux__)
    // On Linux the program's symbol table does not say which source file a symbol came from. The object files
    // named by the compile commands do.
    elf_assign_units(&image, &ctx.commands);
#endif
    ctx.commands_folder = path_folder(commands_path);
    ctx.cache = ctx.config.cache_dir ? os_real_path(ctx.config.cache_dir) : str_printf("%s/.hotsplice", ctx.commands_folder);
    os_make_folders(ctx.cache);
    char *real_cache = os_real_path(ctx.cache);
    free(ctx.cache);
    ctx.cache = real_cache;

    // Index the compile commands by source file, and by object file for the dependency scan.
    Symbol_Table by_source = {};
    for (u32 i = 0; i < ctx.commands.count; i++)
        symbol_add(&by_source, 0, ctx.commands[i].file, SYMBOL_CONST, i);

    char *own_source = os_real_path(__FILE__);
    u32 with_command = 0;
    for (u32 i = 0; i < image.units.count; i++)
    {
        Unit *unit = array_add(&ctx.units);
        unit->module = image.units[i].module;
        unit->source = str_copy(image.units[i].source);
        unit->object = str_copy(image.units[i].object);
        unit->command = -1;
        Symbol *command = symbol_find(&by_source, 0, unit->source);
        if (!command || str_eq(unit->source, own_source))
            continue;
        // A file the filter turns down is not watched, and its headers are not looked up.
        if (ctx.config.filter && !ctx.config.filter(ctx.config.user, unit->source))
            continue;
        unit->command = (i32)command->address;
        // A file compiled for several targets has several commands; prefer the one that made this object.
        if (!str_eq(ctx.commands[(u32)unit->command].output, unit->object))
            for (u32 c = 0; c < ctx.commands.count; c++)
                if (str_eq(ctx.commands[c].output, unit->object) && str_eq(ctx.commands[c].file, unit->source))
                    unit->command = (i32)c;
        with_command++;
        watch_file(unit->source, i);
        const char *output = ctx.commands[(u32)unit->command].output;
        if (output[0])
            symbol_add(&ctx.file_index, 1, output, SYMBOL_CONST, i);
    }
    free(own_source);
    symbol_table_free(&by_source);

    for (u32 i = 0; i < image.symbols.count; i++)
    {
        const Image_Symbol *symbol = &image.symbols[i];
        if (symbol->global)
            symbol_add(&program_symbols, module_scope(symbol->module), symbol->name, symbol->kind, symbol->address)->exported |= symbol->exported;
        else if (symbol->unit >= 0)
            symbol_add(&program_symbols, symbol->unit, symbol->name, symbol->kind, symbol->address);
    }
    image_free(&image);
    if (!with_command)
        log_message(HOTSPLICE_LOG_WARNING, "None of the program's source files appear in %s", commands_path);
    free(commands_path);
    builder_free(&error);

    ctx.running = true;
    ctx.state = HOTSPLICE_STATE_IDLE;
    if (!ctx.config.no_patch_reuse)
        reuse_patches();
    cache_clean();
    os_thread_start(&ctx.worker, worker_main, nullptr);
    os_thread_start(&ctx.scanner, scanner_main, nullptr);
    log_message(HOTSPLICE_LOG_INFO, "Watching %u source file%s", with_command, with_command == 1 ? "" : "s");
    return true;
}

extern "C" void hotsplice_shutdown(void)
{
    if (!ctx.running)
        return;
    ctx.quit = true;
    os_thread_join(&ctx.worker);
    os_thread_join(&ctx.scanner);
    events_flush();
    ctx.running = false;
    ctx.state = HOTSPLICE_STATE_OFF;
}

extern "C" Hotsplice_Status hotsplice_status(void)
{
    Hotsplice_Status status = {};
    if (!ctx.running)
        return status;
    os_lock(&ctx.mutex);
    status.state = ctx.state;
    status.generation = ctx.generation;
    status.files_building = ctx.files_building;
    status.files_failed = ctx.files_failed;
    os_unlock(&ctx.mutex);
    return status;
}

extern "C" bool hotsplice_poll(void)
{
    if (!ctx.running)
        return false;
    events_flush();
    if (ctx.config.mode == HOTSPLICE_MODE_AUTOMATIC)
        return false;
    return apply_ready();
}

extern "C" void hotsplice_request_reload(void)
{
    if (!ctx.running)
        return;
    os_lock(&ctx.mutex);
    ctx.reload_requested = true;
    os_unlock(&ctx.mutex);
}

extern "C" bool hotsplice_reload_now(uint32_t timeout_ms)
{
    if (!ctx.running)
        return false;
    os_lock(&ctx.mutex);
    u32 round = ctx.rounds;
    ctx.reload_requested = true;
    os_unlock(&ctx.mutex);
    u64 deadline = os_now_ms() + timeout_ms;
    while (ctx.rounds == round)
    {
        if (os_now_ms() >= deadline)
            return false;
        os_sleep_ms(2);
    }
    events_flush();
    if (ctx.config.mode == HOTSPLICE_MODE_SYNCHRONIZED && ctx.has_ready)
        return apply_ready();
    return hotsplice_status().state != HOTSPLICE_STATE_FAILED;
}

extern "C" void hotsplice_request_restart(void)
{
    ctx.restart_requested = true;
}

extern "C" bool hotsplice_wants_restart(void)
{
    return ctx.running && ctx.restart_requested;
}

extern "C" void hotsplice_restart(const char *const *argv)
{
    if (!ctx.running)
        return;
    events_flush();
    restart_now(argv);
}

extern "C" bool hotsplice_set_optimized(const char *source_file, bool optimized)
{
    if (!ctx.running)
        return false;
    char *path = os_real_path(source_file);
    bool found = false;
    os_lock(&ctx.mutex);
    for (u32 i = 0; i < ctx.units.count; i++)
    {
        Unit *unit = &ctx.units[i];
        if (unit->command < 0 || !str_eq(unit->source, path))
            continue;
        found = true;
        if (unit->deoptimized == !optimized)
            continue;
        unit->deoptimized = !optimized;
        unit->dirty = true;
        ctx.reload_requested = true;
    }
    os_unlock(&ctx.mutex);
    free(path);
    return found;
}

extern "C" void hotsplice_reoptimize_all(void)
{
    if (!ctx.running)
        return;
    os_lock(&ctx.mutex);
    for (u32 i = 0; i < ctx.units.count; i++)
        if (ctx.units[i].deoptimized)
        {
            ctx.units[i].deoptimized = false;
            ctx.units[i].dirty = true;
            ctx.reload_requested = true;
        }
    os_unlock(&ctx.mutex);
}

// Does a whole reload on the calling thread, without events, so it works while a debugger holds the program.
extern "C" void hotsplice_debugger_reload(void)
{
    if (!ctx.running)
        return;
    ctx.quiet = true;
    check_and_build(true);
    apply_ready();
    ctx.quiet = false;
}
