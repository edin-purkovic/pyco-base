// pyco_base/sanitizer/options.cpp - the sanitizers' default options, compiled into a program that links the
// `pyco-sanitizer-options` target: every test program of pyco base's sanitizer builds, and an app's own programs.
// **What holds them in a program: one object, each function `used` and of default visibility.**
// The runtime is a library of its own and finds these at load time, among the program's exports; nothing asks for them
// at link time and nothing in the program calls them. So a member of libpyco-base.a would never be pulled out of the
// archive, -dead_strip would remove them, and an app's -fvisibility=hidden would keep them out of the exports - and the
// runtime would read its own empty defaults and abort on a report. None of the three loses them now.
// tests/subdirectory/check.cmake's step 4 links the parent's probe with -dead_strip and asks for them by dlsym, as the
// runtime finds them; a reference of the probe's own would link them in itself (ld64 loads an archive member for any
// undefined symbol, a weak one too).
//
// Compiled in and not read from the environment first, so a run's verdict is the build's: a child a case starts with an
// environment of its own, or a shell's stale ASAN_OPTIONS, cannot change it - the environment, when it says something,
// is read after these. **abort_on_error=0** in each: on macOS a report aborts by default, and an abort outside the
// debugger shows the person a crash dialog and leaves a report in their Library. A report exits instead (the address
// sanitizer, at its first), or is said and the program goes on to exit with the sanitizer's code (the thread
// sanitizer's 66), with the report on stderr; under lldb the debugger stops at the report itself, whatever these
// say. A program with options of its own does not link this target: the two would define one symbol twice.

#include "pyco_base.h"

#if defined(PYCO_ADDRESS_SANITIZED)

extern "C" const char *__asan_default_options();
extern "C" const char *__ubsan_default_options();

// **detect_leaks=0**: LeakSanitizer is not supported on macOS, and the suites' own tracker is the leak check.
extern "C" __attribute__((used, visibility("default"))) const char *__asan_default_options()
{
    return "abort_on_error=0:detect_leaks=0:halt_on_error=1:print_summary=1";
}

// **print_stacktrace=0**: a stack is symbolized by `atos`, a child the runtime starts and keeps. In the listing build
// every report goes on - so from the first report every later process case's "no child left, no descriptor more"
// would fail on the sanitizer's own child. Each report still names its file, line and column, the list's key; a stack
// is had under lldb, which stops at the report. The address sanitizer's reports keep their symbolized stacks: they come
// with a real fault.
extern "C" __attribute__((used, visibility("default"))) const char *__ubsan_default_options()
{
    return "abort_on_error=0:print_stacktrace=0:print_summary=1";
}

#endif

#if defined(PYCO_THREAD_SANITIZED)

extern "C" const char *__tsan_default_options();

// A report is said and the run goes on, every race in one run, as tests/tsan/check.cmake asks of its suites in its own
// environment as well; the exit is then the sanitizer's 66. tests/tsan/probe.cpp keeps its own, and links no target of
// this file's.
extern "C" __attribute__((used, visibility("default"))) const char *__tsan_default_options()
{
    return "abort_on_error=0";
}

#endif
