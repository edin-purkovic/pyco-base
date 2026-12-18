// strings.cpp - number text that ignores the locale, color text, and the formatting helpers.

#include "internal.h"

namespace pyco
{
    // ---- numbers: locale-proof, lock-free -------------------------------------------
    // A data file always writes '.', whatever the process locale says. strtod and atof
    // read the global locale - so "1.5" parses as 1 under a German or French one - and on
    // Apple reading it takes a lock every call (a parallel_for over a .pdoc file ran at half
    // the serial speed until this was found). Everything pyco base parses out of a file goes
    // through the _l variants against the C locale instead: Apple's xlocale takes NULL for
    // it, glibc and Windows want a handle.

#if defined(_WIN32)
    static _locale_t _c_locale()
    {
        static _locale_t locale = _create_locale(LC_ALL, "C"); // C++ initialises a local static once, thread-safely
        return locale;
    }
#elif !defined(__APPLE__)
    static locale_t _c_locale()
    {
        static locale_t locale = newlocale(LC_ALL_MASK, "C", (locale_t)0);
        return locale;
    }
#endif

    // ---- a decimal's digits ---------------------------------------------------------------------
    // A decimal is scanned once, and its first 19 significant digits - all a uint64 holds - become
    // w x 10^q, which Eisel-Lemire (decimal.cpp) turns into the nearest float with no fallback. A
    // decimal of more digits lies strictly between w and w + 1 (x 10^q), so when the two give one
    // float it is that float; when they do not - rare - the text goes to strtod. strtod also reads
    // what is not a decimal: hexadecimal, inf, nan.
    //
    // A number's text has no length bound - a JSON number may be a hundred digits or sixty-four
    // million - and what strtod costs on a long one is the platform's: gdtoa here, the UCRT on
    // Windows and glibc's are three strtods, and each does its own big-number work. But only so many
    // significant digits can decide how a decimal rounds: 769 for a double and 114 for a float
    // (fast_float's bounds, `binary_format<>::max_digits()`). So a decimal past them is handed to strtod
    // as its first digits and one more: a '1' when any digit left out is not zero, which lies
    // strictly between the digits kept and the next decimal of that length, and so rounds as every
    // digit would - up past a halfway point the dropped digits were above, to even on one they
    // were not. The cost of a number is then its scan, whatever the platform.
    //
    // Every answer is the nearest float, a tie to the even one, whatever rounding mode the thread
    // has set: Eisel-Lemire's by construction, strtod's by FE_TONEAREST set around its call when the
    // thread's mode is another, and put back after.
    constexpr uint32_t FLOAT64_DECIMAL_DIGITS = 769;
    constexpr uint32_t FLOAT32_DECIMAL_DIGITS = 114;
    constexpr uint32_t BOUNDED_TEXT_BYTES = FLOAT64_DECIMAL_DIGITS + 64; // sign, "0.", the digits, the sticky one, "e" and an exponent
    constexpr int64_t EXPONENT_SATURATION = 1000000000000000ll;          // past any exponent a float can use, short of int64's end

    struct _decimal_t
    {
        const char *sign;          // '+' or '-', or null
        const char *integer;       // the digits before the point
        const char *integer_first; // its first that is not '0', or its end
        const char *integer_end;
        const char *fraction;       // the digits after it
        const char *fraction_first; // its first that is not '0', or its end
        const char *fraction_end;
        int64_t exponent; // what follows e or E, saturated
        uint64_t exponent_digits;
        const char *end; // what strtod would read to
    };

    static bool _is_digit(char character)
    {
        return character >= '0' && character <= '9';
    }

    // Past every '0' from `at`, up to `end`, eight at a time: where the digits a bound leaves out are
    // looked through for one that is not zero, between known ends.
    static const char *_zeros_end(const char *at, const char *end)
    {
        while (end - at >= 8)
        {
            uint64_t word;
            memcpy(&word, at, 8);
            if (word != 0x3030303030303030ull)
            {
                break;
            }
            at += 8;
        }
        while (at < end && *at == '0')
        {
            at++;
        }
        return at;
    }

    // What strtod reads of `text` as a decimal: white space, a sign, digits with or without a point
    // (at least one digit), then an exponent only if a digit follows its e and sign. False for
    // anything else - hexadecimal, inf, nan, nothing - which strtod reads itself.
    static bool _scan_decimal(const char *text, _decimal_t *decimal)
    {
        *decimal = {};
        const char *scan = text;
        while (*scan == ' ' || *scan == '\t' || *scan == '\n' || *scan == '\v' || *scan == '\f' || *scan == '\r')
        {
            scan++;
        }
        if (*scan == '+' || *scan == '-')
        {
            decimal->sign = scan++;
        }
        // Each run is walked once, its leading zeros apart from the rest, so the bound's copy
        // starts where the significant digits do and never walks the zeros again.
        decimal->integer = scan;
        while (*scan == '0')
        {
            scan++;
        }
        decimal->integer_first = scan;
        while (_is_digit(*scan))
        {
            scan++;
        }
        decimal->integer_end = scan;
        decimal->fraction = scan;
        decimal->fraction_first = scan;
        decimal->fraction_end = scan;
        if (*scan == '.')
        {
            decimal->fraction = ++scan;
            while (*scan == '0')
            {
                scan++;
            }
            decimal->fraction_first = scan;
            while (_is_digit(*scan))
            {
                scan++;
            }
            decimal->fraction_end = scan;
        }
        if (decimal->integer == decimal->integer_end && decimal->fraction == decimal->fraction_end)
        {
            return false;
        }
        if (decimal->integer_end - decimal->integer == 1 && *decimal->integer == '0' && (scan[0] == 'x' || scan[0] == 'X'))
        {
            return false; // "0x": hexadecimal, strtod's
        }
        decimal->end = scan;
        if (*scan == 'e' || *scan == 'E')
        {
            const char *exponent = scan + 1;
            bool negative = false;
            if (*exponent == '+' || *exponent == '-')
            {
                negative = *exponent == '-';
                exponent++;
            }
            if (_is_digit(*exponent))
            {
                int64_t value = 0;
                for (; _is_digit(*exponent); exponent++)
                {
                    if (value < EXPONENT_SATURATION)
                    {
                        value = value * 10 + (*exponent - '0');
                    }
                    decimal->exponent_digits++;
                }
                decimal->exponent = negative ? -value : value;
                decimal->end = exponent;
            }
        }
        return true;
    }

