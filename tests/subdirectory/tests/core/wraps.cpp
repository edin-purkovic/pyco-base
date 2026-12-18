// tests/core/wraps.cpp, the parent's own - two unsigned wraps of the parent's, in a file whose path ends
// in tests/core/ as pyco base's own tests do. pyco base's list names its own tests/core/ by the whole path, so this
// one stays checked; a glob of `*/tests/core/*`, as the list once had, ignored it. The same wrap twice: the parent's
// own list (parent_unsigned.ignore) names the second, and nothing names the first.

#include <stdint.h>

uint32_t parent_wrap_unlisted(uint32_t value);
uint32_t parent_wrap_listed(uint32_t value);

uint32_t parent_wrap_unlisted(uint32_t value) { return value - 1u; }

uint32_t parent_wrap_listed(uint32_t value) { return value - 1u; }
