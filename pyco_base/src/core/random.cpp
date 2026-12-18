// random.cpp - the PCG stream, the ranges and shapes drawn from it, and the hashed variants.
//
// The generator - _random_next and random_seed - is PCG32, XSH RR 64/32: pcg-c's
// pcg_setseq_64_xsh_rr_32_random_r and pcg_setseq_64_srandom_r (pcg32_random_r and pcg32_srandom_r,
// https://github.com/imneme/pcg-c). pcg-c is offered under the Apache License 2.0 or the MIT license,
// at the user's option; it is taken here under the MIT license. Changed here: the names, the
// rotation's mask written (32 - rotation) & 31, the seeding's steps taken by the draw, and a stream
// never seeded is seeded at its first draw. THIRD-PARTY-NOTICES.txt carries the notice for a binary.
// Its notice:
//
//   Copyright (c) 2014-2017 Melissa O'Neill and PCG Project contributors
//
//   Permission is hereby granted, free of charge, to any person obtaining a copy
//   of this software and associated documentation files (the "Software"), to deal
//   in the Software without restriction, including without limitation the rights
//   to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
//   copies of the Software, and to permit persons to whom the Software is
//   furnished to do so, subject to the following conditions:
//
//   The above copyright notice and this permission notice shall be included in all
//   copies or substantial portions of the Software.
//
//   THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
//   IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
//   FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
//   AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
//   LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
//   OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
//   SOFTWARE.
//
// The rest of this file is pyco base's, under its MIT licence.

#include "internal.h"

namespace pyco
{
    static uint32_t _random_next(random_t *random)
    {
        if (random->increment == 0)
        {
            random_seed(random, 0, 0);
        }
        uint64_t old_state = random->state;
        random->state = old_state * 6364136223846793005ull + random->increment;
        uint32_t xor_shifted = (uint32_t)(((old_state >> 18u) ^ old_state) >> 27u);
        uint32_t rotation = (uint32_t)(old_state >> 59u);
        return (xor_shifted >> rotation) | (xor_shifted << ((32u - rotation) & 31u));
    }

    void random_seed(random_t *random, uint64_t seed, uint64_t stream)
    {
        random->state = 0;
        random->increment = (stream << 1u) | 1u;
        _random_next(random);
        random->state += seed;
        _random_next(random);
    }

    uint32_t random_uint32(random_t *random) { return _random_next(random); }

    uint64_t random_uint64(random_t *random)
    {
        uint64_t high = _random_next(random);
        return (high << 32) | _random_next(random);
    }

    float32_t random_float(random_t *random)
    {
        return (float32_t)(_random_next(random) >> 8) * 0x1.0p-24f;
    }

    float32_t random_range(random_t *random, float32_t minimum, float32_t maximum)
    {
        return minimum + (maximum - minimum) * random_float(random);
    }

    int32_t random_range(random_t *random, int32_t minimum, int32_t maximum)
    {
        if (maximum <= minimum)
        {
            return minimum;
        }
        uint32_t range = (uint32_t)((int64_t)maximum - (int64_t)minimum + 1); // 0 when the whole int32 range
        if (range == 0)
        {
            return (int32_t)_random_next(random);
        }
        // Lemire's nearly-divisionless unbiased range.
        uint64_t product = (uint64_t)_random_next(random) * range;
        uint32_t low = (uint32_t)product;
        if (low < range)
        {
            uint32_t threshold = (uint32_t)((1ull << 32) - range) % range; // 2^32 mod range, the multiples' remainder, taken in 64 bits
            while (low < threshold)
            {
                product = (uint64_t)_random_next(random) * range;
                low = (uint32_t)product;
            }
        }
        return minimum + (int32_t)(product >> 32);
    }

    bool random_chance(random_t *random, float32_t probability)
    {
        return random_float(random) < probability;
    }

    vector2_t random_unit_vector2(random_t *random)
    {
        float32_t angle = random_float(random) * TAU;
        return {cosf(angle), sinf(angle)};
    }

    vector3_t random_unit_vector3(random_t *random)
    {
        float32_t z = random_float(random) * 2.0f - 1.0f;
        float32_t angle = random_float(random) * TAU;
        float32_t radius = sqrtf(maximum(0.0f, 1.0f - z * z));
        return {radius * cosf(angle), radius * sinf(angle), z};
    }

    vector3_t random_in_unit_sphere(random_t *random)
    {
        return vector3_scale(random_unit_vector3(random), cbrtf(random_float(random)));
    }

    uint32_t random_hash_uint32(uint64_t index, uint64_t seed)
    {
        return (uint32_t)(hash_mix(index ^ hash_mix(seed ^ 0x9e3779b97f4a7c15ull)) >> 32);
    }

    float32_t random_hash_float(uint64_t index, uint64_t seed)
    {
        return (float32_t)(random_hash_uint32(index, seed) >> 8) * 0x1.0p-24f;
    }

    // ============================================================================
    // image
    // ============================================================================

} // namespace pyco
