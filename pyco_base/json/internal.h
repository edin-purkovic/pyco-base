#pragma once
// internal.h - what the files under pyco_base/json/ share. Never public.
//
// Reading is two passes over one message, and writing their mirror; the files: strings.cpp (white
// space, the scan for the bytes a string must look at, the escapes and UTF-8 - both the open
// pass's checks and the cursor's decoding share one table of what a string may hold), open.cpp
// (the open pass: every byte of a message checked once, the message made or refused, and the
// failure's record), cursor.cpp (the reads, over text the open pass has already proved well
// formed, so a read fails only on a kind the caller did not expect) and writer.cpp (the mirror:
// tokens into a growing buffer, the punctuation and the escapes its own); and framer.cpp, which
// parses no JSON at all - a stream cut into messages by its newlines or LSP's headers.

#include "pyco_json.h"
#include <stdio.h>
#include <string.h>
#include <stdarg.h>
#include <math.h>

namespace pyco
{
    namespace json
    {
        // A number's text up to this long is converted from a copy on the stack; a longer one - JSON
        // numbers have no bound, and a hundred digits is valid - from a copy in the message's arena.
        constexpr uint32_t NUMBER_BUFFER = 64;
        // The arena's blocks: what a message's decoded strings grow by. A string longer than a
        // block gets a block of its own.
        constexpr size_t ARENA_BLOCK_BYTES = 16 * 1024;
        // The most of a token a failure's words quote.
        constexpr uint32_t QUOTED_BYTES = 40;

        // ---- the bit stacks: a bit per level ----------------------------------------------

        inline void _set_bit(uint64_t *bits, uint32_t level, bool value)
        {
            uint64_t bit = 1ull << (level & 63);
            if (value)
            {
                bits[level >> 6] |= bit;
            }
            else
            {
                bits[level >> 6] &= ~bit;
            }
        }

        inline bool _bit(const uint64_t *bits, uint32_t level)
        {
            return (bits[level >> 6] >> (level & 63)) & 1;
        }

        inline void _push_level(uint64_t *objects, uint32_t depth, bool object) // depth: the level's index, before the push
        {
            _set_bit(objects, depth, object);
        }

        inline bool _level_is_object(const uint64_t *objects, uint32_t depth) // depth: open levels, at least 1
        {
            return _bit(objects, depth - 1);
        }

        inline bool _is_space(char character)
        {
            return character == ' ' || character == '\t' || character == '\n' || character == '\r';
        }

        inline uint32_t _skip_space(const char *text, uint32_t offset, uint32_t length)
        {
            while (offset < length && _is_space(text[offset]))
            {
                offset++;
            }
            return offset;
        }

        // ---- strings.cpp -----------------------------------------------------------------

        // Past every byte from `offset` that a string holds as it is: not '"', not '\\', not a
        // control character, not past ASCII. Eight at a time. The writer's: the read side's scan
        // (strings.cpp) stops only where a passed string can need something.
        uint32_t _plain_run(const char *text, uint32_t offset, uint32_t length);
        uint32_t _hex4(const char *text); // four hex digits -> their value; UINT32_MAX when they are not
        // The byte at `offset`, past ASCII, starts no UTF-8 sequence: text::decode reads it as U+FFFD
        // and passes it alone. `next` is the offset after it, or after the sequence it starts.
        bool _not_utf8(const char *text, uint32_t offset, uint32_t length, uint32_t *next);
        inline bool _is_high_surrogate(uint32_t value)
        {
            return value >= 0xd800 && value <= 0xdbff;
        }
        inline bool _is_low_surrogate(uint32_t value)
        {
            return value >= 0xdc00 && value <= 0xdfff;
        }

        // The open pass's look at one string, from the byte after its opening quote. -> true with
        // `end` its closing quote, and `replaced` set when it holds a lone surrogate or bytes that
        // are not UTF-8; false with the first thing wrong in the message's record.
        bool _check_string(message_t *message, uint32_t offset, uint32_t *end, bool *replaced);

        // The cursor's: a string the open pass has passed, from the byte after its opening quote.
        // -> its closing quote; `decoded` whether it must be decoded rather than viewed - an escape
        // in it, or, in a message that has replacements anywhere, bytes that are not UTF-8.
        uint32_t _string_end(const message_t &message, uint32_t offset, bool *decoded);
        uint32_t _decoded_length(const message_t &message, uint32_t start, uint32_t end);
        void _decode(const message_t &message, uint32_t start, uint32_t end, char *out); // out holds _decoded_length bytes
        bool _decoded_equals(const message_t &message, uint32_t start, uint32_t end, string_t wanted);

        // ---- open.cpp ----------------------------------------------------------------------

        // The first failure's record, kept by the message: offset, line, column and the words.
        // Always false, so a failing path is `return _record_failure(...)`.
        bool _record_failure(message_t *message, uint32_t offset, const char *format, ...) PYCO_PRINTF_LIKE(3, 4);
        bool _record_failure_variadic(message_t *message, uint32_t offset, const char *format, va_list arguments);
        // A byte, or the end of the text, as a failure's words name it: 'x', byte 0x0a, the end of the text.
        void _describe_byte(const message_t &message, uint32_t offset, char *buffer, size_t size);
        // Past one number in a message the open pass has passed. -> its end; `integer` when it has no
        // fraction and no exponent.
        uint32_t _number_end(const char *text, uint32_t offset, uint32_t length, bool *integer);
    } // namespace json
} // namespace pyco