    // `text` as strtod will be handed it: itself, or - for a decimal of more digits than `bound`, or
    // of an exponent longer than a float could use - a copy in `buffer` of its first `bound`
    // significant digits, a sticky '1' when any it leaves out is not zero, and the exponent that puts
    // the point back. `*end` is then where the decimal ends in `text`, else null: strtod's own.
    static const char *_bounded(const char *text, uint32_t bound, char *buffer, const char **end)
    {
        *end = nullptr;
        _decimal_t decimal;
        if (!_scan_decimal(text, &decimal))
        {
            return text;
        }
        uint64_t digits = (uint64_t)(decimal.integer_end - decimal.integer) + (uint64_t)(decimal.fraction_end - decimal.fraction);
        if (digits <= bound && decimal.exponent_digits <= 18)
        {
            return text;
        }
        // The significant digits begin at the integer run's first that is not zero, or - when it has
        // none - at the fraction run's; the copy is 0.ddd e<E>, E the place of that first digit
        // moved by the text's own exponent.
        char *out = buffer;
        if (decimal.sign && *decimal.sign == '-')
        {
            *out++ = '-';
        }
        *out++ = '0';
        *out++ = '.';
        bool in_integer = decimal.integer_first < decimal.integer_end;
        const char *at = in_integer ? decimal.integer_first : decimal.fraction_first;
        const char *run_end = in_integer ? decimal.integer_end : decimal.fraction_end;
        if (at == run_end)
        {
            *out++ = '0'; // every digit a zero: a zero, its sign kept
            *out = 0;
            *end = decimal.end;
            return buffer;
        }
        int64_t exponent = (in_integer ? (int64_t)(decimal.integer_end - at) : -(int64_t)(at - decimal.fraction)) + decimal.exponent;
        // The first `bound` of them, a run at a time.
        uint32_t kept = 0;
        for (;;)
        {
            uint32_t taken = (uint32_t)minimum<int64_t>((int64_t)(bound - kept), run_end - at);
            memcpy(out, at, taken);
            out += taken;
            kept += taken;
            at += taken;
            if (kept == bound || !in_integer)
            {
                break;
            }
            in_integer = false; // on into the fraction run
            at = decimal.fraction;
            run_end = decimal.fraction_end;
        }
        // The sticky digit: a '1' when any digit left out is not zero.
        bool sticky = _zeros_end(at, run_end) < run_end || (in_integer && _zeros_end(decimal.fraction, decimal.fraction_end) < decimal.fraction_end);
        if (sticky)
        {
            *out++ = '1';
        }
        snprintf(out, (size_t)(buffer + BOUNDED_TEXT_BYTES - out), "e%lld", (long long)exponent);
        *end = decimal.end;
        return buffer;
    }

    // A scanned decimal's first 19 significant digits as w x 10^q, and whether any digit past them
    // is not zero - `truncated`, the value then strictly between w and w + 1. Leading zeros are not
    // significant; zeros inside and after are, until the 19.
    static void _gather(const _decimal_t &decimal, uint64_t *w, int64_t *q, bool *truncated)
    {
        constexpr uint32_t DIGITS = 19;
        uint64_t value = 0;
        uint32_t count = 0;
        int64_t exponent = decimal.exponent;
        const char *at = decimal.integer_first;
        for (; at < decimal.integer_end && count < DIGITS; at++, count++)
        {
            value = value * 10 + (uint64_t)(*at - '0');
        }
        exponent += decimal.integer_end - at; // the integer digits left out each still count ten
        bool left_out = _zeros_end(at, decimal.integer_end) < decimal.integer_end;
        const char *fraction = count == 0 ? decimal.fraction_first : decimal.fraction; // a fraction's leading zeros are places, not digits
        exponent -= fraction - decimal.fraction;
        for (; fraction < decimal.fraction_end && count < DIGITS; fraction++, count++)
        {
            value = value * 10 + (uint64_t)(*fraction - '0');
            exponent--;
        }
        left_out = left_out || _zeros_end(fraction, decimal.fraction_end) < decimal.fraction_end;
        *w = value;
        *q = exponent;
        *truncated = left_out;
    }

    // strtod_l / strtof_l in the C locale, rounding to nearest whatever the thread's mode: what a
    // decimal's digits alone cannot decide, and what is not a decimal.
    struct _round_to_nearest_t
    {
        int previous;
    };

    static _round_to_nearest_t _round_to_nearest_begin()
    {
        int previous = fegetround();
        if (previous != FE_TONEAREST)
        {
            fesetround(FE_TONEAREST);
        }
        return {previous};
    }

