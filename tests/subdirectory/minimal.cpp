// parent_minimal: a parent's program on pyco base alone (tests/subdirectory/CMakeLists.txt). It is built, never run:
// that it compiles under the parent's flags with no standard of the parent's own, and links with no language the
// parent did not enable, is the check.
#include "pyco_base.h"

#include <stdio.h>

int main()
{
    char spelling[32];
    pyco::float64_to_round_trip_string(spelling, sizeof(spelling), 0.1);
    printf("parent_minimal: %s\n", spelling);
    return 0;
}
