// date_time.cpp - the civil calendar: the arithmetic, the week rules, and the text both ways.

#include "internal.h"

namespace pyco
{
    // ---- civil date and time ---------------------------------------------------------------
    //
    // The arithmetic is Howard Hinnant's days-from-civil / civil-from-days pair: exact for
    // every proleptic Gregorian year a signed 32-bit year can name, branch-free, and with no
    // table to get out of step with the leap rule. mktime / localtime are never called - they
    // read the process locale and the TZ database, which is the same reason numbers never go
    // through strtod. The OS is asked for exactly two things, both in date_time_now below.

    // Days since 1970-01-01 for a civil date, shifting the year so that March is month 0 and
    // the leap day lands at the end of the 400-year era where it costs no special case.
    static int64_t _days_from_civil(int32_t year, uint32_t month, uint32_t day)
    {
        int64_t y = (int64_t)year - (month <= 2 ? 1 : 0);
        int64_t era = (y >= 0 ? y : y - 399) / 400;
        int64_t year_of_era = y - era * 400;                                                              // 0..399
        int64_t day_of_year = (153 * ((int64_t)month + (month > 2 ? -3 : 9)) + 2) / 5 + (int64_t)day - 1; // 0..365, March-based
        int64_t day_of_era = year_of_era * 365 + year_of_era / 4 - year_of_era / 100 + day_of_year;       // 0..146096
        return era * 146097 + day_of_era - 719468;                                                        // 719468 = days from 0000-03-01 to 1970-01-01
    }

    // The year is answered in 64 bits: a day count a caller shifted may name a year past what `int32_t` holds, which the
    // caller asks before it narrows (A2).
    static void _civil_from_days(int64_t days, int64_t *year, uint32_t *month, uint32_t *day)
    {
        days += 719468;
        int64_t era = (days >= 0 ? days : days - 146096) / 146097;
        int64_t day_of_era = days - era * 146097;                                                                // 0..146096
        int64_t year_of_era = (day_of_era - day_of_era / 1460 + day_of_era / 36524 - day_of_era / 146096) / 365; // 0..399
        int64_t y = year_of_era + era * 400;
        int64_t day_of_year = day_of_era - (365 * year_of_era + year_of_era / 4 - year_of_era / 100); // 0..365
        int64_t month_prime = (5 * day_of_year + 2) / 153;                                            // 0..11, March-based
        *day = (uint32_t)(day_of_year - (153 * month_prime + 2) / 5 + 1);
        *month = (uint32_t)(month_prime + (month_prime < 10 ? 3 : -9));
        *year = y + (*month <= 2 ? 1 : 0);
    }

    // A civil date's year, narrowed where it fits: a date whose year `int32_t` cannot name is no date_time_t.
    static bool _year_fits(int64_t year) { return year >= INT32_MIN && year <= INT32_MAX; }

    bool is_leap_year(int32_t year)
    {
        return (year % 4 == 0 && year % 100 != 0) || year % 400 == 0;
    }

    uint32_t days_in_month(int32_t year, uint32_t month)
    {
        static const uint8_t LENGTHS[12] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
        if (month < 1 || month > 12)
        {
            return 0;
        }
        return month == 2 && is_leap_year(year) ? 29u : LENGTHS[month - 1];
    }

    bool date_time_valid(date_time_t value)
    {
        return value.month >= 1 && value.month <= 12 && value.day >= 1 && value.day <= days_in_month(value.year, value.month) &&
               value.hour <= 23 && value.minute <= 59 && value.second <= 59 && value.nanosecond <= 999999999u;
    }

    weekday_t day_of_week(date_time_t value)
    {
        if (!date_time_valid(value))
        {
            return weekday_t::sunday;
        }
        int64_t days = _days_from_civil(value.year, value.month, value.day);
        // 1970-01-01 was a Thursday, and the modulo has to stay positive for dates before it.
        return (weekday_t)(uint32_t)(((days + 4) % 7 + 7) % 7);
    }