    static void _round_to_nearest_end(_round_to_nearest_t saved)
    {
        if (saved.previous != FE_TONEAREST)
        {
            fesetround(saved.previous);
        }
    }

    bool string_to_float64(const char *text, float64_t *value, const char **end)
    {
        if (end)
        {
            *end = text;
        }
        if (!text)
        {
            return false;
        }
        _decimal_t decimal;
        if (_scan_decimal(text, &decimal))
        {
            uint64_t w = 0;
            int64_t q = 0;
            bool truncated = false;
            _gather(decimal, &w, &q, &truncated);
            uint64_t bits = _nearest_float64(w, q);
            if (!truncated || bits == _nearest_float64(w + 1, q))
            {
                bits |= decimal.sign && *decimal.sign == '-' ? 0x8000000000000000ull : 0;
                if (end)
                {
                    *end = decimal.end;
                }
                if (value)
                {
                    memcpy(value, &bits, sizeof(bits));
                }
                return true;
            }
        }
        char bounded[BOUNDED_TEXT_BYTES];
        const char *decimal_end = nullptr;
        const char *handed = _bounded(text, FLOAT64_DECIMAL_DIGITS, bounded, &decimal_end);
        char *stop = nullptr;
        _round_to_nearest_t mode = _round_to_nearest_begin();
#if defined(_WIN32)
        float64_t parsed = _strtod_l(handed, &stop, _c_locale());
#elif defined(__APPLE__)
        float64_t parsed = strtod_l(handed, &stop, nullptr);
#else
        float64_t parsed = strtod_l(handed, &stop, _c_locale());
#endif
        _round_to_nearest_end(mode);
        if (stop == handed)
        {
            return false; // nothing numeric here at all, which is not the same as a zero
        }
        if (end)
        {
            *end = decimal_end ? decimal_end : stop;
        }
        if (value)
        {
            *value = parsed;
        }
        return true;
    }

    // Its own float, never a double and a cast: rounding the text to a double and the double to a
    // float rounds twice, and at a float midpoint the second rounding is wrong -
    // "1.0000000596046447753906250000001" is just above the midpoint between 1 and the next float,
    // so it reads as 1.00000012, but its double is the midpoint itself, which ties to even: 1.
    bool string_to_float32(const char *text, float32_t *value, const char **end)
    {
        if (end)
        {
            *end = text;
        }
        if (!text)
        {
            return false;
        }
        _decimal_t decimal;
        if (_scan_decimal(text, &decimal))
        {
            uint64_t w = 0;
            int64_t q = 0;
            bool truncated = false;
            _gather(decimal, &w, &q, &truncated);
            uint32_t bits = _nearest_float32(w, q);
            if (!truncated || bits == _nearest_float32(w + 1, q))
            {
                bits |= decimal.sign && *decimal.sign == '-' ? 0x80000000u : 0;
                if (end)
                {
                    *end = decimal.end;
                }
                if (value)
                {
                    memcpy(value, &bits, sizeof(bits));
                }
                return true;
            }
        }
        char bounded[BOUNDED_TEXT_BYTES];
        const char *decimal_end = nullptr;
        const char *handed = _bounded(text, FLOAT32_DECIMAL_DIGITS, bounded, &decimal_end);
        char *stop = nullptr;
        _round_to_nearest_t mode = _round_to_nearest_begin();
#if defined(_WIN32)
        float32_t parsed = _strtof_l(handed, &stop, _c_locale());
#elif defined(__APPLE__)
        float32_t parsed = strtof_l(handed, &stop, nullptr);
#else
        float32_t parsed = strtof_l(handed, &stop, _c_locale());
#endif
        _round_to_nearest_end(mode);
        if (stop == handed)
        {
            return false;
        }
        if (end)
        {
            *end = decimal_end ? decimal_end : stop;
        }
        if (value)
        {
            *value = parsed;
        }
        return true;
    }

    uint32_t float64_to_string(char *buffer, size_t size, float64_t value, uint32_t decimals)
    {
        if (!buffer || size == 0)
        {
            return 0;
        }
        int32_t places = (int32_t)minimum(decimals, 17u); // past 17 the digits are noise, and %.*f would happily print them
#if defined(_WIN32)
        int32_t length = _snprintf_l(buffer, size, "%.*f", _c_locale(), places, value);
#elif defined(__APPLE__)
        int32_t length = snprintf_l(buffer, size, nullptr, "%.*f", places, value);
#else
        locale_t previous = uselocale(_c_locale());
        int32_t length = snprintf(buffer, size, "%.*f", places, value);
        uselocale(previous);
#endif
        if (length < 0)
        {
            buffer[0] = 0;
            return 0;
        }
        return (uint32_t)minimum((size_t)length, size - 1); // what was actually written, truncation included
    }

    uint32_t float32_to_string(char *buffer, size_t size, float32_t value, uint32_t decimals)
    {
        return float64_to_string(buffer, size, (float64_t)value, decimals);
    }

    // ---- integers ---------------------------------------------------------------------------------
    // The digits from the last, into the end of a scratch run, then as many as the buffer holds.

    static uint32_t _integer_text(char *buffer, size_t size, bool negative, uint64_t magnitude)
    {
        if (!buffer || size == 0)
        {
            return 0;
        }
        char digits[24];
        char *end = digits + sizeof(digits);
        char *at = end;
        do
        {
            *--at = (char)('0' + magnitude % 10);
            magnitude /= 10;
        } while (magnitude);
        if (negative)
        {
            *--at = '-';
        }
        uint32_t length = (uint32_t)minimum((size_t)(end - at), size - 1);
        memcpy(buffer, at, length);
        buffer[length] = 0;
        return length;
    }

