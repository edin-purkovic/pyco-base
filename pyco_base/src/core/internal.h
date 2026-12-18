#pragma once
// pyco_base/src/core/internal.h - what the files under pyco_base/src/core/ share: the C headers
// they all need and the platform guards around them. core is the one module with no context
// and no state of its own beyond a handful of file statics, each of which belongs to exactly
// one of these files - logging.cpp (levels, sinks, assert, error), memory.cpp (the default
// allocator, arenas, the per-thread temporary, the tracking allocator), threads.cpp (identity,
// creation, the sync primitives, the atomics and the clock), strings.cpp (locale-proof number
// text, color text, formatting), decimal.cpp (the powers of ten, the shortest decimal of a
// float and the float nearest a decimal), date_time.cpp (the civil calendar), hashing.cpp (xxHash, wyhash, CRC-32, SHA-256 and
// the streaming hasher), math.cpp, random.cpp and image.cpp.
//
// So there is deliberately no shared state declared here: what one file keeps, no other file
// reads. Anything two of them do need goes through the public API in pyco_base.h, through
// ../internal.h where another module needs it too, or - arithmetic that only core's own files
// call - through the functions declared at the end of this file.

#include "../internal.h"
#include <stdio.h>
#include <stdlib.h>
#include <math.h>  // fmodf, floorf: the HSV conversions
#include <float.h> // DBL_MIN, FLT_MIN: where the round-trip text's subnormals begin
#include <fenv.h>  // fegetround, fesetround: the number text reads to nearest whatever the thread's mode
#include <locale.h>
#if !defined(_WIN32)
#include <xlocale.h>
#endif
#if defined(_MSC_VER)
#include <intrin.h>
#else
#include <sched.h>
#endif

namespace pyco
{
    // 64 x 64 -> 128 from 32-bit halves, for a target with neither `__int128` nor `_umul128`; decimal.cpp.
    // No sum in it wraps, so it needs no list. Always compiled, though no build of ours takes it: a case compares it with
    // _multiply_128 in every build. Out of line, in the library's own source, so the sanitizers' unsigned check sees it -
    // inline, a case's call would compile it in tests/core/, which the list exempts by path.
    uint64_t _multiply_128_portable(uint64_t first, uint64_t second, uint64_t *high);

    // 64 x 64 -> 128: the low half returned, the high half into `high`. wyhash's mix and
    // decimal.cpp's products with the powers of ten.
    inline uint64_t _multiply_128(uint64_t first, uint64_t second, uint64_t *high)
    {
#if defined(__SIZEOF_INT128__)
        unsigned __int128 product = (unsigned __int128)first * second;
        *high = (uint64_t)(product >> 64);
        return (uint64_t)product;
#elif defined(_MSC_VER) && defined(_M_X64)
        return _umul128(first, second, high);
#else
        return _multiply_128_portable(first, second, high);
#endif
    }

    // The shortest decimal of a finite float's magnitude: `digits` x 10^`exponent`, `digits` with no
    // trailing zero, {0, 0} for a zero of either sign. Of the decimals with the fewest digits that
    // read back to the value, the nearest to it, a tie to the even one (Giulietti's Schubfach).
    // decimal.cpp.
    struct _shortest_t
    {
        uint64_t digits;
        int32_t exponent;
    };
    _shortest_t _shortest_float64(float64_t value);
    _shortest_t _shortest_float32(float32_t value);

    // The float nearest w x 10^q, a tie to the even one, for any 64-bit w and any q - zero below
    // the smallest subnormal's half, infinity past the largest: the bits of its magnitude
    // (Eisel-Lemire, decided without fallback). decimal.cpp.
    uint64_t _nearest_float64(uint64_t w, int64_t q);
    uint32_t _nearest_float32(uint64_t w, int64_t q);

    // The top 128 bits of 10^exponent, truncated: floor(10^exponent / 2^r) for the r that puts it
    // in [2^127, 2^128), `exponent` in [_POWER_OF_TEN_LOWEST, _POWER_OF_TEN_HIGHEST]. One exact
    // table; test_powers_of_ten recomputes every entry.
    constexpr int32_t _POWER_OF_TEN_LOWEST = -342;
    constexpr int32_t _POWER_OF_TEN_HIGHEST = 324;
    struct _power_of_ten_t
    {
        uint64_t high;
        uint64_t low;
    };
    _power_of_ten_t _power_of_ten(int32_t exponent);
} // namespace pyco