    uint32_t day_of_year(date_time_t value)
    {
        if (!date_time_valid(value))
        {
            return 0;
        }
        return (uint32_t)(_days_from_civil(value.year, value.month, value.day) - _days_from_civil(value.year, 1, 1)) + 1;
    }

    uint32_t iso_week_of_year(date_time_t value, int32_t *iso_year)
    {
        if (iso_year)
        {
            *iso_year = 0;
        }
        if (!date_time_valid(value))
        {
            return 0;
        }
        // The Thursday of this date's week decides both the week number and the year it
        // belongs to - that is the whole of ISO 8601's rule, and it is why the first days of
        // January can come out as week 52 or 53 of the year before.
        int64_t days = _days_from_civil(value.year, value.month, value.day);
        int64_t weekday_monday_first = ((days + 3) % 7 + 7) % 7; // 0 = Monday
        int64_t thursday = days - weekday_monday_first + 3;
        int64_t thursday_year = 0;
        uint32_t thursday_month = 0, thursday_day = 0;
        _civil_from_days(thursday, &thursday_year, &thursday_month, &thursday_day);
        if (!_year_fits(thursday_year))
        {
            return 0; // the last days of int32_t's last year are in a week of a year it cannot name: no week, as for no date
        }
        if (iso_year)
        {
            *iso_year = (int32_t)thursday_year;
        }
        return (uint32_t)((thursday - _days_from_civil((int32_t)thursday_year, 1, 1)) / 7) + 1;
    }

    int32_t date_time_compare(date_time_t first, date_time_t second)
    {
        bool first_valid = date_time_valid(first);
        bool second_valid = date_time_valid(second);
        if (!first_valid || !second_valid)
        {
            // An unset date sorts before every real one, so a list holding some sorts without
            // the caller special-casing them.
            return first_valid == second_valid ? 0 : (first_valid ? 1 : -1);
        }
        int64_t first_parts[7] = {first.year, first.month, first.day, first.hour, first.minute, first.second, first.nanosecond};
        int64_t second_parts[7] = {second.year, second.month, second.day, second.hour, second.minute, second.second, second.nanosecond};
        for (uint32_t index = 0; index < 7; index++)
        {
            if (first_parts[index] != second_parts[index])
            {
                return first_parts[index] < second_parts[index] ? -1 : 1;
            }
        }
        return 0;
    }

    bool date_time_same_day(date_time_t first, date_time_t second)
    {
        return date_time_valid(first) && date_time_valid(second) && first.year == second.year && first.month == second.month && first.day == second.day;
    }

    // **An instant is what int64 nanoseconds since 1970 hold** (A2): 1677-09-21T00:12:43.145224192 to
    // 2262-04-11T23:47:16.854775807. Every step to it or along it is asked before it is taken: a signed overflow is
    // undefined, and in practice a wrapped instant is another date answered as this one.
    static constexpr int64_t NANOSECONDS_PER_SECOND_64 = 1000000000ll;

    // A valid value's seconds since 1970. They always fit: a day count of any int32 year times 86 400 is under 2^57.
    static int64_t _seconds_of(date_time_t value)
    {
        return _days_from_civil(value.year, value.month, value.day) * 86400 + value.hour * 3600 + value.minute * 60 + value.second;
    }

    // Whole seconds and a fraction of one (0..999 999 999) as an instant, false where int64 nanoseconds cannot hold it.
    // Before 1970 with a fraction, a second is borrowed first: the lowest instant's whole seconds times a billion lie
    // below INT64_MIN before its fraction is added back, and the instant itself does not.
    static bool _instant_of(int64_t seconds, uint32_t fraction, int64_t *instant)
    {
        int64_t part = (int64_t)fraction;
        if (seconds < 0 && part > 0)
        {
            seconds += 1;
            part -= NANOSECONDS_PER_SECOND_64;
        }
        int64_t whole = 0;
        return multiply_checked(seconds, NANOSECONDS_PER_SECOND_64, &whole) && add_checked(whole, part, instant);
    }