    uint32_t int64_to_string(char *buffer, size_t size, int64_t value)
    {
        // INT64_MIN's magnitude fits a uint64, not an int64: one past -(value + 1), which every negative value has
        uint64_t magnitude = value < 0 ? (uint64_t)(-(value + 1)) + 1u : (uint64_t)value;
        return _integer_text(buffer, size, value < 0, magnitude);
    }

    uint32_t uint64_to_string(char *buffer, size_t size, uint64_t value)
    {
        return _integer_text(buffer, size, false, value);
    }

    // ---- text that reads back to the same value ---------------------------------------------
    // The shortest decimal that reads back to the value through the reader of its own type - of
    // those, the nearest to it, a tie to the even one (decimal.cpp, Schubfach) - laid out as
    // "%.Pg" lays it out, P the larger of its digit count and 15 for a double, 6 for a float: the
    // precision the .pdoc's first formatter, a loop of "%.Ng" from there, stopped at whenever its
    // first try read back. So a spelling is that loop's everywhere but at a power of two, where the
    // interval below is half the one above and the loop wrote a digit more than it needed. The
    // spelling is what the .pdoc format writes; JSON writes the same.

    // nan, inf and -inf, which no number syntax spells: the .pdoc writes them as words. -> the
    // length, or -1 when `value` is finite.
    static int32_t _print_not_finite(char *buffer, size_t size, float64_t value)
    {
        if (isnan(value))
        {
            return snprintf(buffer, size, "nan");
        }
        if (isinf(value))
        {
            return snprintf(buffer, size, value < 0 ? "-inf" : "inf");
        }
        return -1;
    }

    static uint32_t _written(char *buffer, size_t size, int32_t length)
    {
        if (length < 0)
        {
            buffer[0] = 0;
            return 0;
        }
        return (uint32_t)minimum((size_t)length, size - 1); // what was actually written, truncation included
    }

    // digits x 10^exponent ({0, 0} for a zero), signed, as "%.Pg" writes it: scientific when its
    // decimal exponent X is below -4 or at least P, fixed otherwise; no trailing zero, no '.'
    // without a fraction, the exponent's sign always and two digits at least.
    static uint32_t _decimal_text(char *buffer, size_t size, bool negative, _shortest_t decimal, uint32_t least_precision)
    {
        char digits[20];
        uint32_t count = 0;
        uint64_t rest = decimal.digits;
        do
        {
            digits[count++] = (char)('0' + rest % 10);
            rest /= 10;
        } while (rest != 0);
        for (uint32_t index = 0; index < count / 2; index++) // written backwards
        {
            char swapped = digits[index];
            digits[index] = digits[count - 1 - index];
            digits[count - 1 - index] = swapped;
        }
        int32_t precision = (int32_t)maximum(count, least_precision);
        int32_t x = (int32_t)count - 1 + decimal.exponent;
        char text[48]; // '-', 17 digits, '.' and "e-324", or "0.0000" and 17 digits
        uint32_t length = 0;
        if (negative)
        {
            text[length++] = '-';
        }
        if (x < -4 || x >= precision)
        {
            text[length++] = digits[0];
            if (count > 1)
            {
                text[length++] = '.';
                memcpy(text + length, digits + 1, count - 1);
                length += count - 1;
            }
            text[length++] = 'e';
            text[length++] = x < 0 ? '-' : '+';
            uint32_t magnitude = (uint32_t)(x < 0 ? -x : x);
            if (magnitude >= 100)
            {
                text[length++] = (char)('0' + magnitude / 100);
            }
            text[length++] = (char)('0' + magnitude / 10 % 10);
            text[length++] = (char)('0' + magnitude % 10);
        }
        else if (x >= 0)
        {
            for (int32_t place = 0; place <= x; place++)
            {
                text[length++] = place < (int32_t)count ? digits[place] : '0';
            }
            if ((int32_t)count > x + 1)
            {
                text[length++] = '.';
                memcpy(text + length, digits + x + 1, count - (uint32_t)(x + 1));
                length += count - (uint32_t)(x + 1);
            }
        }
        else
        {
            text[length++] = '0';
            text[length++] = '.';
            for (int32_t place = -1; place > x; place--)
            {
                text[length++] = '0';
            }
            memcpy(text + length, digits, count);
            length += count;
        }
        uint32_t written = (uint32_t)minimum((size_t)length, size - 1);
        memcpy(buffer, text, written);
        buffer[written] = 0;
        return written;
    }

    uint32_t float64_to_round_trip_string(char *buffer, size_t size, float64_t value)
    {
        if (!buffer || size == 0)
        {
            return 0;
        }
        int32_t length = _print_not_finite(buffer, size, value);
        if (length >= 0)
        {
            return _written(buffer, size, length);
        }
        return _decimal_text(buffer, size, signbit(value), _shortest_float64(fabs(value)), 15);
    }

    uint32_t float32_to_round_trip_string(char *buffer, size_t size, float32_t value)
    {
        if (!buffer || size == 0)
        {
            return 0;
        }
        int32_t length = _print_not_finite(buffer, size, (float64_t)value);
        if (length >= 0)
        {
            return _written(buffer, size, length);
        }
        return _decimal_text(buffer, size, signbit(value), _shortest_float32(fabsf(value)), 6);
    }

