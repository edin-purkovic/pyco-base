#pragma once
// tests/watchdog.h - a test binary's limit of time, `--time-limit S`: past S seconds a thread of the
// binary's own traps, so a run under the debugger stops where it hangs, with every thread's backtrace
// in its log, and the debugger ends the process and reaps it. A limit kept from outside can only end
// the process tree, which throws away where it hung. Without a debugger the trap is the crash dialog
// a debugger keeps off the screen, so the flag is for runs under one - the long fuzzes'
// (tests/long_run.cmake), which judge a run by the words below.
//
// Shared by pyco-base-case and pyco-json-tests: one watchdog, not a copy each.

#include "pyco_base.h"
#include <stdio.h>
#include <stdlib.h>

struct test_watchdog_t
{
    pyco::semaphore_t done; // posted when the run is over
    uint32_t seconds;
    pyco::thread_t thread;
    const char *binary; // its name, in the words the runners look for
};

static int32_t _test_watchdog_run(void *user_data)
{
    test_watchdog_t *watchdog = (test_watchdog_t *)user_data;
    if (!pyco::wait(watchdog->done, watchdog->seconds * 1000u))
    {
        fprintf(stderr, "%s: WATCHDOG: past its time limit of %u s - trapping, so the debugger shows every thread\n", watchdog->binary, watchdog->seconds);
        fflush(stderr);
        PYCO_TRAP();
    }
    return 0;
}

// `seconds` from `--time-limit S`. False, and nothing started, when the number is no number of
// seconds above 0, when a watchdog runs already, or when its thread would not start - a run without
// the limit it was asked for is no run asked for.
static bool test_watchdog_start(test_watchdog_t *watchdog, const char *binary, const char *seconds_text)
{
    uint64_t seconds = (uint64_t)strtoull(seconds_text, nullptr, 10);
    if (pyco::is_valid(watchdog->thread) || seconds == 0 || seconds > UINT32_MAX / 1000u)
    {
        printf("%s: --time-limit takes a number of seconds above 0, once\n", binary);
        return false;
    }
    watchdog->binary = binary;
    watchdog->seconds = (uint32_t)seconds;
    watchdog->done = pyco::semaphore_create(0);
    watchdog->thread = pyco::thread_create(_test_watchdog_run, watchdog, "test watchdog");
    if (!pyco::is_valid(watchdog->thread))
    {
        printf("%s: --time-limit could not start its watchdog\n", binary);
        pyco::destroy(watchdog->done);
        *watchdog = {};
        return false;
    }
    return true;
}

static void test_watchdog_stop(test_watchdog_t *watchdog)
{
    if (pyco::is_valid(watchdog->thread))
    {
        pyco::post(watchdog->done);
        pyco::thread_join(watchdog->thread);
        pyco::destroy(watchdog->done);
    }
    *watchdog = {};
}
