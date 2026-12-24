# hotsplice

hotsplice reloads changed C and C++ functions in a running program. You save a source file, hotsplice recompiles it in
the background, and the running program switches to the new code. Globals and statics keep their values. Your code
needs no restructuring: no plugin interface and no split into a shared library.

It is free and open source (MIT), and it is a library you link into your own program, with no separate tool to run.

| Platform | Compilers | State |
|---|---|---|
| macOS arm64 | Apple clang | Tested |
| Linux x64 | gcc, clang | Tested |
| Windows x64 | MSVC | Tested |

## Quick start (CMake)

```cmake
add_subdirectory(hotsplice)
add_executable(game main.c)
hotsplice_enable(game)      # also name every library of yours the program uses, static or shared
```

```c
#include "hotsplice.h"

int main(void)
{
    hotsplice_init(NULL);
    for (;;)
    {
        hotsplice_poll();   // new code is swapped in here, once per frame
        update_and_draw();
    }
}
```

Build, run, edit a function, save. `hotsplice_enable` adds the compiler flags hotsplice needs and defines
`HOTSPLICE_ENABLED=1`. In Release and MinSizeRel builds it does nothing, and `hotsplice.h` turns every call into an
inline no-op, so the calls can stay in shipping code.

hotsplice finds what to recompile from `compile_commands.json`, so set `CMAKE_EXPORT_COMPILE_COMMANDS` to `ON`.

## Without CMake

Compile `src/hotsplice.cpp` (it includes the other files) as C++17 with `-fno-exceptions -fno-rtti`, and link it into
your program. It does not use the C++ standard library, so a C program can link it with a C compiler. Then build
your own code with:

| | Flags |
|---|---|
| gcc and clang, everywhere | `-DHOTSPLICE_ENABLED=1 -g -fno-omit-frame-pointer` |
| gcc and clang, arm64 | `-fpatchable-function-entry=5,4` |
| gcc and clang, x64 | `-fpatchable-function-entry=18,16 -falign-functions=16` |
| Apple clang, linking | `-Wl,-no_deduplicate`, and not `-Wl,-dead_strip` |
| MSVC, compiling | `/DHOTSPLICE_ENABLED=1 /Zi /Gy` (`/Z7` works too) |
| MSVC, linking | `/DEBUG /FUNCTIONPADMIN:16 /OPT:NOREF /OPT:NOICF /INCREMENTAL:NO` |

A shared library of yours is built with the same flags, and on macOS and MSVC linked with the same ones. hotsplice itself goes
into the executable only.

On macOS and Linux a `compile_commands.json` must exist in the executable's folder or one above it. Pass its path
in `Hotsplice_Config.compile_commands` if it is somewhere else. On Windows it is optional: MSVC records every compile
command in the PDB, and hotsplice reads them from there when it finds no `compile_commands.json`.

## What a reload does

| Thing in the changed file | After the reload |
|---|---|
| Functions, member functions, static functions | Every caller runs the new version. |
| Read-only data (`const` tables, string literals) | New code uses the new data. |
| Globals, statics, function-local statics, thread-locals | They keep their current values. New code uses the existing instances. |
| New functions and new plain variables | They work. A new variable keeps its value through later reloads. |
| A header | Every source file that includes it is rebuilt. |

A compile error leaves the old code running and reports the compiler's output. Fix the error, save again.

### Limits

