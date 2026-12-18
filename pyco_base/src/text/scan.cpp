// pyco_base/src/text/scan.cpp - the first of two bytes in a span: the skip that find and the search's fuzzy matcher take
// over the bytes no match can begin at. The contract is in ../internal.h (`_scan_bytes`).

#include "internal.h"
#if defined(__ARM_NEON) || defined(_M_ARM64)
#include <arm_neon.h>
#define PYCO_SCAN_NEON 1
#elif defined(__SSE2__) || defined(_M_X64)
#include <emmintrin.h>
#define PYCO_SCAN_SSE2 1
#endif
#if defined(_MSC_VER) && !defined(__clang__)
#include <intrin.h>
#endif

namespace pyco
{
    namespace text
    {
#if defined(PYCO_SCAN_NEON) || defined(PYCO_SCAN_SSE2)
        static constexpr uint32_t SCAN_BLOCK = 16; // the bytes one vector compare reads

        // The lowest set bit's index of a mask that has one.
        static uint32_t _lowest_bit(uint64_t mask)
        {
#if defined(_MSC_VER) && !defined(__clang__)
            unsigned long index = 0;
            _BitScanForward64(&index, mask);
            return (uint32_t)index;
#else
            return (uint32_t)__builtin_ctzll(mask);
#endif
        }
#endif

        uint32_t _scan_bytes(string_t text, uint32_t from, uint32_t to, uint8_t first, uint8_t second)
        {
            uint32_t end = to < text.length ? to : text.length;
            if (!text.data || from >= end)
            {
                return end;
            }
            const uint8_t *bytes = (const uint8_t *)text.data;
            uint32_t at = from;
            // **Whole blocks only**: a block is loaded where all of its bytes lie before `end`, so no load reads a byte at
            // or past it - not even one a mask would discard. The tail, fewer than a block, is read a byte at a time below.
#if defined(PYCO_SCAN_NEON)
            const uint8x16_t wanted_first = vdupq_n_u8(first);
            const uint8x16_t wanted_second = vdupq_n_u8(second);
            while (end - at >= SCAN_BLOCK)
            {
                uint8x16_t block = vld1q_u8(bytes + at);
                uint8x16_t hits = vorrq_u8(vceqq_u8(block, wanted_first), vceqq_u8(block, wanted_second));
                // the sixteen 0x00/0xff lanes narrowed to sixteen nibbles: byte n's answer is the mask's nibble n
                uint64_t mask = vget_lane_u64(vreinterpret_u64_u8(vshrn_n_u16(vreinterpretq_u16_u8(hits), 4)), 0);
                if (mask)
                {
                    return at + _lowest_bit(mask) / 4;
                }
                at += SCAN_BLOCK;
            }
#elif defined(PYCO_SCAN_SSE2)
            const __m128i wanted_first = _mm_set1_epi8((char)first);
            const __m128i wanted_second = _mm_set1_epi8((char)second);
            while (end - at >= SCAN_BLOCK)
            {
                __m128i block = _mm_loadu_si128((const __m128i *)(const void *)(bytes + at));
                uint32_t mask = (uint32_t)_mm_movemask_epi8(_mm_or_si128(_mm_cmpeq_epi8(block, wanted_first), _mm_cmpeq_epi8(block, wanted_second)));
                if (mask)
                {
                    return at + _lowest_bit(mask);
                }
                at += SCAN_BLOCK;
            }
#endif
            for (; at < end; at++)
            {
                if (bytes[at] == first || bytes[at] == second)
                {
                    return at;
                }
            }
            return end;
        }
    } // namespace text
} // namespace pyco
