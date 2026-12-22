# Builds a copy of tests/project, runs it, edits its sources while it runs and checks what it prints.
# The Windows counterpart of run.sh: the same checks, with Ninja and MSVC.
# Usage: python run_windows.py <hotsplice folder> <work folder>
import ctypes
import os
import re
import shutil
import subprocess
import sys
import tempfile
import time
from ctypes import wintypes

hotsplice_dir = os.path.abspath(sys.argv[1])
work = os.path.abspath(sys.argv[2])
log = os.path.join(work, "log.txt")
build = os.path.join(work, "build")
src = os.path.join(work, "project")
failures = 0
stops = 0
kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)
kernel32.CreateJobObjectW.restype = wintypes.HANDLE


# The compiler's environment. In a developer prompt it is already there; otherwise it comes from vcvarsall.bat.
# Only the build gets it. The program runs without, so the test also covers hotsplice finding it on its own.
def compiler_environment():
    if shutil.which("cl"):
        return dict(os.environ)
    installer = os.path.join(os.environ.get("ProgramFiles(x86)", ""), "Microsoft Visual Studio", "Installer", "vswhere.exe")
    found = subprocess.run([installer, "-latest", "-products", "*", "-property", "installationPath"], capture_output=True, text=True)
    script = os.path.join(found.stdout.strip(), "VC", "Auxiliary", "Build", "vcvarsall.bat")
    if not os.path.exists(script):
        sys.exit("FAIL: cl.exe is not on PATH and no Visual Studio was found")
    lines = subprocess.run('"%s" x64 >nul 2>&1 && set' % script, shell=True, capture_output=True, text=True).stdout.splitlines()
    return dict(line.split("=", 1) for line in lines if "=" in line and not line.startswith("="))


def run_build(arguments, output):
    with open(os.path.join(work, output), "w") as out:
        return subprocess.run(arguments, stdout=out, stderr=subprocess.STDOUT, env=build_environment).returncode == 0


def remove_folder(path):
    for _ in range(50):  # A program that has just ended can keep its files locked for a moment.
        shutil.rmtree(path, ignore_errors=True)
        if not os.path.exists(path):
            return
        time.sleep(0.1)
    sys.exit("FAIL: could not remove %s" % path)


# A hot-restart ends the process and starts another, so the test cannot follow one process id. A job holds the
# program and everything it starts.
def job_count(job):
    counts = (ctypes.c_ulonglong * 6)()  # JOBOBJECT_BASIC_ACCOUNTING_INFORMATION; ActiveProcesses is the 10th DWORD.
    kernel32.QueryInformationJobObject(wintypes.HANDLE(job), 1, counts, ctypes.sizeof(counts), None)
    return ctypes.cast(counts, ctypes.POINTER(ctypes.c_uint32))[10]


# Starts the program; extra arguments are environment settings.
def start(settings={}, program=None):
    global job, log_file
    environment = dict(os.environ, **settings)
    environment.setdefault("HOTSPLICE_CRASH_ACTION", "leave")
    log_file = open(log, "wb")
    program = program or os.path.join(build, "host.exe")
    # Started suspended (0x4), so it is in the job before it can start anything itself.
    process = subprocess.Popen([program], cwd=os.path.dirname(program), stdin=subprocess.DEVNULL, stdout=log_file,
                               stderr=subprocess.STDOUT, env=environment, creationflags=0x4)
    job = kernel32.CreateJobObjectW(None, None)
    kernel32.AssignProcessToJobObject(wintypes.HANDLE(job), wintypes.HANDLE(int(process._handle)))
    ctypes.WinDLL("ntdll").NtResumeProcess(wintypes.HANDLE(int(process._handle)))
    return os.path.dirname(program)