    // ---- color text ---------------------------------------------------------------------
    //
    // Hex only, and only the four CSS lengths. The named colors, rgb() and hsl() belong to a
    // stylesheet and live in the svg front end; what a color field takes and what a
    // configuration file writes is a hex triple, and that is a core string operation like the
    // number pair above it.

    static bool _hex_digit(char character, uint32_t *value)
    {
        if (character >= '0' && character <= '9')
        {
            *value = (uint32_t)(character - '0');
        }
        else if (character >= 'a' && character <= 'f')
        {
            *value = (uint32_t)(character - 'a') + 10;
        }
        else if (character >= 'A' && character <= 'F')
        {
            *value = (uint32_t)(character - 'A') + 10;
        }
        else
        {
            return false;
        }
        return true;
    }

    bool color_from_hex(const char *text, color_t *value)
    {
        if (!text || !value)
        {
            return false;
        }
        while (*text == ' ' || *text == '\t')
        {
            text++;
        }
        if (*text == '#')
        {
            text++;
        }
        uint32_t digits[8] = {};
        uint32_t count = 0;
        while (count < PYCO_COUNT_OF(digits) && _hex_digit(text[count], &digits[count]))
        {
            count++;
        }
        const char *rest = text + count;
        while (*rest == ' ' || *rest == '\t')
        {
            rest++; // trailing space is not a digit, but it is not a mistake either
        }
        if (*rest != 0)
        {
            return false; // more than eight digits, or something that is not one at all
        }
        uint32_t channels[4] = {0, 0, 0, 255};
        if (count == 3 || count == 4)
        {
            // The short form doubles each digit, so f is ff - the value the long form would
            // have written, not f0.
            for (uint32_t index = 0; index < count; index++)
            {
                channels[index] = digits[index] * 17;
            }
        }
        else if (count == 6 || count == 8)
        {
            for (uint32_t index = 0; index * 2 < count; index++)
            {
                channels[index] = digits[index * 2] * 16 + digits[index * 2 + 1];
            }
        }
        else
        {
            return false;
        }
        *value = color_rgb8((uint8_t)channels[0], (uint8_t)channels[1], (uint8_t)channels[2], (uint8_t)channels[3]);
        return true;
    }

    uint32_t color_to_hex(char *buffer, size_t size, color_t color, bool alpha)
    {
        if (!buffer || size == 0)
        {
            return 0;
        }
        static const char DIGITS[] = "0123456789abcdef";
        float32_t channels[4] = {color.r, color.g, color.b, color.a};
        char text[11];
        text[0] = '#';
        uint32_t length = 1;
        for (uint32_t index = 0; index < (alpha ? 4u : 3u); index++)
        {
            uint32_t byte = (uint32_t)(clamp(channels[index], 0.0f, 1.0f) * 255.0f + 0.5f);
            text[length++] = DIGITS[(byte >> 4) & 0xf];
            text[length++] = DIGITS[byte & 0xf];
        }
        text[length] = 0;
        size_t written = minimum((size_t)length, size - 1);
        memcpy(buffer, text, written);
        buffer[written] = 0;
        return (uint32_t)written;
    }

    // The sextant form: hue is cut into six 60-degree runs, and inside one run exactly one
    // channel ramps while the other two sit at the maximum and the minimum. Writing it that way
    // makes the round trip exact - the inverse reads the same three numbers back out - instead
    // of relying on a chain of divisions to land on the value it started from.
    color_t color_from_hsv(float32_t hue, float32_t saturation, float32_t value, float32_t alpha)
    {
        saturation = clamp(saturation, 0.0f, 1.0f);
        value = clamp(value, 0.0f, 1.0f);
        if (saturation <= 0.0f)
        {
            return {value, value, value, alpha};
        }
        hue = fmodf(hue, 360.0f);
        if (hue < 0.0f)
        {
            hue += 360.0f;
        }
        float32_t sextant = hue / 60.0f;
        uint32_t run = (uint32_t)sextant % 6u;
        float32_t fraction = sextant - floorf(sextant);
        float32_t low = value * (1.0f - saturation);
        float32_t falling = value * (1.0f - saturation * fraction);
        float32_t rising = value * (1.0f - saturation * (1.0f - fraction));
        switch (run)
        {
        case 0:
            return {value, rising, low, alpha};
        case 1:
            return {falling, value, low, alpha};
        case 2:
            return {low, value, rising, alpha};
        case 3:
            return {low, falling, value, alpha};
        case 4:
            return {rising, low, value, alpha};
        default:
            return {value, low, falling, alpha};
        }
    }

    void color_to_hsv(color_t color, float32_t *hue, float32_t *saturation, float32_t *value)
    {
        float32_t high = maximum(color.r, maximum(color.g, color.b));
        float32_t low = minimum(color.r, minimum(color.g, color.b));
        float32_t span = high - low;
        float32_t degrees = 0.0f;
        if (span > 0.0f)
        {
            if (high == color.r)
            {
                degrees = 60.0f * fmodf((color.g - color.b) / span, 6.0f);
            }
            else if (high == color.g)
            {
                degrees = 60.0f * ((color.b - color.r) / span + 2.0f);
            }
            else
            {
                degrees = 60.0f * ((color.r - color.g) / span + 4.0f);
            }
            if (degrees < 0.0f)
            {
                degrees += 360.0f;
            }
        }
        if (hue)
        {
            *hue = degrees;
        }
        if (saturation)
        {
            *saturation = high > 0.0f ? span / high : 0.0f;
        }
        if (value)
        {
            *value = high;
        }
    }

