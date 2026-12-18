// strings.cpp - what a JSON string may hold, read two ways: the open pass checks every byte of
// one once, and the cursor finds a passed one's end and decodes it. One escape table and one
// UTF-8 rule serve both, so what open lets through is exactly what a read can decode.
//
// UTF-8 is core's: text::decode turns an overlong form, a surrogate, a value past U+10FFFF and a
// truncated or stray byte into U+FFFD and consumes one byte, which is how "not UTF-8" is told
// from a real U+FFFD (three bytes); text::utf8_valid_end finds the first such byte of a run
// without decoding, which is what the open pass asks. The escapes are RFC 8259's and no more; a
// code point is written back by text::encode.

#include "internal.h"

namespace pyco
{
    namespace json
    {
        // ---- the bytes a string holds as they are ---------------------------------------------

        // **The word scans' one wrap, by design** (named in sanitizer/unsigned.ignore.in): the high bit
        // of each byte of `word` under `bound` (1 for a zero byte, 0x20 for a control character) is set in the answer -
        // (v - 0x01..) & ~v, its subtraction borrowing across bytes on purpose, and `bound` at most 0x20 so the multiply
        // never wraps. It never misses one; a bit it sets falsely stands above a true one, and every caller walks a
        // word with any bit set a byte at a time.
        static uint64_t _bytes_below(uint64_t word, uint64_t bound)
        {
            return (word - 0x0101010101010101ull * bound) & ~word;
        }

        // A byte is plain when a string holds it as it is: not the closing quote, not an escape,
        // not a control character (RFC 8259 section 7: those must be escaped) and not past ASCII,
        // which is UTF-8 to be checked. A string is almost all plain bytes, so eight are tested at
        // once: a zero byte is found by (v - 0x01..) & ~v & 0x80.., exact in that it never misses
        // one, and a byte under 0x20 by the same with 0x20, so a word that tests clean is eight
        // plain bytes. A word that does not is walked a byte at a time to the one that stopped it.
        uint32_t _plain_run(const char *source, uint32_t offset, uint32_t length)
        {
            constexpr uint64_t ONES = 0x0101010101010101ull;
            constexpr uint64_t HIGHS = 0x8080808080808080ull;
            while (length - offset >= 8)
            {
                uint64_t word;
                memcpy(&word, source + offset, 8);
                uint64_t quote = word ^ (ONES * '"');
                uint64_t backslash = word ^ (ONES * '\\');
                uint64_t stops = _bytes_below(quote, 1) | _bytes_below(backslash, 1) | _bytes_below(word, 0x20) | word;
                if (stops & HIGHS)
                {
                    break;
                }
                offset += 8;
            }
            while (offset < length)
            {
                uint8_t byte = (uint8_t)source[offset];
                if (byte == '"' || byte == '\\' || byte < 0x20 || byte >= 0x80)
                {
                    break;
                }
                offset++;
            }
            return offset;
        }

        uint32_t _hex4(const char *source)
        {
            uint32_t value = 0;
            for (uint32_t digit_index = 0; digit_index < 4; digit_index++)
            {
                char character = source[digit_index];
                uint32_t digit;
                if (character >= '0' && character <= '9')
                {
                    digit = (uint32_t)(character - '0');
                }
                else if (character >= 'a' && character <= 'f')
                {
                    digit = (uint32_t)(character - 'a' + 10);
                }
                else if (character >= 'A' && character <= 'F')
                {
                    digit = (uint32_t)(character - 'A' + 10);
                }
                else
                {
                    return UINT32_MAX;
                }
                value = (value << 4) | digit;
            }
            return value;
        }

        // Bytes past ASCII that are not UTF-8: one invalid byte, which text::decode reads as U+FFFD
        // and passes alone - a real U+FFFD is three bytes.
        bool _not_utf8(const char *source, uint32_t offset, uint32_t length, uint32_t *next)
        {
            uint32_t codepoint = 0;
            *next = text::decode(string_t{source, length}, offset, &codepoint);
            return codepoint == text::REPLACEMENT_CHARACTER && *next == offset + 1;
        }