    bool date_time_to_epoch(date_time_t value, int64_t *nanoseconds)
    {
        if (!nanoseconds || !date_time_valid(value))
        {
            return false;
        }
        int64_t instant = 0;
        if (!_instant_of(_seconds_of(value), value.nanosecond, &instant))
        {
            return false; // past what int64 nanoseconds hold: no instant, the out value as it was
        }
        *nanoseconds = instant;
        return true;
    }

    bool date_time_from_epoch(int64_t nanoseconds, date_time_t *value)
    {
        if (!value)
        {
            return false;
        }
        // Floor division, not truncation: before the epoch, -1 ns is the last nanosecond of
        // 1969, and truncating toward zero would put it in 1970 with a negative remainder.
        int64_t seconds = nanoseconds / 1000000000ll;
        int64_t remainder = nanoseconds % 1000000000ll;
        if (remainder < 0)
        {
            seconds -= 1;
            remainder += 1000000000ll;
        }
        int64_t days = seconds / 86400;
        int64_t time_of_day = seconds % 86400;
        if (time_of_day < 0)
        {
            days -= 1;
            time_of_day += 86400;
        }
        date_time_t result = {};
        int64_t year = 0;
        uint32_t month = 0, day = 0;
        _civil_from_days(days, &year, &month, &day); // every int64 instant's year is within 1677..2262
        result.year = (int32_t)year;
        result.month = (uint8_t)month;
        result.day = (uint8_t)day;
        result.hour = (uint8_t)(time_of_day / 3600);
        result.minute = (uint8_t)(time_of_day % 3600 / 60);
        result.second = (uint8_t)(time_of_day % 60);
        result.nanosecond = (uint32_t)remainder;
        *value = result;
        return true;
    }

    date_time_t date_time_add_days(date_time_t value, int32_t days)
    {
        if (!date_time_valid(value))
        {
            return value;
        }
        date_time_t result = value;
        int64_t year = 0;
        uint32_t month = 0, day = 0;
        _civil_from_days(_days_from_civil(value.year, value.month, value.day) + days, &year, &month, &day);
        if (!_year_fits(year))
        {
            return value; // a year past int32_t's: as invalid input is answered, the value as it was
        }
        result.year = (int32_t)year;
        result.month = (uint8_t)month;
        result.day = (uint8_t)day;
        return result;
    }

    // Months in 64 bits, so a count of years times twelve is never an int32_t's overflow (A2).
    static date_time_t _add_months(date_time_t value, int64_t months)
    {
        if (!date_time_valid(value))
        {
            return value;
        }
        int64_t total = (int64_t)value.year * 12 + (int64_t)value.month - 1 + months; // both terms under 2^37: no overflow
        int64_t year = total >= 0 ? total / 12 : (total - 11) / 12;                   // floor, so the month stays 0..11 before year 0
        if (!_year_fits(year))
        {
            return value; // a year past int32_t's: the value as it was
        }
        date_time_t result = value;
        result.year = (int32_t)year;
        result.month = (uint8_t)(total - year * 12 + 1);
        // The day clamps rather than overflowing: 31 January plus a month is the last day of
        // February. A version that carried into March would walk the date every time a
        // month-stepping header passed a short month.
        result.day = (uint8_t)minimum((uint32_t)value.day, days_in_month(result.year, result.month));
        return result;
    }

    date_time_t date_time_add_months(date_time_t value, int32_t months) { return _add_months(value, months); }

    date_time_t date_time_add_years(date_time_t value, int32_t years)
    {
        return _add_months(value, (int64_t)years * 12); // 29 February plus a year clamps to the 28th, by the same rule
    }

    date_time_t date_time_add_seconds(date_time_t value, int64_t seconds)
    {
        // the step is taken in seconds, where every int32 year's fit: in nanoseconds a step of more than 292 years would
        // overflow on its way to an instant it lands on
        int64_t moved = 0;
        int64_t instant = 0;
        if (!date_time_valid(value) || !add_checked(_seconds_of(value), seconds, &moved) || !_instant_of(moved, value.nanosecond, &instant))
        {
            return value; // no date to move, or none an instant names past it: the value as it was
        }
        date_time_t result = value;
        date_time_from_epoch(instant, &result);
        return result;
    }