    color_t color_from_hsl(float32_t hue, float32_t saturation, float32_t lightness, float32_t alpha)
    {
        saturation = clamp(saturation, 0.0f, 1.0f);
        lightness = clamp(lightness, 0.0f, 1.0f);
        // HSL and HSV are the same cone read from different ends, so this is HSV's arithmetic with
        // the two coordinates converted rather than a second copy of the sextant switch.
        float32_t value = lightness + saturation * minimum(lightness, 1.0f - lightness);
        float32_t value_saturation = value > 0.0f ? 2.0f * (1.0f - lightness / value) : 0.0f;
        return color_from_hsv(hue, value_saturation, value, alpha);
    }

    void color_to_hsl(color_t color, float32_t *hue, float32_t *saturation, float32_t *lightness)
    {
        float32_t degrees = 0.0f;
        float32_t value_saturation = 0.0f;
        float32_t value = 0.0f;
        color_to_hsv(color, &degrees, &value_saturation, &value);
        float32_t light = value * (1.0f - value_saturation * 0.5f);
        if (hue)
        {
            *hue = degrees;
        }
        if (saturation)
        {
            // 0 at both ends of the lightness range: black and white have no saturation to speak
            // of, and dividing by a zero span there would be a NaN in a field.
            float32_t span = minimum(light, 1.0f - light);
            *saturation = span > 0.0f ? (value - light) / span : 0.0f;
        }
        if (lightness)
        {
            *lightness = light;
        }
    }

    // ---- color spaces ------------------------------------------------------------------------

    static float32_t _channel_to_linear(float32_t value)
    {
        return value <= 0.04045f ? value / 12.92f : powf((value + 0.055f) / 1.055f, 2.4f);
    }

    static float32_t _channel_from_linear(float32_t value)
    {
        return value <= 0.0031308f ? value * 12.92f : 1.055f * powf(value, 1.0f / 2.4f) - 0.055f;
    }

    color_t color_to_linear(color_t color)
    {
        return {_channel_to_linear(color.r), _channel_to_linear(color.g), _channel_to_linear(color.b), color.a};
    }

    color_t color_from_linear(color_t color)
    {
        return {_channel_from_linear(color.r), _channel_from_linear(color.g), _channel_from_linear(color.b), color.a};
    }

    // Ottosson's OKLab: linear sRGB into the cone responses (LMS), a cube root for the eye's
    // compression, and the matrix that makes the three axes lightness and two opponent colors.
    // In float64 throughout, then rounded once: the way back cancels coefficients of 4 and 3.3
    // against each other, and in float32 that noise, magnified by the sRGB curve's slope near a
    // dark channel, missed a round trip by 1.4e-5. The cube root is cbrt and not pow(x, 1/3): a
    // color out of gamut has a negative response, and its root has to be negative, not NaN.
    static float64_t _channel_to_linear64(float64_t value)
    {
        return value <= 0.04045 ? value / 12.92 : pow((value + 0.055) / 1.055, 2.4);
    }

    static float64_t _channel_from_linear64(float64_t value)
    {
        return value <= 0.0031308 ? value * 12.92 : 1.055 * pow(value, 1.0 / 2.4) - 0.055;
    }

    color_t color_to_oklab(color_t color)
    {
        float64_t red = _channel_to_linear64(color.r);
        float64_t green = _channel_to_linear64(color.g);
        float64_t blue = _channel_to_linear64(color.b);
        float64_t long_cone = cbrt(0.4122214708 * red + 0.5363325363 * green + 0.0514459929 * blue);
        float64_t medium_cone = cbrt(0.2119034982 * red + 0.6806995451 * green + 0.1073969566 * blue);
        float64_t short_cone = cbrt(0.0883024619 * red + 0.2817188376 * green + 0.6299787005 * blue);
        return {(float32_t)(0.2104542553 * long_cone + 0.7936177850 * medium_cone - 0.0040720468 * short_cone),
                (float32_t)(1.9779984951 * long_cone - 2.4285922050 * medium_cone + 0.4505937099 * short_cone),
                (float32_t)(0.0259040371 * long_cone + 0.7827717662 * medium_cone - 0.8086757660 * short_cone), color.a};
    }

    color_t color_from_oklab(color_t color)
    {
        float64_t long_cone = (float64_t)color.r + 0.3963377774 * color.g + 0.2158037573 * color.b;
        float64_t medium_cone = (float64_t)color.r - 0.1055613458 * color.g - 0.0638541728 * color.b;
        float64_t short_cone = (float64_t)color.r - 0.0894841775 * color.g - 1.2914855480 * color.b;
        long_cone = long_cone * long_cone * long_cone;
        medium_cone = medium_cone * medium_cone * medium_cone;
        short_cone = short_cone * short_cone * short_cone;
        return {(float32_t)_channel_from_linear64(4.0767416621 * long_cone - 3.3077115913 * medium_cone + 0.2309699292 * short_cone),
                (float32_t)_channel_from_linear64(-1.2684380046 * long_cone + 2.6097574011 * medium_cone - 0.3413193965 * short_cone),
                (float32_t)_channel_from_linear64(-0.0041960863 * long_cone - 0.7034186147 * medium_cone + 1.7076147010 * short_cone), color.a};
    }

