#!/bin/bash
# Builds a copy of tests/project, runs it, edits its sources while it runs and checks what it prints.
# Usage: run.sh <hotsplice folder> <work folder>
set -u
hotsplice_dir=$1
work=$2
log=$work/log.txt
failures=0
# The crash check must not wait for someone to answer on the terminal.
export HOTSPLICE_CRASH_ACTION=${HOTSPLICE_CRASH_ACTION:-leave}

rm -rf "$work"
mkdir -p "$work"
cp -R "$hotsplice_dir/tests/project" "$work/project"
src=$work/project
# TEST_CMAKE_ARGS adds settings, for example to try other compiler or linker flags.
cmake -S "$src" -B "$work/build" -G Ninja -DCMAKE_BUILD_TYPE=${TEST_BUILD_TYPE:-Debug} -DHOTSPLICE_DIR="$hotsplice_dir" ${TEST_CMAKE_ARGS:-} > "$work/configure.txt" 2>&1 &&
    cmake --build "$work/build" > "$work/build.txt" 2>&1 || { echo "FAIL: the test project did not build"; tail -20 "$work/build.txt"; exit 1; }

# Starts the program in the build folder; extra arguments are environment settings.
start() {
    : > "$log"
    (cd "$work/build" && exec env "$@" ./host >> "$log" 2>&1) &
    pid=$!
}

stop() {
    touch "$work/build/stop"
    for _ in $(seq 100); do kill -0 $pid 2>/dev/null || break; sleep 0.1; done
    kill -9 $pid 2>/dev/null
    rm -f "$work/build/stop"
}

# Waits until a new line of output matches the pattern. A fourth argument gives the line count to look from: 0 for
# a line the program prints as it starts, or an earlier count for two checks on one action, where the second line
# could arrive before the first check returns.
expect() {
    local what=$1 pattern=$2 seconds=${3:-30}
    local from=${4:-$(wc -l < "$log")}
    for _ in $(seq $((seconds * 10))); do
        if tail -n +$((from + 1)) "$log" | grep -E -q -- "$pattern"; then echo "ok:   $what"; return 0; fi
        sleep 0.1
    done
    echo "FAIL: $what (no line matching: $pattern)"
    failures=$((failures + 1))
    cp "$log" "$work/failure-$failures.txt" # The log is cleared at the next start; keep what led to this.
    tail -5 "$log" | sed 's/^/      /'
    return 1
}

# Checks that nothing printed so far matches the pattern.
never() {
    local what=$1 pattern=$2
    if grep -E -q -- "$pattern" "$log"; then
        echo "FAIL: $what"
        failures=$((failures + 1))
        cp "$log" "$work/failure-$failures.txt"
        grep -E -m 3 -- "$pattern" "$log" | sed 's/^/      /'
    else
        echo "ok:   $what"
    fi
}

# Replaces text in a source file. Sleeps first so the change always gets a new timestamp.
edit() {
    local file=$1 from=$2 to=$3
    sleep 0.3
    python3 - "$src/$file" "$from" "$to" <<'PY'
import sys
path, old, new = sys.argv[1:4]
text = open(path).read()
if old not in text:
    sys.exit("edit: '%s' not found in %s" % (old, path))
open(path, "w").write(text.replace(old, new))
PY
}

