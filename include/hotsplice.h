// hotsplice: reload changed C and C++ functions in a running program.
//
// Call hotsplice_init() first thing in main() and hotsplice_poll() once per frame. Save a source file and the
// functions in it are replaced while the program keeps running. Globals and statics keep their values.
//
// All paths are UTF-8. Strings passed to callbacks are valid until the callback returns.
// With HOTSPLICE_ENABLED=0 every function here is an inline no-op, so your code needs no #if.
#ifndef HOTSPLICE_H
#define HOTSPLICE_H

#include <stdbool.h>
#include <stdint.h>

#ifndef HOTSPLICE_ENABLED
#define HOTSPLICE_ENABLED 0
#endif

#define HOTSPLICE_VERSION "0.1.0"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum Hotsplice_Mode {
    HOTSPLICE_MODE_SYNCHRONIZED, // Default. New code is applied only inside hotsplice_poll().
    HOTSPLICE_MODE_AUTOMATIC,    // New code is applied from hotsplice's own thread as soon as it is built.
} Hotsplice_Mode;

typedef enum Hotsplice_Log_Level {
    HOTSPLICE_LOG_INFO,
    HOTSPLICE_LOG_WARNING,
    HOTSPLICE_LOG_ERROR,
} Hotsplice_Log_Level;

// One reload sends RELOAD_BEGIN, then COMPILE_BEGIN and COMPILE_END for each file, LINK_BEGIN, LINK_END,
// PATCH_BEGIN, PATCH_END and RELOAD_END. A failed compile or link goes straight to RELOAD_END.
typedef enum Hotsplice_Event_Kind {
    HOTSPLICE_EVENT_LOG,           // log_level, message
    HOTSPLICE_EVENT_RELOAD_BEGIN,  // file_count is the number of files to compile.
    HOTSPLICE_EVENT_COMPILE_BEGIN, // file
    HOTSPLICE_EVENT_COMPILE_END,   // file, ok, output
    HOTSPLICE_EVENT_LINK_BEGIN,
    HOTSPLICE_EVENT_LINK_END,      // ok, output
    HOTSPLICE_EVENT_PATCH_BEGIN,   // files, file_count. The old code is still in place: save and destroy objects here.
    HOTSPLICE_EVENT_PATCH_END,     // files, file_count, ok. The new code is in place: create the objects again here.
    HOTSPLICE_EVENT_RELOAD_END,    // ok
    HOTSPLICE_EVENT_RESTART,       // The process is about to restart. Last chance to flush files.
} Hotsplice_Event_Kind;

typedef struct Hotsplice_Event {
    Hotsplice_Event_Kind kind;
    bool ok;
    uint32_t generation;       // Number of patches applied so far.
    const char *file;          // Source file being compiled.
    const char *output;        // Compiler or linker output. Empty when there is none.
    const char *const *files;  // Source files in the patch.
    uint32_t file_count;
    Hotsplice_Log_Level log_level;
    const char *message;
} Hotsplice_Event;

// In synchronized mode this is called on your thread, inside hotsplice_poll().
// In automatic mode it is called on hotsplice's thread.
typedef void Hotsplice_Event_Fn(void *user, const Hotsplice_Event *event);

// Return false to leave a source file out of reloading.
typedef bool Hotsplice_Filter_Fn(void *user, const char *source_file);

// Zero is a valid value for every field.
typedef struct Hotsplice_Config {
    Hotsplice_Mode mode;
    const char *compile_commands; // compile_commands.json or the folder holding it. NULL: search upward from the executable.
    const char *cache_dir;        // Where objects and patches go. NULL: ".hotsplice" beside compile_commands.json.
    const char *extra_flags;      // Added to every recompile.
    uint32_t compile_jobs;        // 0: one fewer than the number of cores.
    uint32_t settle_ms;           // How long files must stay unchanged before compiling. 0: 100.
    bool no_file_watching;        // Compile only when hotsplice_request_reload() is called.
    bool no_patch_reuse;          // Do not apply the patches of the previous run at startup.
    Hotsplice_Event_Fn *on_event;    // NULL: log lines go to stderr.
    Hotsplice_Filter_Fn *filter;     // NULL: every source file of the program that has a compile command.
    void *user;
} Hotsplice_Config;

typedef enum Hotsplice_State {
    HOTSPLICE_STATE_OFF,      // Not initialised, or built with HOTSPLICE_ENABLED=0.
    HOTSPLICE_STATE_IDLE,
    HOTSPLICE_STATE_BUILDING,
    HOTSPLICE_STATE_READY,    // A patch is built and waits for hotsplice_poll().
    HOTSPLICE_STATE_FAILED,   // The last build failed. The old code keeps running.
} Hotsplice_State;

typedef struct Hotsplice_Status {
    Hotsplice_State state;
    uint32_t generation;     // Patches applied so far.
    uint32_t files_building;
    uint32_t files_failed;
} Hotsplice_Status;