    // The premultiplied blend of two colors already in the space it is done in. With w the
    // second color's share of the premultiplied mixture, a1 u / lerp(a0, a1, u), the color is
    // the straight colors interpolated by w: (a0 (1 - u) c0 + a1 u c1) / alpha, rearranged. That
    // form and not the textbook lerp-then-divide, because it is exact where it can be checked: at
    // equal alphas w *is* u - the plain lerp every two-color gradient has always been drawn with,
    // bit for bit - and two colors that differ only in alpha give that color, lerp(c, c, w) being
    // c, where dividing a premultiplied lerp by its alpha lands an ulp away and moves an 8-bit pixel.
    // A blended alpha of 0 has no color: transparent black, never 0 / 0.
    static color_t _blend_premultiplied(color_t first, color_t second, float32_t amount)
    {
        float32_t alpha = interpolate(first.a, second.a, amount);
        float32_t weight = amount;
        if (first.a != second.a)
        {
            if (!(alpha > 0.0f))
            {
                return {};
            }
            weight = second.a * amount / alpha;
        }
        else if (!(alpha > 0.0f))
        {
            return {};
        }
        return {interpolate(first.r, second.r, weight), interpolate(first.g, second.g, weight), interpolate(first.b, second.b, weight), alpha};
    }

    color_t color_interpolate(color_t first, color_t second, float32_t amount, color_space_t space)
    {
        switch (space)
        {
        case color_space_t::linear:
        {
            return color_from_linear(_blend_premultiplied(color_to_linear(first), color_to_linear(second), amount));
        }
        case color_space_t::oklab:
        {
            return color_from_oklab(_blend_premultiplied(color_to_oklab(first), color_to_oklab(second), amount));
        }
        case color_space_t::srgb:
        {
            break;
        }
        }
        return _blend_premultiplied(first, second, amount);
    }

    // ---- gradients ----------------------------------------------------------------------------

    gradient_t gradient_two(color_t from, color_t to, color_space_t space)
    {
        gradient_t gradient = {};
        gradient.space = space;
        gradient.stop_count = 2;
        gradient.stops[0] = {0.0f, from, 0.5f};
        gradient.stops[1] = {1.0f, to, 0.5f};
        return gradient;
    }

    // The run at t with no spread: padded to its end stops, exact at every stop, and between two
    // stops the blend through the hint. What gradient_evaluate is after the spread, and what a stop
    // inserted at a position takes its color from - a position of 1 is the last stop's color and
    // never the first's, which `repeat` would make it.
    static color_t _gradient_run(const gradient_t &gradient, float32_t t)
    {
        uint32_t count = minimum(gradient.stop_count, GRADIENT_MAXIMUM_STOPS);
        if (count == 0)
        {
            return {};
        }
        const gradient_stop_t *stops = gradient.stops;
        if (count == 1 || !(t > stops[0].position))
        {
            return stops[0].color;
        }
        if (!(t < stops[count - 1].position))
        {
            return stops[count - 1].color;
        }
        uint32_t segment = 0;
        while (segment + 2 < count && !(t < stops[segment + 1].position))
        {
            segment++;
        }
        const gradient_stop_t &near = stops[segment];
        const gradient_stop_t &far = stops[segment + 1];
        float32_t span = far.position - near.position;
        if (!(span > 0.0f))
        {
            return far.color; // two stops at one position are a hard edge, and t is past it
        }
        float32_t amount = (t - near.position) / span;
        // The CSS color hint. {} reads as 0.5, which is the plain lerp and is taken without the
        // pow, so a run with no hints is exactly the interpolate of its two stops.
        float32_t hint = near.midpoint > 0.0f ? near.midpoint : 0.5f;
        if (hint != 0.5f)
        {
            amount = hint >= 1.0f ? (amount >= 1.0f ? 1.0f : 0.0f) : powf(amount, logf(0.5f) / logf(hint));
        }
        if (!(amount > 0.0f))
        {
            return near.color;
        }
        if (!(amount < 1.0f))
        {
            return far.color;
        }
        return color_interpolate(near.color, far.color, amount, gradient.space);
    }

    color_t gradient_evaluate(const gradient_t &gradient, float32_t t)
    {
        if (!isfinite(t))
        {
            t = 0.0f;
        }
        switch (gradient.spread)
        {
        case gradient_spread_t::repeat:
        {
            t = t - floorf(t);
            break;
        }
        case gradient_spread_t::reflect:
        {
            t = fabsf(t);
            t = t - 2.0f * floorf(t * 0.5f);
            t = t > 1.0f ? 2.0f - t : t;
            break;
        }
        case gradient_spread_t::pad:
        {
            break;
        }
        }
        return _gradient_run(gradient, t);
    }

    uint32_t gradient_add_stop(gradient_t *gradient, const gradient_stop_t &stop)
    {
        if (!gradient || gradient->stop_count >= GRADIENT_MAXIMUM_STOPS || !isfinite(stop.position))
        {
            return GRADIENT_MAXIMUM_STOPS;
        }
        gradient_stop_t added = stop;
        added.position = clamp(added.position, 0.0f, 1.0f);
        uint32_t at = gradient->stop_count;
        while (at > 0 && gradient->stops[at - 1].position > added.position)
        {
            gradient->stops[at] = gradient->stops[at - 1];
            at--;
        }
        gradient->stops[at] = added;
        gradient->stop_count++;
        return at;
    }

    void gradient_remove_stop(gradient_t *gradient, uint32_t index)
    {
        if (!gradient || index >= gradient->stop_count || gradient->stop_count > GRADIENT_MAXIMUM_STOPS)
        {
            return;
        }
        for (uint32_t at = index; at + 1 < gradient->stop_count; at++)
        {
            gradient->stops[at] = gradient->stops[at + 1];
        }
        gradient->stop_count--;
        gradient->stops[gradient->stop_count] = {}; // an unused slot is zero, so two equal runs compare equal
    }

