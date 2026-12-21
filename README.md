# Splice

Splice reloads changed C and C++ functions in a running program. You save a source file, Splice recompiles it in
the background, and the running program switches to the new code. Globals and statics keep their values. Your code
needs no restructuring: no plugin interface and no split into a shared library.

It is free and open source (MIT), and it is a library you link into your own program, with no separate tool to run.

| Platform | Compilers | State |
|---|---|---|
| macOS arm64 | Apple clang | Tested |
| Linux x64 | gcc, clang | Tested |
| Windows x64 | MSVC | See [Windows](#windows) |

## Quick start (CMake)

```cmake
add_subdirectory(splice)
add_executable(game main.c)
splice_enable(game)      # also name every static library of yours that goes into the program
```

```c
#include "splice.h"

int main(void)
{
    splice_init(NULL);
    for (;;)
    {
        splice_poll();   // new code is swapped in here, once per frame
        update_and_draw();
    }
}
```

Build, run, edit a function, save. `splice_enable` adds the compiler flags Splice needs and defines
`SPLICE_ENABLED=1`. In Release and MinSizeRel builds it does nothing, and `splice.h` turns every call into an
inline no-op, so the calls can stay in shipping code.

Splice finds what to recompile from `compile_commands.json`, so set `CMAKE_EXPORT_COMPILE_COMMANDS` to `ON`.

## Without CMake

Compile `src/splice.cpp` (it includes the other files) as C++17 with `-fno-exceptions -fno-rtti`, and link it into
your program. It does not use the C++ standard library, so a C program can link it with a C compiler. Then build
your own code with:

| | Flags |
|---|---|
| Everywhere | `-DSPLICE_ENABLED=1 -g -fno-omit-frame-pointer` |
| arm64 | `-fpatchable-function-entry=5,4` |
| x64 | `-fpatchable-function-entry=18,16 -falign-functions=16` |

A `compile_commands.json` must exist in the build folder or a parent of the executable's folder. Pass its path in
`Splice_Config.compile_commands` if it is somewhere else.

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

- **Struct layout.** Data in memory is not converted. If you add a field to a struct that objects already use, old
  objects have the old layout. Destroy and recreate them in the `PATCH_BEGIN` and `PATCH_END` events, or use
  hot-restart.
- **Code that is already running.** A function that is on the stack keeps running its old code until it returns.
  This includes `main` and your main loop, so put the work in functions the loop calls.
- **New globals that need a constructor** or a run-time initial value start zeroed. Hot-restart picks them up.
- **New thread-local variables** are not supported. Existing ones work.
- **Optimized builds** work, with the limits optimization brings: code inlined into a function changes only when
  that function is reloaded too, and a variable the optimizer removed or split apart is new to the program when a
  hot-deoptimized file refers to it.
- **Shared libraries** your project builds are not reloaded. The executable and the static libraries linked into it
  are.

## Features

**Two modes.** In synchronized mode (the default) new code is applied only inside `splice_poll()`, so it never
changes in the middle of a frame. In automatic mode Splice applies it from its own thread as soon as it is built.

**Events.** `Splice_Config.on_event` receives log lines and each step of a reload: compile, link, patch. Use
`PATCH_BEGIN` and `PATCH_END` to save and rebuild state that depends on the code.

**Manual reload.** `splice_request_reload()` checks for changes now. `splice_reload_now(timeout_ms)` builds and
applies before it returns. Set `no_file_watching` to reload only on request.

**Hot-restart.** `splice_request_restart()` starts the program again with every patch already applied. Use it for
changes a reload cannot make, such as a struct layout. After a normal restart Splice also reapplies the previous
run's patches as long as the executable has not been rebuilt.

**Hot-deoptimize.** `splice_set_optimized(file, false)` rebuilds one file without optimizations and patches it in,
so you can debug that file in an optimized build. `splice_reoptimize_all()` puts everything back.

**Crash recovery.** `splice_install_crash_handler(NULL, NULL)` catches a crash and asks on the terminal what to do:
leave the function, skip the instruction, disable the instruction, or crash. You can fix the code and save while it
waits; the fix is loaded before the program continues. Pass your own handler to decide in code. Set the environment
variable `SPLICE_CRASH_ACTION` to `leave`, `skip`, `disable` or `pass` to answer without a terminal. When the program
runs under a debugger, the debugger sees the crash first.

**Reload from a debugger.** While stopped at a breakpoint, run `expr (void)splice_debugger_reload()` in lldb or
`call (void)splice_debugger_reload()` in gdb.

**Filter.** `Splice_Config.filter` chooses which source files are watched, for example only your own code and not
vendored libraries.

The whole API is in [include/splice.h](include/splice.h).

## How it works

1. At start-up Splice reads the program's own symbol table and `compile_commands.json`, and works out which source
   file every function and variable came from.
2. A background thread watches the source files and the headers they include.
3. A changed file is recompiled with its original command into a new object file in the cache folder.
4. The new objects are linked into a small shared library, the patch, which the program loads.
5. References from the patch to existing globals and statics are pointed at the program's instances, so there is
   one copy of every variable.
6. The start of each old function is overwritten with a jump to the new one. Every earlier version is redirected
   to the newest.

Each function is built with a few unused bytes before it, which is where the jump goes; that is what
`-fpatchable-function-entry` is for. The jump is written so that other threads can be running the function
meanwhile.

Patches are ordinary shared libraries with debug information, so a debugger shows the new code with its source.

## Tests

`tests/run.sh <splice folder> <work folder>` builds a small program, edits its sources while it runs and checks
what it prints. `ctest` runs the same thing. `TEST_BUILD_TYPE=RelWithDebInfo` tests an optimized build.

## License

MIT. See [LICENSE](LICENSE).
