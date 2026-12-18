// pyco-tsan-probe - the thread sanitizer's canary. It races on purpose, in the two shapes the
// tsan gate exists for, and it is built only where the sanitizer is on: anywhere else it is a
// program with a race in it. tests/tsan/check.cmake runs it before anything else and believes the
// suite's silence only once both races have been reported - each shape seen, and the sanitizer's
// exit code. How many reports a shape yields is the sanitizer's own deduplication (`value` and
// `ready` share a shadow word, so this toolchain reports one), so the check asks only that each is
// seen.
//
// Both shapes are one handover: a value written by one thread and read by another behind a plain
// flag, with nothing between the two threads.
//  - **On the caller's stack, read by its name in the function that owns it** while a thread writes
//    it through a pointer. That is how a caller waits on its job's `user_data`, a wait group,
//    `parallel_for`'s context or a struct a worker fills, and it is what Apple clang's
//    ThreadSanitizer misses at -O0: 0 reports in 20 runs at -O0 and 20 in 20 at -O1.
//    It is the read **by name in the owner**
//    that goes unseen - a helper reaching the same struct through a pointer is reported at -O0 -
//    which is why this shape is written out in one function and not shared with the other.
//  - **On globals**, which the sanitizer reported at both levels - the control that says the probe
//    itself works when the first shape goes unreported.
//
// Plain threads, and no pyco base and no SDL: a thread started through SDL and a job run by the pool
// are ordered with whoever started them, by the start and by the queue's lock, which would hide the
// very race this exists to have seen.

#include <pthread.h>
#include <sched.h>
#include <stdio.h>

struct _handover_t
{
    int value;
    bool ready; // plain on purpose: nothing orders the writer's `value` before the reader's
};

static _handover_t _global_handover;

// One writer a shape, so a report names its shape by the function in its stack.
static void *_write_stack_handover(void *user_data)
{
    _handover_t *handover = (_handover_t *)user_data;
    handover->value = 42;
    handover->ready = true;
    return nullptr;
}

static void *_write_global_handover(void *user_data)
{
    _handover_t *handover = (_handover_t *)user_data;
    handover->value = 42;
    handover->ready = true;
    return nullptr;
}

// The stack shape: the handover is this function's own and is read by its name, never through a
// pointer - which is the access the sanitizer stops seeing at -O0.
static int _race_on_the_stack()
{
    _handover_t handover = {};
    pthread_t writer;
    if (pthread_create(&writer, nullptr, _write_stack_handover, &handover) != 0)
    {
        return -1;
    }
    while (!handover.ready)
    {
        sched_yield();
    }
    int value = handover.value;
    pthread_join(writer, nullptr);
    return value;
}

static int _race_on_globals()
{
    pthread_t writer;
    if (pthread_create(&writer, nullptr, _write_global_handover, &_global_handover) != 0)
    {
        return -1;
    }
    while (!_global_handover.ready)
    {
        sched_yield();
    }
    int value = _global_handover.value;
    pthread_join(writer, nullptr);
    return value;
}

// A program that races on purpose reports and goes on, so both shapes are reported and the exit
// code is the sanitizer's own - never an abort, which macOS shows as a crash dialog.
extern "C" const char *__tsan_default_options() { return "abort_on_error=0:halt_on_error=0:exitcode=66"; }

int main()
{
    int on_the_stack = _race_on_the_stack();
    int on_globals = _race_on_globals();
    printf("pyco-tsan-probe: the stack shape handed over %d and the global shape %d\n", on_the_stack, on_globals);
    return on_the_stack == 42 && on_globals == 42 ? 0 : 1;
}
