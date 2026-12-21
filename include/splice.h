// Splice: reload changed C and C++ functions in a running program.
//
// Call splice_init() first thing in main() and splice_poll() once per frame. Save a source file and the
// functions in it are replaced while the program keeps running. Globals and statics keep their values.
//
// All paths are UTF-8. Strings passed to callbacks are valid until the callback returns.
// With SPLICE_ENABLED=0 every function here is an inline no-op, so your code needs no #if.
#ifndef SPLICE_H
#define SPLICE_H

#include <stdbool.h>
#include <stdint.h>

#ifndef SPLICE_ENABLED
#define SPLICE_ENABLED 0
#endif

#define SPLICE_VERSION "0.1.0"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum Splice_Mode {
    SPLICE_MODE_SYNCHRONIZED, // Default. New code is applied only inside splice_poll().
    SPLICE_MODE_AUTOMATIC,    // New code is applied from Splice's own thread as soon as it is built.
} Splice_Mode;

typedef enum Splice_Log_Level {
    SPLICE_LOG_INFO,
    SPLICE_LOG_WARNING,
    SPLICE_LOG_ERROR,
} Splice_Log_Level;

// One reload sends RELOAD_BEGIN, then COMPILE_BEGIN and COMPILE_END for each file, LINK_BEGIN, LINK_END,
// PATCH_BEGIN, PATCH_END and RELOAD_END. A failed compile or link goes straight to RELOAD_END.
typedef enum Splice_Event_Kind {
    SPLICE_EVENT_LOG,           // log_level, message
    SPLICE_EVENT_RELOAD_BEGIN,  // file_count is the number of files to compile.
    SPLICE_EVENT_COMPILE_BEGIN, // file
    SPLICE_EVENT_COMPILE_END,   // file, ok, output
    SPLICE_EVENT_LINK_BEGIN,
    SPLICE_EVENT_LINK_END,      // ok, output
    SPLICE_EVENT_PATCH_BEGIN,   // files, file_count. The old code is still in place: save and destroy objects here.
    SPLICE_EVENT_PATCH_END,     // files, file_count, ok. The new code is in place: create the objects again here.
    SPLICE_EVENT_RELOAD_END,    // ok
    SPLICE_EVENT_RESTART,       // The process is about to restart. Last chance to flush files.
} Splice_Event_Kind;

typedef struct Splice_Event {
    Splice_Event_Kind kind;
    bool ok;
    uint32_t generation;       // Number of patches applied so far.
    const char *file;          // Source file being compiled.
    const char *output;        // Compiler or linker output. Empty when there is none.
    const char *const *files;  // Source files in the patch.
    uint32_t file_count;
    Splice_Log_Level log_level;
    const char *message;
} Splice_Event;

// In synchronized mode this is called on your thread, inside splice_poll().
// In automatic mode it is called on Splice's thread.
typedef void Splice_Event_Fn(void *user, const Splice_Event *event);

// Return false to leave a source file out of reloading.
typedef bool Splice_Filter_Fn(void *user, const char *source_file);

// Zero is a valid value for every field.
typedef struct Splice_Config {
    Splice_Mode mode;
    const char *compile_commands; // compile_commands.json or the folder holding it. NULL: search upward from the executable.
    const char *cache_dir;        // Where objects and patches go. NULL: ".splice" beside compile_commands.json.
    const char *extra_flags;      // Added to every recompile.
    uint32_t compile_jobs;        // 0: one fewer than the number of cores.
    uint32_t settle_ms;           // How long files must stay unchanged before compiling. 0: 100.
    bool no_file_watching;        // Compile only when splice_request_reload() is called.
    bool no_patch_reuse;          // Do not apply the patches of the previous run at startup.
    Splice_Event_Fn *on_event;    // NULL: log lines go to stderr.
    Splice_Filter_Fn *filter;     // NULL: every source file of the program that has a compile command.
    void *user;
} Splice_Config;

typedef enum Splice_State {
    SPLICE_STATE_OFF,      // Not initialised, or built with SPLICE_ENABLED=0.
    SPLICE_STATE_IDLE,
    SPLICE_STATE_BUILDING,
    SPLICE_STATE_READY,    // A patch is built and waits for splice_poll().
    SPLICE_STATE_FAILED,   // The last build failed. The old code keeps running.
} Splice_State;

typedef struct Splice_Status {
    Splice_State state;
    uint32_t generation;     // Patches applied so far.
    uint32_t files_building;
    uint32_t files_failed;
} Splice_Status;