    int64_t date_time_days_between(date_time_t first, date_time_t second)
    {
        if (!date_time_valid(first) || !date_time_valid(second))
        {
            return 0;
        }
        return _days_from_civil(second.year, second.month, second.day) - _days_from_civil(first.year, first.month, first.day);
    }

    // The two things only the OS knows. SDL's own civil conversion is used for the local one
    // because the timezone rules are the platform's; everything else above is pyco base's.
    date_time_t date_time_now()
    {
        SDL_Time ticks = 0;
        date_time_t result = {};
        if (!SDL_GetCurrentTime(&ticks))
        {
            return result;
        }
        date_time_from_epoch((int64_t)ticks, &result); // SDL_Time is already nanoseconds since the Unix epoch
        return result;
    }

    date_time_t date_time_now_local()
    {
        SDL_Time ticks = 0;
        SDL_DateTime local = {};
        date_time_t result = {};
        if (!SDL_GetCurrentTime(&ticks) || !SDL_TimeToDateTime(ticks, &local, true))
        {
            return result;
        }
        result.year = local.year;
        result.month = (uint8_t)local.month;
        result.day = (uint8_t)local.day;
        result.hour = (uint8_t)local.hour;
        result.minute = (uint8_t)local.minute;
        result.second = (uint8_t)minimum(local.second, 59); // SDL allows 60 for a leap second; a civil calendar does not
        result.nanosecond = (uint32_t)local.nanosecond;
        return result;
    }

    int32_t date_time_local_offset()
    {
        SDL_Time ticks = 0;
        SDL_DateTime local = {};
        if (!SDL_GetCurrentTime(&ticks) || !SDL_TimeToDateTime(ticks, &local, true))
        {
            return 0;
        }
        return local.utc_offset;
    }

    date_time_t date_time_today()
    {
        date_time_t result = date_time_now_local();
        result.hour = 0;
        result.minute = 0;
        result.second = 0;
        result.nanosecond = 0;
        return result;
    }

    const date_time_names_t *date_time_names_english()
    {
        static const date_time_names_t NAMES = {
            {"January", "February", "March", "April", "May", "June", "July", "August", "September", "October", "November", "December"},
            {"Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"},
            {"Sunday", "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday"},
            {"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"},
            {"S", "M", "T", "W", "T", "F", "S"},
            "AM",
            "PM"};
        return &NAMES;
    }

    // The pattern walk both directions share: how many of the same letter are in a row is
    // what distinguishes MM from MMMM, so the run length is counted once here.
    static uint32_t _pattern_run(const char *format, char letter)
    {
        uint32_t run = 0;
        while (format[run] == letter)
        {
            run++;
        }
        return run;
    }

    static bool _pattern_letter(char character)
    {
        return (character >= 'A' && character <= 'Z') || (character >= 'a' && character <= 'z');
    }

    // A fixed-width unsigned integer, always in the C locale by construction (digits only).
    static uint32_t _append_number(char *out, size_t capacity, uint32_t *length, int64_t value, uint32_t width)
    {
        char digits[24];
        uint32_t count = 0;
        uint64_t magnitude = value < 0 ? (uint64_t)(-value) : (uint64_t)value;
        do
        {
            digits[count++] = (char)('0' + (magnitude % 10));
            magnitude /= 10;
        } while (magnitude != 0 && count < PYCO_COUNT_OF(digits));
        while (count < width && count < PYCO_COUNT_OF(digits))
        {
            digits[count++] = '0';
        }
        if (value < 0 && count < PYCO_COUNT_OF(digits))
        {
            digits[count++] = '-';
        }
        for (uint32_t index = count; index > 0; index--)
        {
            if (*length + 1 < capacity)
            {
                out[(*length)++] = digits[index - 1];
            }
        }
        return count;
    }