def stop(folder=None):
    global stops
    stops += 1
    trigger(folder or build, "stop")
    for _ in range(100):
        if job_count(job) == 0 or log_lines()[-1:] == ["end"]:
            break
        time.sleep(0.1)
    kernel32.TerminateJobObject(wintypes.HANDLE(job), 1)
    kernel32.CloseHandle(wintypes.HANDLE(job))
    log_file.close()
    time.sleep(0.2)
    shutil.copy(log, os.path.join(work, "log-%d.txt" % stops))  # The log is cleared at the next start.
    if os.path.exists(os.path.join(folder or build, "stop")):
        os.remove(os.path.join(folder or build, "stop"))


def trigger(folder, name):
    open(os.path.join(folder, name), "w").close()


def log_lines():
    with open(log, "rb") as file:
        return file.read().decode("utf-8", "replace").splitlines()


def fail(what):
    global failures
    failures += 1
    print("FAIL: " + what, flush=True)


# Waits until a new line of output matches the pattern. start_line gives the line count to look from, for two
# checks on one action where the second line could arrive before the first check returns.
def expect(what, pattern, seconds=30, start_line=None):
    if start_line is None:
        start_line = len(log_lines())
    for _ in range(seconds * 10):
        if any(re.search(pattern, line) for line in log_lines()[start_line:]):
            print("ok:   " + what, flush=True)
            return True
        time.sleep(0.1)
    fail("%s (no line matching: %s)" % (what, pattern))
    shutil.copy(log, os.path.join(work, "failure-%d.txt" % failures))  # The log is cleared at the next start.
    for line in log_lines()[-5:]:
        print("      " + line, flush=True)
    return False


# Checks that nothing printed so far matches the pattern.
def never(what, pattern):
    found = [line for line in log_lines() if re.search(pattern, line)]
    if found:
        fail(what)
        shutil.copy(log, os.path.join(work, "failure-%d.txt" % failures))
        for line in found[:3]:
            print("      " + line, flush=True)
    else:
        print("ok:   " + what, flush=True)


# Replaces text in a source file. Sleeps first so the change always gets a new timestamp.
def edit(file, old, new):
    time.sleep(0.3)
    path = os.path.join(src, file)
    with open(path, newline="") as source:
        text = source.read()
    if old not in text:
        sys.exit("edit: '%s' not found in %s" % (old, path))
    with open(path, "w", newline="") as source:
        source.write(text.replace(old, new))


remove_folder(work)
os.makedirs(work)
shutil.copytree(os.path.join(hotsplice_dir, "tests", "project"), src)
build_environment = compiler_environment()
# TEST_CMAKE_ARGS adds settings, for example to try other compiler or linker flags.
configure = ["cmake", "-S", src, "-B", build, "-G", "Ninja", "-DCMAKE_BUILD_TYPE=" + os.environ.get("TEST_BUILD_TYPE", "Debug"),
             "-DCMAKE_C_COMPILER=cl", "-DCMAKE_CXX_COMPILER=cl", "-DHOTSPLICE_DIR=" + hotsplice_dir.replace("\\", "/")]
configure += os.environ.get("TEST_CMAKE_ARGS", "").split()
if not run_build(configure, "configure.txt") or not run_build(["cmake", "--build", build], "build.txt"):
    print("FAIL: the test project did not build")
    for name in ("configure.txt", "build.txt"):
        with open(os.path.join(work, name)) as output:
            print("".join(output.readlines()[-20:]))
    sys.exit(1)

print("== Synchronized mode", flush=True)
start()
expect("the program starts with hotsplice on", r"^start ok=1 compute=1 other=5", 30, 0)
expect("values before any edit", r"tick compute=1 table=10 header=1 other=5 helper=3 method=8 extra=0 back=0")
expect("the shared library's values before any edit", r" shlib=11 uses=111$")

edit("logic.cpp", "return 1;", "return 2;")
expect("a changed function takes effect", r"tick compute=2 ")

edit("logic.cpp", "{10, 20, 30}", "{11, 20, 30}")
expect("a changed read-only table takes effect", r"tick compute=2 table=11 ")