typedef enum Splice_Crash_Kind {
    SPLICE_CRASH_BAD_ACCESS,
    SPLICE_CRASH_ILLEGAL_INSTRUCTION,
    SPLICE_CRASH_ARITHMETIC,
    SPLICE_CRASH_TRAP,
} Splice_Crash_Kind;

typedef enum Splice_Crash_Action {
    SPLICE_CRASH_PASS,                // Not handled: the next handler, the debugger, or the usual crash.
    SPLICE_CRASH_SKIP_INSTRUCTION,    // Step over the instruction this once.
    SPLICE_CRASH_DISABLE_INSTRUCTION, // Replace the instruction with no-ops, then continue.
    SPLICE_CRASH_LEAVE_FUNCTION,      // Return to the caller with a zero result. Destructors do not run.
} Splice_Crash_Action;

typedef struct Splice_Crash {
    Splice_Crash_Kind kind;
    uintptr_t instruction;
    uintptr_t fault_address;
    const char *function;     // NULL when unknown.
    const uintptr_t *frames;  // Return addresses, innermost first.
    uint32_t frame_count;
} Splice_Crash;

// Called on the crashing thread. Reloads keep building while it runs; call splice_poll() inside it to apply them.
typedef Splice_Crash_Action Splice_Crash_Fn(void *user, const Splice_Crash *crash);

#if SPLICE_ENABLED

// Setup. Pass NULL for the defaults.
bool splice_init(const Splice_Config *config);
void splice_shutdown(void);
Splice_Status splice_status(void);

// Reloading.
bool splice_poll(void);                      // Applies a waiting patch. True if code changed. Never waits for the compiler.
void splice_request_reload(void);            // Check for changed files now, without waiting for them to settle.
bool splice_reload_now(uint32_t timeout_ms); // Checks, builds, waits and applies. False on failure or timeout.

// Hot-restart: start the program again with every patch already applied.
void splice_request_restart(void);
bool splice_wants_restart(void);              // Synchronized mode: check once per frame, then call splice_restart().
void splice_restart(const char *const *argv); // NULL: the original arguments. Does not return.

// Hot-deoptimize: rebuild one file without optimizations and patch it in, or put it back.
bool splice_set_optimized(const char *source_file, bool optimized);
void splice_reoptimize_all(void);

// Crash recovery. NULL handler: print the crash and ask on the terminal what to do.
bool splice_install_crash_handler(Splice_Crash_Fn *handler, void *user);

// Reload while stopped in a debugger: `expr (void)splice_debugger_reload()` in lldb or gdb.
void splice_debugger_reload(void);

#else

static inline bool splice_init(const Splice_Config *config) { (void)config; return false; }
static inline void splice_shutdown(void) {}
static inline Splice_Status splice_status(void) { Splice_Status status = {SPLICE_STATE_OFF, 0, 0, 0}; return status; }
static inline bool splice_poll(void) { return false; }
static inline void splice_request_reload(void) {}
static inline bool splice_reload_now(uint32_t timeout_ms) { (void)timeout_ms; return false; }
static inline void splice_request_restart(void) {}
static inline bool splice_wants_restart(void) { return false; }
static inline void splice_restart(const char *const *argv) { (void)argv; }
static inline bool splice_set_optimized(const char *source_file, bool optimized) { (void)source_file; (void)optimized; return false; }
static inline void splice_reoptimize_all(void) {}
static inline bool splice_install_crash_handler(Splice_Crash_Fn *handler, void *user) { (void)handler; (void)user; return false; }
static inline void splice_debugger_reload(void) {}

#endif

// Put SPLICE_DEOPTIMIZE at the top of a file to build the rest of it without optimizations.
#if defined(__clang__)
#define SPLICE_DEOPTIMIZE _Pragma("clang optimize off")
#elif defined(_MSC_VER)
#define SPLICE_DEOPTIMIZE __pragma(optimize("", off))
#elif defined(__GNUC__)
#define SPLICE_DEOPTIMIZE _Pragma("GCC optimize(\"O0\")")
#else
#define SPLICE_DEOPTIMIZE
#endif

#ifdef __cplusplus
}

// Starts Splice for as long as the object lives. (Not in a namespace called splice: Linux declares a function
// with that name.)
struct Splice_Session {
    bool ok;
    explicit Splice_Session(const Splice_Config *config = nullptr) : ok(splice_init(config)) {}
    ~Splice_Session() { splice_shutdown(); }
    Splice_Session(const Splice_Session &) = delete;
    Splice_Session &operator=(const Splice_Session &) = delete;
};
#endif

#endif
