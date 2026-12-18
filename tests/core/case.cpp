// tests/core/case.cpp - pyco-base-case: cases of the core suite one at a time, for a run that
// asks one thing - a feature's cases while they are written, a mutation's check - rather than all of
// pyco-base-tests, which takes minutes and the machine's one clipboard. It is the suite's own
// file with its `main` renamed, so a case run here is the case the suite runs, byte for byte; and
// it owes what the suite's `main` owes: a tracking allocator, its leak check, and the suite's test
// directory taken away. Built only when asked for (EXCLUDE_FROM_ALL):
//   cmake --build --preset debug --target pyco-base-case
//   build/debug/bin/pyco-base-case ui_placed [ui_tree_threads ...]   exit 0 on pass
// Flags go before the cases they size: --seed N, --fuzz-frames N, --watch-rounds N, and --time-limit S - past S seconds a watchdog
// of the runner's own traps, which is for a run under the debugger alone (tests/core/long_fuzz.cmake's).

int _core_suite_main(int argument_count, char **arguments); // the suite's main, renamed: not called here
#define main _core_suite_main
#include "run_tests.cpp"
#undef main

// --time-limit S: tests/watchdog.h, the limit both pyco-base-case and pyco-json-tests keep.
#include "../watchdog.h"

// The cases this runner can be asked for are the suite's own list, CORE_CASES, in the suite's file.

int main(int argument_count, char **arguments)
{
#if !defined(_WIN32)
    if (argument_count > 2 && strcmp(arguments[1], "--save-crash-child") == 0)
    {
        return _save_crash_child_main(arguments[2]); // filesystem_save_crash's child, as the suite starts it: before anything else
    }
    if (argument_count > 2 && strcmp(arguments[1], "--list-stop-child") == 0)
    {
        return _list_stop_child_main(arguments[2]); // lists_stop_past_the_length's child, as the suite starts it
    }
    if (argument_count > 1 && strncmp(arguments[1], "--signal-child", 14) == 0)
    {
        return _signal_child_main(strcmp(arguments[1], "--signal-child-again") == 0); // application_wait's child, as the suite starts it
    }
#endif
#if defined(__APPLE__)
    _suite_hold_activity(); // a case run here measures as it does in the suite
#endif
#if !defined(_WIN32)
    if (!realpath(arguments[0], g_executable))
    {
        g_executable[0] = 0;
    }
#endif
    if (argument_count < 2)
    {
        printf("pyco-base-case: name one or more cases, each flag before the cases it sizes - --seed N, --fuzz-frames N, --watch-rounds N, --counts, and "
               "--time-limit S, past which a watchdog traps (for a run under the debugger alone: the debugger shows every "
               "thread's backtrace and ends the run, where without one a trap is a crash dialog):");
        for (uint32_t case_index = 0; case_index < PYCO_COUNT_OF(CORE_CASES); case_index++)
        {
            printf(" %s", CORE_CASES[case_index].name);
        }
        printf("\n");
        return 2;
    }
    test_watchdog_t watchdog = {};
    tracking_allocator_t tracking = {};
    tracking_init(&tracking, {});
    allocator_t allocator = tracking_allocator(&tracking);
    tracking_set_scope(&tracking, "core-case");
    CHECK(arena_fill_released());   // a use of an arena after its rewind or its trim reads 0xDD and fails, not what was there
    ui::_fix_wall_clock(true, 1.0); // as the suite does: no case reads the wall clock, and each is asked so
    for (int32_t argument_index = 1; argument_index < argument_count; argument_index++)
    {
        if ((strcmp(arguments[argument_index], "--seed") == 0 || strcmp(arguments[argument_index], "--fuzz-frames") == 0 || strcmp(arguments[argument_index], "--watch-rounds") == 0) && argument_index + 1 < argument_count)
        {
            uint64_t value = (uint64_t)strtoull(arguments[argument_index + 1], nullptr, 10);
            if (arguments[argument_index][2] == 's')
            {
                g_fuzz_seed = value;
            }
            else if (arguments[argument_index][2] == 'w')
            {
                g_watch_rounds = value;
            }
            else
            {
                g_drag_fuzz_frames = value;
            }
            argument_index++;
            continue;
        }
        if (strcmp(arguments[argument_index], "--counts") == 0)
        {
            g_counts = true; // each case's checks on a line of its own, for the cases after it
            continue;
        }
        if (strcmp(arguments[argument_index], "--time-limit") == 0 && argument_index + 1 < argument_count)
        {
            if (!test_watchdog_start(&watchdog, "pyco-base-case", arguments[argument_index + 1]))
            {
                tracking_free(&tracking);
                return 2;
            }
            argument_index++;
            continue;
        }
        const _core_case_t *found = nullptr;
        for (uint32_t case_index = 0; case_index < PYCO_COUNT_OF(CORE_CASES); case_index++)
        {
            if (strcmp(CORE_CASES[case_index].name, arguments[argument_index]) == 0)
            {
                found = &CORE_CASES[case_index];
            }
        }
        if (!found)
        {
            printf("pyco-base-case: no case \"%s\"\n", arguments[argument_index]);
            tracking_free(&tracking);
            return 2;
        }
        _run_core_case(*found, &allocator, &tracking, "pyco-base-case");
    }
    test_watchdog_stop(&watchdog);

    _remove_test_directory(&allocator); // before the leak check: it allocates the path

    CHECK(tracking_check(&tracking));
    tracking_stats_t stats = tracking_stats(&tracking);
    CHECK(stats.live_count == 0);
    CHECK(stats.canary_failures == 0 && stats.unknown_frees == 0); // every case's and the run's own, the live blocks' too
    if (stats.live_count)
    {
        tracking_report(&tracking, log_level_t::error);
    }
    tracking_free(&tracking);
    _sdl_assertions_end("pyco-base-case");

    printf("pyco-base-case: %lld check(s), %lld failure(s)\n", (long long)atomic_load(&g_checks), (long long)atomic_load(&g_failures));
    test_peak_memory_print("pyco-base-case"); // tests/peak_memory.h, through the suite's file
    return atomic_load(&g_failures) ? 1 : 0;
}