        // ---- the open pass ---------------------------------------------------------------------
        // A string is looked at twice when it holds a byte past ASCII, once when it does not: its
        // structure first - the closing quote, the escapes, the control characters - by a scan that
        // passes high bytes as plain and notes that it did, then its bytes up to the quote as one run
        // of UTF-8 (text::utf8_valid_end). The first failure in document order is never moved by
        // that: a failure the structure finds first checks the bytes before it, and an invalid one
        // there is the failure.

        // _plain_run's scan with high bytes plain: stops at the quote, a backslash or a control
        // character; `high` set when a byte past ASCII was passed.
        static uint32_t _string_bytes_run(const char *source, uint32_t offset, uint32_t length, bool *high)
        {
            constexpr uint64_t ONES = 0x0101010101010101ull;
            constexpr uint64_t HIGHS = 0x8080808080808080ull;
            uint64_t passed = 0;
            while (length - offset >= 8)
            {
                uint64_t word;
                memcpy(&word, source + offset, 8);
                uint64_t quote = word ^ (ONES * '"');
                uint64_t backslash = word ^ (ONES * '\\');
                uint64_t stops = _bytes_below(quote, 1) | _bytes_below(backslash, 1) | _bytes_below(word, 0x20);
                if (stops & HIGHS)
                {
                    break;
                }
                passed |= word;
                offset += 8;
            }
            while (offset < length)
            {
                uint8_t byte = (uint8_t)source[offset];
                if (byte == '"' || byte == '\\' || byte < 0x20)
                {
                    break;
                }
                passed |= byte;
                offset++;
            }
            *high = *high || (passed & HIGHS) != 0;
            return offset;
        }

        // The string's bytes from `start` up to `stop` as UTF-8. The first byte that begins no sequence
        // decides: strict, it is the failure; else it sets `replaced`, all the open pass keeps - the
        // cursor's read replaces each such byte itself - so the rest is not looked at. A sequence
        // never runs past `stop`: the closing quote, a backslash and a control character are no
        // continuation bytes.
        static bool _check_utf8(message_t *message, uint32_t start, uint32_t stop, bool *replaced)
        {
            uint32_t at = text::utf8_valid_end({message->text, stop}, start);
            if (at == stop)
            {
                return true;
            }
            if (message->strict)
            {
                return _record_failure(message, at, "byte 0x%02x in a string is not UTF-8: refused by strict", (uint8_t)message->text[at]);
            }
            *replaced = true;
            return true;
        }

        // Before a failure inside the string at `stop`: the bytes from `start` checked first, when any
        // was past ASCII. -> true when one of them was the failure, recorded.
        static bool _utf8_failed_before(message_t *message, uint32_t start, uint32_t stop, bool high, bool *replaced)
        {
            return high && !_check_utf8(message, start, stop, replaced);
        }