- **Struct layout.** Data in memory is not converted, so objects made before a reload keep the shape they had.
  See [Changing a struct](#changing-a-struct).
- **Code that is already running.** A function that is on the stack keeps running its old code until it returns.
  This includes `main` and your main loop, so put the work in functions the loop calls.
- **New globals that need a constructor** or a run-time initial value start zeroed, and stay that way until the
  program is built normally again. A static inside a function does not have this limit: it is initialized the
  first time the function runs.
- **New thread-local variables** are not supported. Existing ones work.
- **Optimized builds** work, with the limits optimization brings: code inlined into a function changes only when
  that function is reloaded too, and a variable the optimizer removed or split apart is new to the program when a
  hot-deoptimized file refers to it.
- **Shared libraries loaded late.** A shared library of yours is reloaded if it was loaded before `hotsplice_init`
  ran, which covers every library the program is linked against. One loaded after that, with `dlopen` or
  `LoadLibrary`, is not. On Linux the thread-local variables of a library that was loaded with `dlopen` are not
  supported either.
- **Precompiled headers.** A change to a header inside a precompiled header needs a normal build.
- **Windows only.** A patch cannot call a function from a DLL the program does not already import; that gives an
  error asking for a rebuild. Hot-restart starts a new process, so a debugger attached to the old one does not
  follow. A stack overflow is not recovered by the crash handler.

## Changing a struct

A reload replaces code. It does not touch the objects already in memory. That matters when you change the shape
of a struct:

```c
typedef struct Particle {
    float x, y;
    float life;      // added while the program runs
} Particle;
```

After the reload every function reads `life` at its new place in the struct, but the particles allocated earlier
are still the old size and have no such field. Reading it gives garbage. You have two ways to deal with this.

### 1. Rebuild the objects around the reload

hotsplice tells you when the swap happens. Just before it, `PATCH_BEGIN` is sent: the old code is still running, so
this is the moment to free the objects, or to save what you need from them in a form that does not depend on the
struct. Just after it, `PATCH_END` is sent: the new code is running, so this is the moment to create them again.

```c
static void on_event(void *user, const Hotsplice_Event *event)
{
    Game *game = user;
    if (event->kind == HOTSPLICE_EVENT_PATCH_BEGIN)
        particles_free(game);       // old code, old struct
    if (event->kind == HOTSPLICE_EVENT_PATCH_END)
        particles_create(game);     // new code, new struct
}

Hotsplice_Config config = {0};
config.on_event = on_event;
config.user = &game;
hotsplice_init(&config);
```

`PATCH_END` arrives even when applying the patch failed (`event->ok` is false and the old code stays), so create
the objects again either way. In synchronized mode both events are sent on your thread, inside `hotsplice_poll()`.
`event->files` lists the source files in the patch if you want to react only to some.

This keeps the program running and keeps all the state you did not throw away. It suits a few known systems you
iterate on a lot.

### 2. Hot-restart

Hot-restart ends the process and starts the same executable again, with the same arguments. The new process loads
every edit you have made as soon as it calls `hotsplice_init()`, so everything created after that is created by the
new code. Nothing is recompiled, so it takes about as long as starting the program.

```c
if (key_pressed(KEY_F5))
    hotsplice_request_restart();

// once per frame, at a point where it is safe to stop:
if (hotsplice_wants_restart())
{
    save_settings();
    hotsplice_restart(NULL);   // does not return
}
```

You lose whatever was in memory, unless you save it and load it again yourself. It suits changes that touch a lot
of data at once, where rebuilding objects by hand is not worth it.

Two things come from the executable as it was last built, and no reload or hot-restart changes them:

- **`main` itself, and anything that runs before `hotsplice_init()`.** `main` is already running when the edits are
  loaded. Keep it tiny: call `hotsplice_init()`, then call another function that does the real work. That function,
  its local variables and everything it calls are then the new versions.
- **The storage of global variables.** A global that holds a struct directly, such as `static Game game;`, has its
  size fixed when the executable is linked. If the struct grows, new code writes past the end of it. After changing
  the layout of a struct that a global holds directly, do a normal build. If you want hot-restart to cover your
  main state, allocate it instead (`Game *game = calloc(1, sizeof(Game));`) in code that runs after
  `hotsplice_init()`.

## Features

**Two modes.** In synchronized mode (the default) new code is applied only inside `hotsplice_poll()`, so it never
changes in the middle of a frame. In automatic mode hotsplice applies it from its own thread as soon as it is built.

**Events.** `Hotsplice_Config.on_event` receives log lines and each step of a reload: compile, link, patch. Two of
them matter most: `PATCH_BEGIN` is sent just before the code is swapped and `PATCH_END` just after. See
[Changing a struct](#changing-a-struct) for what they are for.

**Manual reload.** `hotsplice_request_reload()` checks for changes now. `hotsplice_reload_now(timeout_ms)` builds and
applies before it returns. Set `no_file_watching` to reload only on request.

**Hot-restart.** Starts the program again with every edit already in place, without a full build. See
[Changing a struct](#changing-a-struct). After any restart hotsplice also reapplies the previous run's patches, as long
as the executable has not been rebuilt since.

**Hot-deoptimize.** `hotsplice_set_optimized(file, false)` rebuilds one file without optimizations and patches it in,
so you can debug that file in an optimized build. `hotsplice_reoptimize_all()` puts everything back.

**Crash recovery.** `hotsplice_install_crash_handler(NULL, NULL)` catches a crash and asks on the terminal what to do:
leave the function, skip the instruction, disable the instruction, or crash. You can fix the code and save while it
waits; the fix is loaded before the program continues. Pass your own handler to decide in code. Set the environment
variable `HOTSPLICE_CRASH_ACTION` to `leave`, `skip`, `disable` or `pass` to answer without a terminal. When the program
runs under a debugger, the debugger sees the crash first.

**Reload from a debugger.** While stopped at a breakpoint, run `expr (void)hotsplice_debugger_reload()` in lldb or
`call (void)hotsplice_debugger_reload()` in gdb.

**Shared libraries.** A program split into an executable and shared libraries of its own reloads as one program:
an edit to a file of a library is patched into that library, and one reload can change several of them. Name the
libraries in `hotsplice_enable(game engine physics)`. Libraries without debug information and the system's own are
left alone.

**Filter.** `Hotsplice_Config.filter` chooses which source files are watched, for example only your own code and not
vendored libraries.

The whole API is in [include/hotsplice.h](include/hotsplice.h).

## How it works

1. At start-up hotsplice reads the symbol tables of the executable and of your shared libraries, and
   `compile_commands.json`, and works out which source file every function and variable came from.
2. A background thread watches the source files and the headers they include.
3. A changed file is recompiled with its original command into a new object file in the cache folder.
4. The new objects are linked into a small shared library, the patch, which the program loads. There is one patch
   for the executable and one for each of your shared libraries that changed.
5. References from the patch to existing globals and statics are pointed at the program's instances, so there is
   one copy of every variable.
6. The start of each old function is overwritten with a jump to the new one. Every earlier version is redirected
   to the newest.

Each function is built with a few unused bytes before it, which is where the jump goes; that is what
`-fpatchable-function-entry` is for. The jump is written so that other threads can be running the function
meanwhile.

Patches are ordinary shared libraries with debug information, so a debugger shows the new code with its source.

## Tests

`tests/run.sh <hotsplice folder> <work folder>` builds a small program, edits its sources while it runs and checks
what it prints. On Windows the same checks are in `python tests\run_windows.py <hotsplice folder> <work folder>`.
`ctest` runs whichever fits. `TEST_BUILD_TYPE=RelWithDebInfo` tests an optimized build.

## License

MIT. See [LICENSE](LICENSE).
