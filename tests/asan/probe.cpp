// pyco-asan-probe - the address sanitizer's canary. Each run makes one fault on purpose, named by its
// argument, and tests/asan/check.cmake asks that each is reported by **its own kind** before any suite's silence is
// believed. Built only where the sanitizer is on: anywhere else it is a program with a fault in it.
//  - heap: a byte written past a heap block, through a pointer the compiler cannot follow, since UndefinedBehavior-
//    Sanitizer's object-size check answers a block it can see first: the address
//    sanitizer's heap-buffer-overflow, not object-size's line, is what this shape asks for.
//  - freed: a block read after its free.
//  - redzone: a byte written past an arena allocation, into the redzone the arena leaves poisoned after it - pyco
//    base's own arena, the shape a scratch list's overrun takes.
//  - rewound: an arena allocation read after its arena's rewind.
//  - unsigned: a count of zero less one, the `length - 1 - at` class: UndefinedBehaviorSanitizer's
//    unsigned integer overflow, which stops the gate's build. This file is not on
//    pyco_base/sanitizer/unsigned.ignore.in's paths.
//  - none: the control: it says "nothing reported" and exits 0. It mixes a value through hash_mix, whose multiplies wrap
//    by design - clean only because the ignore list names hash_mix, so the control also shows the list is read.

#include "pyco_base.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

using namespace pyco;

// The compiler cannot see what this returns: object-size has no block to measure, so the address sanitizer answers.
static __attribute__((noinline)) char *_opaque(char *pointer)
{
    __asm__ volatile("" : "+r"(pointer));
    return pointer;
}

// Nor this: no wrap is folded away at compile time, so each is a report at run time or none.
static __attribute__((noinline)) uint64_t _opaque_value(uint64_t value)
{
    __asm__ volatile("" : "+r"(value));
    return value;
}

int main(int argument_count, char **arguments)
{
    const char *shape = argument_count > 1 ? arguments[1] : "none";
    if (strcmp(shape, "heap") == 0)
    {
        char *block = _opaque((char *)malloc(16));
        block[16] = 1;
        ::free(block);
    }
    else if (strcmp(shape, "freed") == 0)
    {
        char *block = _opaque((char *)malloc(16));
        ::free(block);
        printf("%d\n", block[0]);
    }
    else if (strcmp(shape, "redzone") == 0 || strcmp(shape, "rewound") == 0)
    {
        arena_t arena = {};
        arena_init(&arena, nullptr, 4096);
        char *allocation = _opaque((char *)arena_allocate(&arena, 16, 8));
        if (strcmp(shape, "redzone") == 0)
        {
            allocation[16] = 1;
        }
        else
        {
            arena_reset(&arena);
            printf("%d\n", allocation[0]);
        }
        arena_free(&arena);
    }
    else if (strcmp(shape, "unsigned") == 0)
    {
        uint32_t length = (uint32_t)_opaque_value(0);
        uint32_t last = length - 1;
        printf("%u\n", last);
    }
    else if (strcmp(shape, "none") == 0)
    {
        printf("%llu\n", (unsigned long long)hash_mix(_opaque_value(UINT64_MAX))); // wraps by design, and listed
    }
    printf("pyco-asan-probe %s: nothing reported\n", shape);
    return 0;
}