if [ "$(uname)" = Darwin ]; then
    echo "== The linked program"
    # A reload also works without this room when the patch happens to load nearby, so it is checked by itself.
    # The compiler's own helpers (___clang_...) never have it.
    for module in host libshlib.dylib; do
        without=$(otool -tV "$work/build/$module" | awk -v objects="$(nm -gU "$work"/build/CMakeFiles/{host,shlib}.dir/*.o | awk '$2 == "T" && $3 !~ /^___clang/ { print $3 }' | tr '\n' ' ')" '
            BEGIN { count = split(objects, names, " "); for (i = 1; i <= count; i++) ours[names[i] ":"] = 1 }
            $1 in ours { seen++; if (room < 4) print $1 }
            { room = $2 == "nop" ? room + 1 : 0 }
            END { if (!seen) print "no function found" }')
        if [ -z "$without" ]; then echo "ok:   every function of $module has room for a jump"
        else echo "FAIL: functions of $module without room for a jump: $(echo $without)"; failures=$((failures + 1)); fi
    done
fi

echo "== Synchronized mode"
start
expect "the program starts with hotsplice on" "^start ok=1 compute=1 other=5" 30 0
expect "values before any edit" "tick compute=1 table=10 header=1 other=5 helper=3 method=8 extra=0 back=0"
expect "the shared library's values before any edit" " shlib=11 uses=111$"

edit logic.cpp "return 1;" "return 2;"
expect "a changed function takes effect" "tick compute=2 "

edit logic.cpp "{10, 20, 30}" "{11, 20, 30}"
expect "a changed read-only table takes effect" "tick compute=2 table=11 "

edit logic.cpp "return base + 7;" "return base + 9;"
expect "a changed member function takes effect" " method=10 "

edit logic.cpp "return twice(0);" "return twice(21);"
expect "a call to a static function in the same file works" " extra=42 "

edit other.c "return 5 +" "return 6 +"
expect "a changed C file takes effect" " other=6 "

edit rich.cpp "return value * 2;" "return value * 3;"
expect "a lambda changes, in a file using containers and exceptions" " rich=25 "
edit rich.cpp "return side * side;" "return side * side + 1;"
expect "a virtual function changes for an object made by old code" " rich=26 "

edit logic.cpp "return value + 1;" "return value + 2;"
expect "a function changes while other threads are running it" " spin=2 spins=[1-9]"

edit helper.cpp "return 3 +" "return 4 +"
expect "a changed file in a static library takes effect" " helper=4 "

edit shlib.cpp "return 1 +" "return 2 +"
expect "a changed function in a shared library takes effect" " shlib=12 uses=112$"
edit shlib_inner.cpp "return step;" "return step + 10;"
expect "a changed function that the library does not export takes effect" " shlib=22 uses=122$"
edit uses.cpp "return 100 *" "return 200 *"
expect "changed code in the program still reaches the library" " shlib=22 uses=222$"

mark=$(wc -l < "$log")
edit shared.h "(void) { return 1; }" "(void) { return 2; }"
expect "a changed header rebuilds the files that include it" " header=2 other=6 helper=5 " 30 $mark
expect "one reload can change the program and a library together" " shlib=23 uses=223$" 30 $mark

edit logic.cpp "int logic_extra() { return twice(21); }" "static int added = 5;
static int grow() { return added++; }
int logic_extra() { return grow(); }"
expect "a new variable and a new function work" " extra=[0-9]+ "
edit logic.cpp "return added++;" "return 1000 + added++;"
expect "a variable added by a patch keeps its value in the next patch" " extra=10[1-9][0-9] "

edit logic.cpp "return 2;" "return 2 +;"
# The compiler's message can start on a later line of the event's output than the event's own line.
expect "a compile error is reported with the compiler's message" "error: "
if grep -q "^event COMPILE_END ok=0 " "$log"; then echo "ok:   the failed compile is reported as failed"; else echo "FAIL: the failed compile is reported as failed"; failures=$((failures + 1)); fi
expect "the old code keeps running after a compile error" "tick compute=2 "
edit logic.cpp "return 2 +;" "return 3;"
expect "fixing the error reloads" "tick compute=3 "

expect_order=$(grep -E "^event " "$log" | head -8 | awk '{print $2}' | tr '\n' ' ')
if [ "$expect_order" = "RELOAD_BEGIN COMPILE_BEGIN COMPILE_END LINK_BEGIN LINK_END PATCH_BEGIN PATCH_END RELOAD_END " ]; then
    echo "ok:   events arrive in order"
else
    echo "FAIL: events arrive in order (got: $expect_order)"; failures=$((failures + 1))
fi

mark=$(wc -l < "$log")
touch "$work/build/deoptimize"
expect "hot-deoptimize rebuilds the file" "deoptimize found=1" 30 $mark
expect "hot-deoptimize patches the file in" "event PATCH_END ok=1" 30 $mark
grep -q -- "-O0" "$log" && true
touch "$work/build/reoptimize"
expect "re-optimizing patches the file in" "event PATCH_END ok=1"

edit other.c "return 6 +" "return 7 +"
sleep 0.5
touch "$work/build/debugger"
expect "a reload from the debugger call works" " other=7 "

touch "$work/build/crash"
expect "crash recovery leaves the crashing function" " recovered=1 " 15

touch "$work/build/restart"
expect "hot-restart starts the program again" "^start ok=1 compute=3 other=7"
expect "hot-restart keeps every patch" "tick compute=3 table=11 header=2 other=7 helper=5 method=10 "
expect "hot-restart keeps the patches of the shared library" " shlib=23 uses=223$"
never "no variable lost its value" " back=[1-9]"
never "no thread saw a wrong result" " thread_errors=[1-9]"
stop

echo "== A normal start after a rebuild ignores old patches"
edit logic.cpp "return 3;" "return 4;"
cmake --build "$work/build" > "$work/build.txt" 2>&1
start
expect "the rebuilt program runs its own code" "^start ok=1 compute=4 " 30 0
stop

echo "== Automatic mode"
start TEST_AUTOMATIC=1
expect "the program starts" "tick compute=4 "
edit logic.cpp "return 4;" "return 5;"
expect "a change takes effect without hotsplice_poll()" "tick compute=5 "
never "no variable lost its value" " back=[1-9]"
never "no thread saw a wrong result" " thread_errors=[1-9]"
stop

echo "== Reloading only on request"
start TEST_MANUAL=1
expect "the program starts" "tick compute=5 "
edit logic.cpp "return 5;" "return 6;"
# A function the library did not have, which the program calls from the same reload.
edit shlib.h "SHLIB_API int shlib_inner_seen();" "SHLIB_API int shlib_inner_seen();
SHLIB_API int shlib_added();"
edit shlib.cpp "int shlib_calls() { return ++calls; }" "int shlib_calls() { return ++calls; }
int shlib_added() { return 3000; }"
edit uses.cpp "return 200 *" "return shlib_added() + 200 *"
sleep 2
never "nothing reloads until asked" "tick compute=6 "
mark=$(wc -l < "$log")
touch "$work/build/reload_now"
expect "hotsplice_reload_now() builds and applies before it returns" "^reload_now=1" 30 $mark
expect "the change is in place" "tick compute=6 " 30 $mark
expect "the program calls a function the same reload added to the library" " shlib=23 uses=3223$" 30 $mark
never "no variable lost its value" " back=[1-9]"
stop

if [ $failures -eq 0 ]; then echo "All checks passed"; else echo "$failures check(s) failed. Log: $log"; fi
exit $((failures > 0))