    uint32_t gradient_insert_stop(gradient_t *gradient, float32_t position)
    {
        if (!gradient || !isfinite(position))
        {
            return GRADIENT_MAXIMUM_STOPS;
        }
        position = clamp(position, 0.0f, 1.0f);
        return gradient_add_stop(gradient, {position, _gradient_run(*gradient, position), 0.5f});
    }

    void gradient_reverse(gradient_t *gradient)
    {
        if (!gradient || gradient->stop_count > GRADIENT_MAXIMUM_STOPS)
        {
            return;
        }
        uint32_t count = gradient->stop_count;
        gradient_stop_t reversed[GRADIENT_MAXIMUM_STOPS] = {};
        for (uint32_t index = 0; index < count; index++)
        {
            const gradient_stop_t &source = gradient->stops[count - 1 - index];
            reversed[index].position = 1.0f - source.position;
            reversed[index].color = source.color;
            // A hint belongs to the segment after its stop. Read backwards, the segment after the
            // new stop `index` is the one that used to come before the old stop, and the halfway
            // point is the same place measured from the other end.
            if (index + 1 < count)
            {
                float32_t hint = gradient->stops[count - 2 - index].midpoint;
                reversed[index].midpoint = 1.0f - (hint > 0.0f ? hint : 0.5f);
            }
        }
        memcpy(gradient->stops, reversed, sizeof(reversed));
    }

    void gradient_distribute(gradient_t *gradient)
    {
        if (!gradient || gradient->stop_count > GRADIENT_MAXIMUM_STOPS)
        {
            return;
        }
        uint32_t count = gradient->stop_count;
        for (uint32_t index = 0; index < count; index++)
        {
            gradient->stops[index].position = count > 1 ? (float32_t)index / (float32_t)(count - 1) : 0.0f;
        }
    }

    float32_t gradient_position(gradient_kind_t kind, vector2_t start, vector2_t end, vector2_t point)
    {
        vector2_t axis = {end.x - start.x, end.y - start.y};
        vector2_t offset = {point.x - start.x, point.y - start.y};
        float32_t length_squared = axis.x * axis.x + axis.y * axis.y;
        if (!(length_squared > 0.0f))
        {
            return 1.0f;
        }
        switch (kind)
        {
        case gradient_kind_t::radial:
        {
            return sqrtf((offset.x * offset.x + offset.y * offset.y) / length_squared);
        }
        case gradient_kind_t::angular:
        {
            // The turn from the zero direction to the point, clockwise on screen (y grows down),
            // as a fraction of a whole turn: 0 on the zero direction, and 0 at the centre itself.
            float32_t turn = atan2f(axis.x * offset.y - axis.y * offset.x, axis.x * offset.x + axis.y * offset.y) * (1.0f / 6.2831853f);
            return turn < 0.0f ? turn + 1.0f : turn;
        }
        case gradient_kind_t::linear:
        {
            break;
        }
        }
        return (offset.x * axis.x + offset.y * axis.y) / length_squared;
    }

    bool string_from(const char *text, size_t length, string_t *out, uint32_t maximum)
    {
        uint32_t held = maximum < STRING_MAXIMUM_LENGTH ? maximum : STRING_MAXIMUM_LENGTH;
        if (length > held)
        {
            set_error("string_from: a text of %zu byte(s) was refused: past the %u a string_t is let hold", length, held);
            return false;
        }
        *out = {text, text ? (uint32_t)length : 0u};
        return true;
    }

    bool string_to_comment(const char *text, size_t length, char before, char *out, size_t capacity)
    {
        if (!out || capacity <= length) // less than `length` bytes and a terminator, asked without the sum
        {
            return false;
        }
        char previous = before;
        for (size_t index = 0; index < length; index++)
        {
            uint8_t byte = (uint8_t)text[index];
            char written = byte < 0x20 || byte == 0x7f || byte == '\\' ? '?' : (char)byte;
            if (written == '?' && previous == '?')
            {
                written = '_';
            }
            out[index] = written;
            previous = written;
        }
        out[length] = 0;
        return true;
    }

    char *string_duplicate(allocator_t *allocator, const char *c_string)
    {
        if (!c_string)
        {
            c_string = "";
        }
        size_t length = strlen(c_string);
        char *out = (char *)allocate(allocator, length + 1, 1);
        if (out)
        {
            memcpy(out, c_string, length + 1); // refused, null and nothing written
        }
        return out;
    }

    char *string_format_variadic(allocator_t *allocator, const char *format, va_list arguments)
    {
        va_list copy;
        va_copy(copy, arguments);
        int length = vsnprintf(nullptr, 0, format, copy);
        va_end(copy);
        if (length < 0)
        {
            length = 0;
        }
        char *out = (char *)allocate(allocator, (size_t)length + 1, 1);
        if (out)
        {
            vsnprintf(out, (size_t)length + 1, format, arguments); // refused, null and nothing written
        }
        return out;
    }

    char *string_format(allocator_t *allocator, const char *format, ...)
    {
        va_list arguments;
        va_start(arguments, format);
        char *out = string_format_variadic(allocator, format, arguments);
        va_end(arguments);
        return out;
    }

    // ============================================================================
    // hashing
    // ============================================================================

} // namespace pyco
