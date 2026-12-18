// numbers.cpp - a .pdoc number token to a value. What counts as a number is the grammar's business
// and lives here; the conversions both ways are core's (string_to_float64, string_to_float32 and
// the round-trip pair the writers call), one C-locale copy for the whole library.

#include "internal.h"

namespace pyco
{
    namespace document
    {
        // ---- numbers: locale-proof, lock-free ---------------------------------------------------
        // The format always uses '.', whatever the process locale says. strtod and printf read the
        // global locale, and on Apple that takes a lock every call (a parallel_for over a file
        // ran at half the serial speed), so every conversion is core's, which goes through the _l
        // variants with the C locale. The tokenising around it stays here: what counts as a
        // number is the .pdoc grammar's business, not core's.
        static float64_t _parse_float64_c(const char *text, char **end)
        {
            float64_t value = 0.0;
            const char *stop = text;
            string_to_float64(text, &value, &stop);
            if (end)
            {
                *end = (char *)stop;
            }
            return value;
        }

        bool _number_to_float64(const char *start, const char *end, float64_t *value)
        {
            size_t length = (size_t)(end - start);
            if (length == 0 || length >= NUMBER_BUFFER)
            {
                return false;
            }
            char buffer[NUMBER_BUFFER];
            memcpy(buffer, start, length);
            buffer[length] = 0;
            char *parsed_end = nullptr;
            *value = _parse_float64_c(buffer, &parsed_end);
            return parsed_end == buffer + length;
        }

        // A float32 is read from the text once, through core's own strtof, never as a double cast
        // down: that rounds twice, and at a float midpoint the second rounding is wrong.
        bool _number_to_float32(const char *start, const char *end, float32_t *value)
        {
            size_t length = (size_t)(end - start);
            if (length == 0 || length >= NUMBER_BUFFER)
            {
                return false;
            }
            char buffer[NUMBER_BUFFER];
            memcpy(buffer, start, length);
            buffer[length] = 0;
            const char *parsed_end = buffer;
            if (!string_to_float32(buffer, value, &parsed_end))
            {
                return false;
            }
            return parsed_end == buffer + length;
        }

        // Integer syntax only: [-+]? ( 0x hex+ | digits+ ). false when the number token has a
        // fraction, an exponent, or is inf / nan; *overflow when it does not fit 64 bits.
        bool _number_to_integer(const char *start, const char *end, bool *negative, uint64_t *magnitude, bool *overflow)
        {
            const char *cursor = start;
            *negative = false;
            *overflow = false;
            if (cursor < end && (*cursor == '-' || *cursor == '+'))
            {
                *negative = *cursor == '-';
                cursor++;
            }
            uint64_t base = 10;
            if (end - cursor > 2 && cursor[0] == '0' && (cursor[1] == 'x' || cursor[1] == 'X'))
            {
                base = 16;
                cursor += 2;
            }
            if (cursor == end)
            {
                return false;
            }
            uint64_t result = 0;
            for (; cursor < end; cursor++)
            {
                char character = *cursor;
                uint64_t digit;
                if (_is_digit(character))
                {
                    digit = (uint64_t)(character - '0');
                }
                else if (base == 16 && character >= 'a' && character <= 'f')
                {
                    digit = (uint64_t)(character - 'a' + 10);
                }
                else if (base == 16 && character >= 'A' && character <= 'F')
                {
                    digit = (uint64_t)(character - 'A' + 10);
                }
                else
                {
                    return false;
                }
                if (result > (UINT64_MAX - digit) / base)
                {
                    *overflow = true;
                    return true;
                }
                result = result * base + digit;
            }
            *magnitude = result;
            return true;
        }
    } // namespace document
} // namespace pyco
