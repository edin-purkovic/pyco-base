#pragma once
// tests/peak_memory.h - a test binary's peak memory, said in one line as it exits, so a run's log and a long
// fuzz's summary carry what the machine gave it - read beside the swap, when a run at the same time as others is
// asked what it took:
//
//   <binary>: peak memory: resident <bytes> bytes (<MiB> MiB), footprint <bytes> bytes (<MiB> MiB)
//
// - **resident** is the most of the process's pages that were in memory at once (`getrusage`'s `ru_maxrss`). It counts
//   shared and file-backed pages - the libraries' code - and leaves out what the system compressed or swapped out, so
//   under memory pressure it reads low.
// - **footprint** is the most memory charged to the process at once (`TASK_VM_INFO`'s `ledger_phys_footprint_peak`):
//   its own dirty memory, compressed and swapped pages counted and the libraries' clean pages not, as Activity
//   Monitor's Memory column counts it - the figure to read beside the swap. Either can be the larger: a small run's
//   resident is mostly the libraries' code.
//
// macOS has both. Elsewhere (written, never compiled on this machine): on Linux `ru_maxrss` (kibibytes there) and no
// footprint; on Windows the peak working set as resident and the peak commit as footprint. A figure the platform has
// not is said as "not known here", never a 0.
//
// Shared by every test runner of pyco base that has a main: one function, not a copy each, and never the library's.
// Defined in tests/peak_memory.cpp, a file of its own as core/coretext_reference.cpp is: <mach/mach.h> brings mach's
// global `thread_t` and `semaphore_t` in beside pyco base's, so no runner includes it.

#include <stdint.h>

// Called once, after the binary's tally: the line above, on stdout, flushed.
void test_peak_memory_print(const char *binary);

// **The case that raised the mark** (pyco-base-case, which runs its cases by name): called after each case, it says
// nothing unless the footprint's high-water mark - monotonic since the process began - rose during it, and then
//
//   <binary>: peak memory raised by <case>: footprint <bytes> bytes (<MiB> MiB), up <bytes> bytes (<MiB> MiB)
//
// so the cases behind a run's peak are named in one run. The first case's rise holds the process's own start. A name
// given as a call's text (`test_dock(&allocator)`) is said up to its parenthesis. Where the platform has no footprint,
// nothing is said. pyco-base-tests calls its cases one line each, with no list to name them by, so it says
// its exit's line alone.
void test_peak_memory_case(const char *binary, const char *case_name);

// **The footprint now**, the same reading's: what is charged to the process at this moment, for a case that
// bounds what one of its legs takes. False where the platform has no footprint, `bytes` untouched: such a case says
// the bound is not asked there, and never reads as if it held.
bool test_footprint(uint64_t *bytes);
