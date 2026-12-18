// asan_probe.cpp - the parent's own code under pyco base's address sanitizer: one fault a run, by its
// argument, written in the parent's sources and not pyco base's, so a report shows the flags reached an app's code.
// check.cmake's step 4 runs each shape and requires each reported by its own kind:
//   heap      a read one past a block the parent allocated: AddressSanitizer's heap-buffer-overflow, exit 1
//   unsigned  a wrap in the parent's own function (tests/core/wraps.cpp), which no list names: an unsigned integer
//             overflow - though the file sits under a tests/core/ of its own, which pyco base's list once matched
//   listed    the same wrap in a function the parent's own list names (parent_unsigned.ignore): clean
//   none      clean
// Every shape first says what the parent's code was told: PYCO_ADDRESS_SANITIZED (pyco_base.h), and the options the
// runtime reads (pyco-sanitizer-options, linked into this program, which is linked with -dead_strip as an app's may
// be). **Asked by dlsym, as the runtime finds them**: at load time, among the program's exports, where the runtime's
// own empty defaults answer when no options object was linked in, or it was stripped or hidden. Never by a reference in
// this file: ld64 loads an archive member to satisfy any undefined symbol, a weak one too, so a reference would link
// the options in itself and read options the runtime never would.

#include "pyco_base.h"
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

uint32_t parent_wrap_unlisted(uint32_t value); // tests/core/wraps.cpp
uint32_t parent_wrap_listed(uint32_t value);

typedef const char *(*options_function_t)();

int main(int argument_count, char **arguments)
{
#if !defined(PYCO_ADDRESS_SANITIZED)
    PYCO_UNUSED(argument_count); // asked only under the sanitizer, which this build does not have
    PYCO_UNUSED(arguments);
    printf("parent_asan_probe: PYCO_ADDRESS_SANITIZED is not defined in the parent's code\n");
    return 3;
#else
    const char *shape = argument_count > 1 ? arguments[1] : "none";
    options_function_t options_function = (options_function_t)dlsym(RTLD_DEFAULT, "__asan_default_options");
    const char *options = options_function != nullptr ? options_function() : "(no function)";
    printf("parent_asan_probe: sanitized; options \"%s\"; shape %s\n", options, shape);
    fflush(stdout);
    if (strcmp(shape, "heap") == 0)
    {
        char *block = (char *)malloc(16);
        volatile char *through = block; // the undefined-behaviour sanitizer's object-size check cannot follow it
        char past = through[16];
        printf("parent_asan_probe: read %d past the block, unreported\n", past);
        free(block);
        return 0;
    }
    if (strcmp(shape, "unsigned") == 0)
    {
        printf("parent_asan_probe: %u, unreported\n", parent_wrap_unlisted(0));
        return 0;
    }
    if (strcmp(shape, "listed") == 0)
    {
        printf("parent_asan_probe: %u\n", parent_wrap_listed(0));
        return 0;
    }
    return 0;
#endif
}