        bool _check_string(message_t *message, uint32_t offset, uint32_t *end, bool *replaced)
        {
            const char *source = message->text;
            uint32_t length = message->length;
            uint32_t opening = offset - 1;
            uint32_t start = offset;
            bool high = false;
            for (;;)
            {
                offset = _string_bytes_run(source, offset, length, &high);
                if (offset >= length)
                {
                    if (_utf8_failed_before(message, start, length, high, replaced))
                    {
                        return false;
                    }
                    return _record_failure(message, opening, "a string that never ends: no closing '\"'");
                }
                uint8_t byte = (uint8_t)source[offset];
                if (byte == '"')
                {
                    *end = offset;
                    return !high || _check_utf8(message, start, offset, replaced);
                }
                if (byte == '\\')
                {
                    if (offset + 1 >= length)
                    {
                        if (_utf8_failed_before(message, start, length, high, replaced))
                        {
                            return false;
                        }
                        return _record_failure(message, opening, "a string that never ends: no closing '\"'");
                    }
                    char escape = source[offset + 1];
                    if (escape == '"' || escape == '\\' || escape == '/' || escape == 'b' || escape == 'f' || escape == 'n' || escape == 'r' || escape == 't')
                    {
                        offset += 2;
                        continue;
                    }
                    if (escape != 'u')
                    {
                        char described[32];
                        _describe_byte(*message, offset + 1, described, sizeof(described));
                        if (_utf8_failed_before(message, start, offset, high, replaced))
                        {
                            return false;
                        }
                        return _record_failure(message, offset, "an escape JSON does not have: '\\' then %s", described);
                    }
                    uint32_t value = length - offset >= 6 ? _hex4(source + offset + 2) : UINT32_MAX;
                    if (value == UINT32_MAX)
                    {
                        if (_utf8_failed_before(message, start, offset, high, replaced))
                        {
                            return false;
                        }
                        return _record_failure(message, offset, "'\\u' must be followed by four hex digits");
                    }
                    uint32_t escape_offset = offset;
                    offset += 6;
                    if (_is_high_surrogate(value) && length - offset >= 6 && source[offset] == '\\' && source[offset + 1] == 'u' && _is_low_surrogate(_hex4(source + offset + 2)))
                    {
                        offset += 6; // a pair: one code point past U+FFFF
                        continue;
                    }
                    if (_is_high_surrogate(value) || _is_low_surrogate(value))
                    {
                        if (message->strict)
                        {
                            if (_utf8_failed_before(message, start, escape_offset, high, replaced))
                            {
                                return false;
                            }
                            return _record_failure(message, escape_offset, "a lone surrogate \\u%04x, which is not a character: refused by strict", value);
                        }
                        *replaced = true;
                    }
                    continue;
                }
                if (_utf8_failed_before(message, start, offset, high, replaced))
                {
                    return false;
                }
                return _record_failure(message, offset, "a control character (byte 0x%02x) in a string: JSON escapes it", byte); // the scan stops at nothing else
            }
        }

        // ---- the cursor's: strings the open pass has passed ----------------------------------

        // The read side's scan of a string the open pass passed: it stops only at what that pass left
        // a read to do - a quote, which ends the string, and a backslash, which begins an escape. A
        // control character cannot be in a passed string (the open pass refuses one, in every mode), and
        // a byte past ASCII is UTF-8 unless the message says something was replaced; `high` says whether
        // any was passed, so only then, and only in such a message, are they looked at again.
        static uint32_t _passed_run(const char *source, uint32_t offset, uint32_t length, bool *high)
        {
            constexpr uint64_t ONES = 0x0101010101010101ull;
            constexpr uint64_t HIGHS = 0x8080808080808080ull;
            uint64_t passed = 0;
            while (length - offset >= 8)
            {
                uint64_t word;
                memcpy(&word, source + offset, 8);
                uint64_t quote = word ^ (ONES * '"');
                uint64_t backslash = word ^ (ONES * '\\');
                uint64_t stops = _bytes_below(quote, 1) | _bytes_below(backslash, 1);
                if (stops & HIGHS)
                {
                    break;
                }
                passed |= word;
                offset += 8;
            }
            while (offset < length && source[offset] != '"' && source[offset] != '\\')
            {
                passed |= (uint8_t)source[offset];
                offset++;
            }
            *high = *high || (passed & HIGHS) != 0;
            return offset;
        }

        uint32_t _string_end(const message_t &message, uint32_t offset, bool *decoded)
        {
            const char *source = message.text;
            uint32_t start = offset;
            bool high = false;
            *decoded = false;
            for (;;)
            {
                offset = _passed_run(source, offset, message.length, &high);
                if (source[offset] == '\\')
                {
                    *decoded = true;
                    offset += 2; // the escaped byte, never a quote that ends; \uXXXX's hex digits never are either
                    continue;
                }
                // The closing quote. A message with a replacement anywhere may hold bytes here that are
                // not UTF-8, which a read replaces: then the string is decoded rather than viewed.
                if (message.replaced && high && !*decoded)
                {
                    *decoded = text::utf8_valid_end({source, offset}, start) < offset;
                }
                return offset;
            }
        }