    static void _append_text(char *out, size_t capacity, uint32_t *length, const char *text)
    {
        for (uint32_t index = 0; text && text[index] != 0; index++)
        {
            if (*length + 1 < capacity)
            {
                out[(*length)++] = text[index];
            }
        }
    }

    uint32_t date_time_to_string(char *buffer, size_t size, date_time_t value, const char *format, const date_time_names_t *names)
    {
        if (!buffer || size == 0)
        {
            return 0;
        }
        buffer[0] = 0;
        if (!format)
        {
            return 0;
        }
        const date_time_names_t *english = date_time_names_english();
        uint32_t length = 0;
        uint32_t month_index = value.month >= 1 && value.month <= 12 ? (uint32_t)value.month - 1u : 0u;
        uint32_t weekday_index = (uint32_t)day_of_week(value);
        uint32_t hour12 = value.hour % 12 == 0 ? 12u : (uint32_t)(value.hour % 12);
        for (const char *cursor = format; *cursor != 0;)
        {
            if (*cursor == '\'')
            {
                // A quoted literal, so a pattern can carry letters of its own: 'T' is a T, and
                // '' inside one is a single quote.
                cursor++;
                if (*cursor == '\'')
                {
                    if (length + 1 < size)
                    {
                        buffer[length++] = '\'';
                    }
                    cursor++;
                    continue;
                }
                while (*cursor != 0 && *cursor != '\'')
                {
                    if (length + 1 < size)
                    {
                        buffer[length++] = *cursor;
                    }
                    cursor++;
                }
                cursor += *cursor == '\'' ? 1 : 0;
                continue;
            }
            if (!_pattern_letter(*cursor))
            {
                if (length + 1 < size)
                {
                    buffer[length++] = *cursor;
                }
                cursor++;
                continue;
            }
            char letter = *cursor;
            uint32_t run = _pattern_run(cursor, letter);
            cursor += run;
            switch (letter)
            {
            case 'Y':
                _append_number(buffer, size, &length, run == 2 ? ((int64_t)value.year % 100 + 100) % 100 : value.year, run);
                break;
            case 'M':
                if (run >= 4)
                {
                    _append_text(buffer, size, &length, names && names->months[month_index] ? names->months[month_index] : english->months[month_index]);
                }
                else if (run == 3)
                {
                    _append_text(buffer, size, &length,
                                 names && names->months_short[month_index] ? names->months_short[month_index] : english->months_short[month_index]);
                }
                else
                {
                    _append_number(buffer, size, &length, value.month, run);
                }
                break;
            case 'D':
                _append_number(buffer, size, &length, value.day, run);
                break;
            case 'd':
                if (run >= 4)
                {
                    _append_text(buffer, size, &length,
                                 names && names->weekdays[weekday_index] ? names->weekdays[weekday_index] : english->weekdays[weekday_index]);
                }
                else if (run == 3)
                {
                    _append_text(buffer, size, &length,
                                 names && names->weekdays_short[weekday_index] ? names->weekdays_short[weekday_index] : english->weekdays_short[weekday_index]);
                }
                else
                {
                    _append_text(buffer, size, &length,
                                 names && names->weekdays_narrow[weekday_index] ? names->weekdays_narrow[weekday_index] : english->weekdays_narrow[weekday_index]);
                }
                break;
            case 'H':
                _append_number(buffer, size, &length, value.hour, run);
                break;
            case 'h':
                _append_number(buffer, size, &length, hour12, run);
                break;
            case 'm':
                _append_number(buffer, size, &length, value.minute, run);
                break;
            case 's':
                _append_number(buffer, size, &length, value.second, run);
                break;
            case 'f':
                _append_number(buffer, size, &length, (int64_t)(value.nanosecond / 1000000u), run);
                break;
            case 'A':
            case 'a':
            {
                const char *marker = value.hour < 12 ? (names && names->am ? names->am : english->am) : (names && names->pm ? names->pm : english->pm);
                char lowered[8] = {};
                if (letter == 'a')
                {
                    for (uint32_t index = 0; index < PYCO_COUNT_OF(lowered) - 1 && marker[index] != 0; index++)
                    {
                        lowered[index] = marker[index] >= 'A' && marker[index] <= 'Z' ? (char)(marker[index] - 'A' + 'a') : marker[index];
                    }
                    marker = lowered;
                }
                _append_text(buffer, size, &length, marker);
                break;
            }
            default:
                for (uint32_t index = 0; index < run; index++)
                {
                    if (length + 1 < size)
                    {
                        buffer[length++] = letter; // an unknown letter is copied through, not swallowed
                    }
                }
                break;
            }
        }
        buffer[length] = 0;
        return length;
    }