edit("logic.cpp", "return base + 7;", "return base + 9;")
expect("a changed member function takes effect", r" method=10 ")

edit("logic.cpp", "return twice(0);", "return twice(21);")
expect("a call to a static function in the same file works", r" extra=42 ")

edit("other.c", "return 5 +", "return 6 +")
expect("a changed C file takes effect", r" other=6 ")

edit("rich.cpp", "return value * 2;", "return value * 3;")
expect("a lambda changes, in a file using containers and exceptions", r" rich=25 ")
edit("rich.cpp", "return side * side;", "return side * side + 1;")
expect("a virtual function changes for an object made by old code", r" rich=26 ")

edit("logic.cpp", "return value + 1;", "return value + 2;")
expect("a function changes while other threads are running it", r" spin=2 spins=[1-9]")

edit("helper.cpp", "return 3 +", "return 4 +")
expect("a changed file in a static library takes effect", r" helper=4 ")

edit("shlib.cpp", "return 1 +", "return 2 +")
expect("a changed function in a shared library takes effect", r" shlib=12 uses=112$")
edit("shlib_inner.cpp", "return step;", "return step + 10;")
expect("a changed function that the library does not export takes effect", r" shlib=22 uses=122$")
edit("uses.cpp", "return 100 *", "return 200 *")
expect("changed code in the program still reaches the library", r" shlib=22 uses=222$")

mark = len(log_lines())
edit("shared.h", "(void) { return 1; }", "(void) { return 2; }")
expect("a changed header rebuilds the files that include it", r" header=2 other=6 helper=5 ", 30, mark)
expect("one reload can change the program and a library together", r" shlib=23 uses=223$", 30, mark)

edit("logic.cpp", "int logic_extra() { return twice(21); }",
     "static int added = 5;\nstatic int grow() { return added++; }\nint logic_extra() { return grow(); }")
expect("a new variable and a new function work", r" extra=[0-9]+ ")
edit("logic.cpp", "return added++;", "return 1000 + added++;")
expect("a variable added by a patch keeps its value in the next patch", r" extra=10[1-9][0-9] ")

edit("logic.cpp", "return 2;", "return 2 +;")
# The compiler's message can start on a later line of the event's output than the event's own line.
expect("a compile error is reported with the compiler's message", r"error C[0-9]+")
if any(line.startswith("event COMPILE_END ok=0 ") for line in log_lines()):
    print("ok:   the failed compile is reported as failed")
else:
    fail("the failed compile is reported as failed")
expect("the old code keeps running after a compile error", r"tick compute=2 ")
edit("logic.cpp", "return 2 +;", "return 3;")
expect("fixing the error reloads", r"tick compute=3 ")

order = " ".join([line.split()[1] for line in log_lines() if line.startswith("event ")][:8])
if order == "RELOAD_BEGIN COMPILE_BEGIN COMPILE_END LINK_BEGIN LINK_END PATCH_BEGIN PATCH_END RELOAD_END":
    print("ok:   events arrive in order")
else:
    fail("events arrive in order (got: %s)" % order)

mark = len(log_lines())
trigger(build, "deoptimize")
expect("hot-deoptimize rebuilds the file", r"deoptimize found=1", 30, mark)
expect("hot-deoptimize patches the file in", r"event PATCH_END ok=1", 30, mark)
trigger(build, "reoptimize")
expect("re-optimizing patches the file in", r"event PATCH_END ok=1")

edit("other.c", "return 6 +", "return 7 +")
time.sleep(0.5)
trigger(build, "debugger")
expect("a reload from the debugger call works", r" other=7 ")

trigger(build, "crash")
expect("crash recovery leaves the crashing function", r" recovered=1 ", 15)

