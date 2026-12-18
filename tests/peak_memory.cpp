// tests/peak_memory.cpp - test_peak_memory_print, test_peak_memory_case and test_footprint (tests/peak_memory.h):
// a test binary's peak memory, said in one line as it exits, by the case that raised it, and asked now.
// A file of its own because <mach/mach.h> brings mach's global `thread_t` and `semaphore_t` in beside pyco base's;
// built with every test runner of pyco base that has a main.

#include "peak_memory.h"
#include <stdio.h>
#include <stdint.h>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <psapi.h>
#else
#include <sys/resource.h>
#if defined(__APPLE__)
#include <mach/mach.h>
#endif
#endif

struct _test_peak_t
{
    bool resident_known;
    uint64_t resident;
    bool footprint_known;
    uint64_t footprint;
    uint64_t footprint_now; // ... and what is charged at this moment, where the footprint is known
};

// The one reading, of both figures, which the exit's line and a case's say.
static _test_peak_t _test_peak_read()
{
    _test_peak_t peak = {};
#if defined(_WIN32)
    PROCESS_MEMORY_COUNTERS counters = {};
    counters.cb = sizeof(counters);
    if (K32GetProcessMemoryInfo(GetCurrentProcess(), &counters, sizeof(counters)))
    {
        peak.resident_known = true;
        peak.resident = (uint64_t)counters.PeakWorkingSetSize;
        peak.footprint_known = true;
        peak.footprint = (uint64_t)counters.PeakPagefileUsage;
        peak.footprint_now = (uint64_t)counters.PagefileUsage;
    }
#else
    struct rusage usage = {};
    if (getrusage(RUSAGE_SELF, &usage) == 0)
    {
        peak.resident_known = true;
#if defined(__APPLE__)
        peak.resident = (uint64_t)usage.ru_maxrss; // bytes on macOS
#else
        peak.resident = (uint64_t)usage.ru_maxrss * 1024u; // kibibytes on Linux
#endif
    }
#if defined(__APPLE__)
    task_vm_info_data_t information = {};
    mach_msg_type_number_t count = TASK_VM_INFO_COUNT;
    if (task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&information, &count) == KERN_SUCCESS && count >= TASK_VM_INFO_REV3_COUNT)
    {
        peak.footprint_known = true;
        peak.footprint = (uint64_t)information.ledger_phys_footprint_peak;
        peak.footprint_now = (uint64_t)information.phys_footprint;
    }
#endif
#endif
    return peak;
}

static double _test_mebibytes(uint64_t bytes)
{
    return (double)bytes / (1024.0 * 1024.0);
}

static void _test_peak_memory_part(const char *name, bool known, uint64_t bytes, const char *separator)
{
    if (known)
    {
        printf("%s %llu bytes (%.1f MiB)%s", name, (unsigned long long)bytes, _test_mebibytes(bytes), separator);
    }
    else
    {
        printf("%s not known here%s", name, separator);
    }
}

void test_peak_memory_print(const char *binary)
{
    _test_peak_t peak = _test_peak_read();
    printf("%s: peak memory: ", binary);
    _test_peak_memory_part("resident", peak.resident_known, peak.resident, ", ");
    _test_peak_memory_part("footprint", peak.footprint_known, peak.footprint, "\n");
    fflush(stdout);
}

// The footprint's high-water mark when the last case ended; 0 before the first, whose rise so holds the process's
// own start. Main-thread only, as the runners run their cases.
static uint64_t g_test_case_mark = 0;

void test_peak_memory_case(const char *binary, const char *case_name)
{
    _test_peak_t peak = _test_peak_read();
    if (!peak.footprint_known || peak.footprint <= g_test_case_mark)
    {
        return;
    }
    uint64_t rise = peak.footprint - g_test_case_mark;
    g_test_case_mark = peak.footprint;
    int name_length = 0; // a call's text, `test_dock(&allocator)`, is named by its function
    while (case_name[name_length] && case_name[name_length] != '(')
    {
        name_length++;
    }
    printf("%s: peak memory raised by %.*s: footprint %llu bytes (%.1f MiB), up %llu bytes (%.1f MiB)\n", binary, name_length, case_name, (unsigned long long)peak.footprint, _test_mebibytes(peak.footprint),
           (unsigned long long)rise, _test_mebibytes(rise));
    fflush(stdout);
}

bool test_footprint(uint64_t *bytes)
{
    _test_peak_t peak = _test_peak_read();
    if (!peak.footprint_known)
    {
        return false;
    }
    *bytes = peak.footprint_now;
    return true;
}