    // Up to `width` digits, tolerant of one where the pattern asks for two: a person typing a
    // date types "5/9/26" as readily as "05/09/2026", and a pattern is a shape, not a ruler.
    // Up to `width` digits, refused as soon as the magnitude would pass `maximum`: judged before the
    // multiply, so no run of digits overflows, whatever a format's width - `f`'s is the format's own - and leading
    // zeros, which never pass it, still read.
    static bool _read_number(const char **cursor, uint32_t width, int64_t maximum, int64_t *value)
    {
        const char *text = *cursor;
        bool negative = width > 2 && *text == '-';
        text += negative ? 1 : 0;
        int64_t result = 0;
        uint32_t digits = 0;
        while (digits < width && text[digits] >= '0' && text[digits] <= '9')
        {
            int64_t digit = text[digits] - '0';
            if (result > (maximum - digit) / 10)
            {
                return false;
            }
            result = result * 10 + digit;
            digits++;
        }
        if (digits == 0)
        {
            return false;
        }
        *cursor = text + digits;
        *value = negative ? -result : result;
        return true;
    }

    static bool _read_name(const char **cursor, const char *const *candidates, const char *const *fallback, uint32_t count, uint32_t *index)
    {
        // Longest first, so "June" is not read as "Jun" with an "e" left over.
        uint32_t best = count;
        size_t best_length = 0;
        for (uint32_t candidate = 0; candidate < count; candidate++)
        {
            const char *name = candidates && candidates[candidate] ? candidates[candidate] : fallback[candidate];
            size_t length = strlen(name);
            if (length > best_length && SDL_strncasecmp(*cursor, name, length) == 0)
            {
                best = candidate;
                best_length = length;
            }
        }
        if (best == count)
        {
            return false;
        }
        *cursor += best_length;
        *index = best;
        return true;
    }