        // The plain bytes of a passed string from `start`, up to its next escape or - in a message with
        // a replacement anywhere - its next byte that begins no UTF-8 sequence, whichever comes first.
        static uint32_t _plain_until(const message_t &message, uint32_t start, uint32_t end)
        {
            bool high = false;
            uint32_t run = _passed_run(message.text, start, end, &high);
            if (message.replaced && high)
            {
                run = text::utf8_valid_end({message.text, run}, start);
            }
            return run;
        }

        // One unit of a passed string where its plain bytes stop (_plain_until): an escape, or a byte
        // that begins no UTF-8 sequence, which reads as U+FFFD. Decoded into `out`. -> the offset after it.
        static uint32_t _decode_unit(const message_t &message, uint32_t offset, char out[4], uint32_t *bytes)
        {
            const char *source = message.text;
            uint8_t byte = (uint8_t)source[offset];
            if (byte == '\\')
            {
                char escape = source[offset + 1];
                char simple = 0;
                switch (escape)
                {
                case '"':
                case '\\':
                case '/':
                    simple = escape;
                    break;
                case 'b':
                    simple = '\b';
                    break;
                case 'f':
                    simple = '\f';
                    break;
                case 'n':
                    simple = '\n';
                    break;
                case 'r':
                    simple = '\r';
                    break;
                case 't':
                    simple = '\t';
                    break;
                default:
                    break;
                }
                if (simple)
                {
                    out[0] = simple;
                    *bytes = 1;
                    return offset + 2;
                }
                uint32_t value = _hex4(source + offset + 2);
                offset += 6;
                // A pair's second half: in a string the open pass passed, a '\\' is followed by its escape
                // and the string by its closing quote, so these reads stay inside it - no bound of its own.
                if (_is_high_surrogate(value) && source[offset] == '\\' && source[offset + 1] == 'u')
                {
                    uint32_t low = _hex4(source + offset + 2);
                    if (_is_low_surrogate(low))
                    {
                        value = 0x10000 + ((value - 0xd800) << 10) + (low - 0xdc00);
                        offset += 6;
                    }
                }
                if (_is_high_surrogate(value) || _is_low_surrogate(value))
                {
                    value = text::REPLACEMENT_CHARACTER; // lone: the open pass let it through only without strict
                }
                *bytes = text::encode(value, out);
                return offset;
            }
            *bytes = text::encode(text::REPLACEMENT_CHARACTER, out); // a byte that is not UTF-8, consumed alone as decode does
            return offset + 1;
        }

        uint32_t _decoded_length(const message_t &message, uint32_t start, uint32_t end)
        {
            uint32_t total = 0;
            while (start < end)
            {
                uint32_t run = _plain_until(message, start, end);
                total += run - start;
                start = run;
                if (start >= end)
                {
                    break;
                }
                char unit[4];
                uint32_t bytes = 0;
                start = _decode_unit(message, start, unit, &bytes);
                total += bytes;
            }
            return total;
        }

        void _decode(const message_t &message, uint32_t start, uint32_t end, char *out)
        {
            while (start < end)
            {
                uint32_t run = _plain_until(message, start, end);
                memcpy(out, message.text + start, run - start);
                out += run - start;
                start = run;
                if (start >= end)
                {
                    break;
                }
                uint32_t bytes = 0;
                start = _decode_unit(message, start, out, &bytes);
                out += bytes;
            }
        }

        bool _decoded_equals(const message_t &message, uint32_t start, uint32_t end, string_t wanted)
        {
            uint32_t matched = 0;
            while (start < end)
            {
                uint32_t run = _plain_until(message, start, end);
                uint32_t plain = run - start;
                if (plain > wanted.length - matched || memcmp(message.text + start, wanted.data + matched, plain) != 0)
                {
                    return false;
                }
                matched += plain;
                start = run;
                if (start >= end)
                {
                    break;
                }
                char unit[4];
                uint32_t bytes = 0;
                start = _decode_unit(message, start, unit, &bytes);
                if (bytes > wanted.length - matched || memcmp(unit, wanted.data + matched, bytes) != 0)
                {
                    return false;
                }
                matched += bytes;
            }
            return matched == wanted.length;
        }
    } // namespace json
} // namespace pyco