typedef enum Hotsplice_Crash_Kind {
    HOTSPLICE_CRASH_BAD_ACCESS,
    HOTSPLICE_CRASH_ILLEGAL_INSTRUCTION,
    HOTSPLICE_CRASH_ARITHMETIC,
    HOTSPLICE_CRASH_TRAP,
} Hotsplice_Crash_Kind;

typedef enum Hotsplice_Crash_Action {
    HOTSPLICE_CRASH_PASS,                // Not handled: the next handler, the debugger, or the usual crash.
    HOTSPLICE_CRASH_SKIP_INSTRUCTION,    // Step over the instruction this once.
    HOTSPLICE_CRASH_DISABLE_INSTRUCTION, // Replace the instruction with no-ops, then continue.
    HOTSPLICE_CRASH_LEAVE_FUNCTION,      // Return to the caller with a zero result. Destructors do not run.
} Hotsplice_Crash_Action;

typedef struct Hotsplice_Crash {
    Hotsplice_Crash_Kind kind;
    uintptr_t instruction;
    uintptr_t fault_address;
    const char *function;     // NULL when unknown.
    const uintptr_t *frames;  // Return addresses, innermost first.
    uint32_t frame_count;
} Hotsplice_Crash;

// Called on the crashing thread. Reloads keep building while it runs; call hotsplice_poll() inside it to apply them.
typedef Hotsplice_Crash_Action Hotsplice_Crash_Fn(void *user, const Hotsplice_Crash *crash);

#if HOTSPLICE_ENABLED

// Setup. Pass NULL for the defaults.
bool hotsplice_init(const Hotsplice_Config *config);
void hotsplice_shutdown(void);
Hotsplice_Status hotsplice_status(void);

// Reloading.
bool hotsplice_poll(void);                      // Applies a waiting patch. True if code changed. Never waits for the compiler.
void hotsplice_request_reload(void);            // Check for changed files now, without waiting for them to settle.
bool hotsplice_reload_now(uint32_t timeout_ms); // Checks, builds, waits and applies. False on failure or timeout.

// Hot-restart: start the program again with every patch already applied.
void hotsplice_request_restart(void);
bool hotsplice_wants_restart(void);              // Synchronized mode: check once per frame, then call hotsplice_restart().
void hotsplice_restart(const char *const *argv); // NULL: the original arguments. Does not return.

// Hot-deoptimize: rebuild one file without optimizations and patch it in, or put it back.
bool hotsplice_set_optimized(const char *source_file, bool optimized);
void hotsplice_reoptimize_all(void);

// Crash recovery. NULL handler: print the crash and ask on the terminal what to do.
bool hotsplice_install_crash_handler(Hotsplice_Crash_Fn *handler, void *user);

// Reload while stopped in a debugger: `expr (void)hotsplice_debugger_reload()` in lldb or gdb.
void hotsplice_debugger_reload(void);

#else

static inline bool hotsplice_init(const Hotsplice_Config *config) { (void)config; return false; }
static inline void hotsplice_shutdown(void) {}
static inline Hotsplice_Status hotsplice_status(void) { Hotsplice_Status status = {HOTSPLICE_STATE_OFF, 0, 0, 0}; return status; }
static inline bool hotsplice_poll(void) { return false; }
static inline void hotsplice_request_reload(void) {}
static inline bool hotsplice_reload_now(uint32_t timeout_ms) { (void)timeout_ms; return false; }
static inline void hotsplice_request_restart(void) {}
static inline bool hotsplice_wants_restart(void) { return false; }
static inline void hotsplice_restart(const char *const *argv) { (void)argv; }
static inline bool hotsplice_set_optimized(const char *source_file, bool optimized) { (void)source_file; (void)optimized; return false; }
static inline void hotsplice_reoptimize_all(void) {}
static inline bool hotsplice_install_crash_handler(Hotsplice_Crash_Fn *handler, void *user) { (void)handler; (void)user; return false; }
static inline void hotsplice_debugger_reload(void) {}

#endif

// Put HOTSPLICE_DEOPTIMIZE at the top of a file to build the rest of it without optimizations.
#if defined(__clang__)
#define HOTSPLICE_DEOPTIMIZE _Pragma("clang optimize off")
#elif defined(_MSC_VER)
#define HOTSPLICE_DEOPTIMIZE __pragma(optimize("", off))
#elif defined(__GNUC__)
#define HOTSPLICE_DEOPTIMIZE _Pragma("GCC optimize(\"O0\")")
#else
#define HOTSPLICE_DEOPTIMIZE
#endif

#ifdef __cplusplus
}

namespace hotsplice {
// Starts hotsplice for as long as the object lives.
struct Session {
    bool ok;
    explicit Session(const Hotsplice_Config *config = nullptr) : ok(hotsplice_init(config)) {}
    ~Session() { hotsplice_shutdown(); }
    Session(const Session &) = delete;
    Session &operator=(const Session &) = delete;
};
}
#endif

#endif
