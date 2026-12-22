// The program the tests reload. It prints one line of values every tick and reacts to trigger files in its folder.
#include "shared.h"
#include "shlib.h"
#include "hotsplice.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <atomic>
#include <thread>

#ifdef _WIN32
#include <io.h>
#include <windows.h>
#define file_exists(path) (_access(path, 0) == 0)
#define sleep_ms(ms) Sleep(ms)
#else
#include <unistd.h>
#define file_exists(path) (access(path, F_OK) == 0)
#define sleep_ms(ms) usleep((ms) * 1000)
#endif

static const char *const event_names[] = {"LOG",        "RELOAD_BEGIN", "COMPILE_BEGIN", "COMPILE_END", "LINK_BEGIN",
                                          "LINK_END",   "PATCH_BEGIN",  "PATCH_END",     "RELOAD_END",  "RESTART"};

static void on_event(void *, const Hotsplice_Event *event)
{
    if (event->kind == HOTSPLICE_EVENT_LOG)
        printf("log %s\n", event->message);
    else
        printf("event %s ok=%d files=%u %s\n", event_names[event->kind], event->ok, event->file_count, event->output);
    fflush(stdout);
}

static std::atomic<long> spins;
static std::atomic<int> thread_errors;
static std::atomic<bool> threads_stop;

// Runs reloadable code without a pause between calls. A wrong result or a thread-local that jumps counts as an
// error; a bad jump would crash the program.
static void spin_thread()
{
    int last = 0;
    while (!threads_stop)
    {
        for (int i = 0; i < 2000; i++)
        {
            int value = logic_spin(i);
            int mine = logic_thread_local();
            if (value != i + 1 && value != i + 2)
                thread_errors++;
            if (last && mine != last + 1)
                thread_errors++;
            last = mine;
        }
        spins += 2000;
        sleep_ms(1);
    }
}

// True once, the first time the trigger file is seen.
static bool triggered(const char *name)
{
    if (!file_exists(name))
        return false;
    remove(name);
    return true;
}

int main()
{
    Hotsplice_Config config = {};
    config.on_event = on_event;
    bool automatic = getenv("TEST_AUTOMATIC") != nullptr;
    config.mode = automatic ? HOTSPLICE_MODE_AUTOMATIC : HOTSPLICE_MODE_SYNCHRONIZED;
    config.no_file_watching = getenv("TEST_MANUAL") != nullptr;
    bool ok = hotsplice_init(&config);
    hotsplice_install_crash_handler(nullptr, nullptr);
    printf("start ok=%d compute=%d other=%d\n", ok, logic_compute(), other_value());
    fflush(stdout);

    std::thread threads[3];
    for (std::thread &thread : threads)
        thread = std::thread(spin_thread);

    Thing thing = {1};
    int last_calls = 0, last_local = 0, last_total = 0, last_thread = 0, last_helper = 0, last_rich = 0, went_back = 0, recovered = 0;
    int last_shlib_calls = 0, last_state = 0, last_inner = 0, last_shlib_thread = 0;
    for (int tick = 0; tick < 3000 && !triggered("stop"); tick++)
    {
        if (!automatic)
            hotsplice_poll();
        if (hotsplice_wants_restart())
            hotsplice_restart(nullptr);
        if (triggered("restart"))
            hotsplice_request_restart();
        if (triggered("deoptimize"))
            printf("deoptimize found=%d\n", hotsplice_set_optimized(TEST_SOURCE_DIR "/logic.cpp", false));
        if (triggered("reoptimize"))
            hotsplice_reoptimize_all();
        if (triggered("debugger"))
            hotsplice_debugger_reload();
        if (triggered("reload_now"))
            printf("reload_now=%d\n", hotsplice_reload_now(30000));
        if (triggered("crash"))
        {
            logic_crash(nullptr);
            recovered++;
        }

        int compute = logic_compute(), calls = logic_calls(), local = logic_local(), per_thread = logic_thread_local();
        // Each kind of variable counts in its own decimal digit of "back", so a failure says which kind it was.
        went_back += calls < last_calls || local < last_local || shared_total < last_total || per_thread < last_thread;
        last_calls = calls;
        last_local = local;
        last_total = shared_total;
        last_thread = per_thread;
        int helper = helper_calls();
        went_back += 10 * ((last_helper && helper != last_helper + 1) || helper < 500 || logic_constructed() != 142);
        last_helper = helper;
        int rich = rich_value(), rich_count = rich_calls();
        went_back += 100 * (last_rich && rich_count != last_rich + 1);
        last_rich = rich_count;
        // The shared library's variables: one static, one the program reads directly, one only the library can name.
        int shlib = shlib_value(), shlib_count = shlib_calls(), inner = shlib_inner_seen();
        went_back += 1000 * ((last_shlib_calls && shlib_count != last_shlib_calls + 1) || shlib_count < 900);
        went_back += 10000 * (shlib_state <= last_state) + 100000 * (inner <= last_inner);
        int shlib_thread = shlib_thread_local();
        went_back += 1000000 * (shlib_thread <= last_shlib_thread || shlib_thread < 70);
        last_shlib_thread = shlib_thread;
        last_shlib_calls = shlib_count;
        last_state = shlib_state;
        last_inner = inner;
        printf("tick compute=%d table=%d header=%d other=%d helper=%d method=%d extra=%d back=%d recovered=%d generation=%u spin=%d spins=%ld "
               "thread_errors=%d rich=%d shlib=%d uses=%d\n",
               compute, logic_table(), logic_header(), other_value(), helper_value(), thing.method(), logic_extra(), went_back, recovered,
               hotsplice_status().generation, logic_spin(0), spins.load(), thread_errors.load(), rich, shlib, uses_shlib());
        fflush(stdout);
        sleep_ms(50);
    }
    threads_stop = true;
    for (std::thread &thread : threads)
        thread.join();
    hotsplice_shutdown();
    printf("end\n");
    return 0;
}