    bool date_time_from_string(const char *text, const char *format, date_time_t *value, const date_time_names_t *names)
    {
        if (!text || !format || !value)
        {
            return false;
        }
        const date_time_names_t *english = date_time_names_english();
        date_time_t result = {};
        result.month = 1;
        result.day = 1;
        bool has_year = false, has_hour12 = false, is_afternoon = false;
        uint32_t hour12 = 12;
        const char *cursor = text;
        for (const char *pattern = format; *pattern != 0;)
        {
            if (*pattern == '\'')
            {
                pattern++;
                if (*pattern == '\'')
                {
                    if (*cursor != '\'')
                    {
                        return false;
                    }
                    cursor++;
                    pattern++;
                    continue;
                }
                while (*pattern != 0 && *pattern != '\'')
                {
                    if (*cursor != *pattern)
                    {
                        return false;
                    }
                    cursor++;
                    pattern++;
                }
                pattern += *pattern == '\'' ? 1 : 0;
                continue;
            }
            if (!_pattern_letter(*pattern))
            {
                // A separator in the pattern must be there in the text, but runs of space
                // match any amount of space: pasted dates are not always spaced to the letter.
                if (*pattern == ' ')
                {
                    while (*cursor == ' ' || *cursor == '\t')
                    {
                        cursor++;
                    }
                    pattern++;
                    continue;
                }
                if (*cursor != *pattern)
                {
                    return false;
                }
                cursor++;
                pattern++;
                continue;
            }
            char letter = *pattern;
            uint32_t run = _pattern_run(pattern, letter);
            pattern += run;
            int64_t number = 0;
            switch (letter)
            {
            case 'Y':
                if (!_read_number(&cursor, run == 2 ? 2 : 6, run == 2 ? 99 : 999999, &number))
                {
                    return false;
                }
                // A two-digit year is 1970..2069, the window every two-digit field has used
                // since the last time this mattered.
                result.year = run == 2 ? (int32_t)(number >= 70 ? 1900 + number : 2000 + number) : (int32_t)number;
                has_year = true;
                break;
            case 'M':
            {
                uint32_t month_index = 0;
                if (run >= 3)
                {
                    const char *const *supplied = names ? (run >= 4 ? names->months : names->months_short) : nullptr;
                    const char *const *table = run >= 4 ? english->months : english->months_short;
                    if (!_read_name(&cursor, supplied, table, 12, &month_index))
                    {
                        return false;
                    }
                    result.month = (uint8_t)(month_index + 1);
                }
                else
                {
                    if (!_read_number(&cursor, 2, 99, &number))
                    {
                        return false;
                    }
                    result.month = (uint8_t)number;
                }
                break;
            }
            case 'D':
                if (!_read_number(&cursor, 2, 99, &number))
                {
                    return false;
                }
                result.day = (uint8_t)number;
                break;
            case 'd':
            {
                // The weekday is redundant with the date, so it is matched and dropped.
                uint32_t weekday_index = 0;
                const char *const *table = run >= 4 ? english->weekdays : (run == 3 ? english->weekdays_short : english->weekdays_narrow);
                const char *const *supplied = nullptr;
                if (names)
                {
                    supplied = run >= 4 ? names->weekdays : (run == 3 ? names->weekdays_short : names->weekdays_narrow);
                }
                if (!_read_name(&cursor, supplied, table, 7, &weekday_index))
                {
                    return false;
                }
                break;
            }
            case 'H':
                if (!_read_number(&cursor, 2, 99, &number))
                {
                    return false;
                }
                result.hour = (uint8_t)number;
                break;
            case 'h':
                if (!_read_number(&cursor, 2, 99, &number))
                {
                    return false;
                }
                hour12 = (uint32_t)number;
                has_hour12 = true;
                break;
            case 'm':
                if (!_read_number(&cursor, 2, 99, &number))
                {
                    return false;
                }
                result.minute = (uint8_t)number;
                break;
            case 's':
                if (!_read_number(&cursor, 2, 99, &number))
                {
                    return false;
                }
                result.second = (uint8_t)number;
                break;
            case 'f':
                // Milliseconds, as the writer gives them, padded to the run's width: past 999 no fraction of a second
                // ("ffff" with "9999" once wrapped the product below).
                if (!_read_number(&cursor, run, 999, &number))
                {
                    return false;
                }
                result.nanosecond = (uint32_t)number * 1000000u;
                break;
            case 'A':
            case 'a':
            {
                const char *morning = names && names->am ? names->am : english->am;
                const char *afternoon = names && names->pm ? names->pm : english->pm;
                if (SDL_strncasecmp(cursor, afternoon, strlen(afternoon)) == 0)
                {
                    is_afternoon = true;
                    cursor += strlen(afternoon);
                }
                else if (SDL_strncasecmp(cursor, morning, strlen(morning)) == 0)
                {
                    cursor += strlen(morning);
                }
                else
                {
                    return false;
                }
                break;
            }
            default:
                return false; // an unknown letter cannot be matched against anything
            }
        }
        while (*cursor == ' ' || *cursor == '\t')
        {
            cursor++;
        }
        if (*cursor != 0 || !has_year)
        {
            return false; // trailing junk, or a pattern that never named a year
        }
        if (has_hour12)
        {
            result.hour = (uint8_t)((hour12 % 12) + (is_afternoon ? 12u : 0u));
        }
        if (!date_time_valid(result))
        {
            return false;
        }
        *value = result;
        return true;
    }

} // namespace pyco