trigger(build, "restart")
expect("hot-restart starts the program again", r"^start ok=1 compute=3 other=7")
expect("hot-restart keeps every patch", r"tick compute=3 table=11 header=2 other=7 helper=5 method=10 ")
expect("hot-restart keeps the patches of the shared library", r" shlib=23 uses=223$")
never("no variable lost its value", r" back=[1-9]")
never("no thread saw a wrong result", r" thread_errors=[1-9]")
stop()

print("== A normal start after a rebuild ignores old patches", flush=True)
edit("logic.cpp", "return 3;", "return 4;")
run_build(["cmake", "--build", build], "build.txt")
start()
expect("the rebuilt program runs its own code", r"^start ok=1 compute=4 ", 30, 0)
# Windows only: a linker that updates the PDB of the last link keeps the PDB's identifier, so this build must be
# told apart from the last one in another way.
never("no patch of the old program was applied", r"Applied the previous run's changes")
stop()

print("== Automatic mode", flush=True)
start({"TEST_AUTOMATIC": "1"})
expect("the program starts", r"tick compute=4 ")
edit("logic.cpp", "return 4;", "return 5;")
expect("a change takes effect without hotsplice_poll()", r"tick compute=5 ")
never("no variable lost its value", r" back=[1-9]")
never("no thread saw a wrong result", r" thread_errors=[1-9]")
stop()

print("== Reloading only on request", flush=True)
start({"TEST_MANUAL": "1"})
expect("the program starts", r"tick compute=5 ")
edit("logic.cpp", "return 5;", "return 6;")
# A function the library did not have, which the program calls from the same reload.
edit("shlib.h", "SHLIB_API int shlib_inner_seen();", "SHLIB_API int shlib_inner_seen();\nSHLIB_API int shlib_added();")
edit("shlib.cpp", "int shlib_calls() { return ++calls; }", "int shlib_calls() { return ++calls; }\nint shlib_added() { return 3000; }")
edit("uses.cpp", "return 200 *", "return shlib_added() + 200 *")
time.sleep(2)
never("nothing reloads until asked", r"tick compute=6 ")
mark = len(log_lines())
trigger(build, "reload_now")
expect("hotsplice_reload_now() builds and applies before it returns", r"^reload_now=1", 30, mark)
expect("the change is in place", r"tick compute=6 ", 30, mark)
expect("the program calls a function the same reload added to the library", r" shlib=23 uses=3223$", 30, mark)
never("no variable lost its value", r" back=[1-9]")
stop()

# Windows only: with no compile_commands.json in reach, the compile commands come from the program's PDB.
# The program and its DLL are copied out of the build tree for this; each still finds its PDB by the path recorded
# in it.
print("== Compile commands from the PDB", flush=True)
run_build(["cmake", "--build", build], "build.txt")
away = tempfile.mkdtemp(prefix="hotsplice-test-")
shutil.copy(os.path.join(build, "host.exe"), away)
shutil.copy(os.path.join(build, "shlib.dll"), away)
folder = start(program=os.path.join(away, "host.exe"))
expect("the commands come from the PDB", r"^log No compile_commands.json found. Using the compile commands recorded in ", 30, 0)
expect("the program starts with hotsplice on", r"^start ok=1 compute=6 ", 30, 0)
edit("logic.cpp", "return 6;", "return 7;")
expect("a changed function takes effect", r"tick compute=7 ")
mark = len(log_lines())
edit("shared.h", "(void) { return 2; }", "(void) { return 3; }")
expect("a changed header rebuilds the files that include it", r" header=3 other=7 helper=6 ", 30, mark)
expect("the shared library is reloaded too", r" shlib=24 uses=3224$", 30, mark)
never("no variable lost its value", r" back=[1-9]")
never("no thread saw a wrong result", r" thread_errors=[1-9]")
stop(folder)
remove_folder(away)

if failures == 0:
    print("All checks passed")
else:
    print("%d check(s) failed. Log: %s" % (failures, log))
sys.exit(failures > 0)
