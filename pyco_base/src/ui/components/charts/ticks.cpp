// pyco_base/src/ui/components/charts/ticks.cpp - choosing an axis's ticks.
//
// A ladder is chosen for the **points available**, not for the domain, so an axis 80 points wide
// and one 800 points wide over the same values get different rungs and neither is crowded.
//
// The value ladder's multipliers are 1, 2, 2.5 and 5. The 2.5 is not decoration: a range of 0..300
// reads far better in 50s than in 20s or 100s, and every ladder that leaves it out labels such a
// range 0 / 100 / 200 / 300 where four ticks were wanted and seven would have fitted.
//
// The time ladder is the reason this is pyco base's and not every app's. Above a second its rungs
// are **calendar** steps: a month is not 30 days, a year is not 365, and a day is not 86 400
// seconds wherever the offset changes. So a month rung steps through date_time_add_months (which
// clamps the day, 31 Jan + 1 month being the end of February), a week rung starts on the ISO
// week's Monday, and a day rung steps civil days - never by adding a fixed span of nanoseconds to
// the previous tick, which drifts an hour twice a year and then keeps drifting. date_time_t is a
// civil calendar with exact arithmetic that never reads the process locale, which is what a chart
// built on strftime cannot say.
//
// The label is chosen with the rung and is **contextual**: the first tick of a larger unit carries
// that unit's name and is `major`, so a day rung inside one month labels "12" and names the month
// where it changes. That is what makes a time axis readable without a second row of labels.

#include "../internal.h"
#include <math.h>
#include <stdio.h>
#include <string.h>

namespace pyco
{
    namespace ui
    {
        constexpr int64_t NANOSECONDS_PER_MILLISECOND = 1000000ll;
        constexpr int64_t NANOSECONDS_PER_SECOND = 1000000000ll;
        constexpr int64_t NANOSECONDS_PER_MINUTE = 60ll * NANOSECONDS_PER_SECOND;
        constexpr int64_t NANOSECONDS_PER_HOUR = 60ll * NANOSECONDS_PER_MINUTE;
        constexpr int64_t NANOSECONDS_PER_DAY = 24ll * NANOSECONDS_PER_HOUR;

        // ---- number text --------------------------------------------------------------------

        uint32_t scale_label_decimals(float64_t step)
        {
            // From the **step**, never from the value: an axis whose labels have different widths
            // reads as noise, so a 0.25 step gives 0.00 / 0.25 / 0.50 and not 0 / 0.25 / 0.5.
            float64_t magnitude = fabs(step);
            if (magnitude <= 0.0)
            {
                return 0;
            }
            // Multiply until the step is a whole number - **not** until it reaches 1, which is a
            // different question and the one that answered 0.25 with a single place.
            //
            // The cap is CHART_MAXIMUM_DECIMALS and it is load-bearing: this answers about a
            // *ladder step*, which is a round number by construction, and a caller that hands it an
            // arbitrary value (a domain's span over four, say) would otherwise walk to the limit,
            // because 26.6478... is never whole however far it is multiplied. Twelve decimals is
            // never a useful axis label, so the cap turns a caller's mistake into a readable answer
            // instead of an unreadable one - the colorbar made exactly that mistake.
            uint32_t decimals = 0;
            while (decimals < CHART_MAXIMUM_DECIMALS && fabs(magnitude - floor(magnitude + 0.5)) > 1.0e-9 * (magnitude > 1.0 ? magnitude : 1.0))
            {
                magnitude *= 10.0;
                decimals++;
            }
            return decimals;
        }

        static const char *SI_SUFFIXES[] = {"", "k", "M", "G", "T", "P"};

        // How many times `si` folds a value by a thousand: once for k, twice for M.
        static uint32_t _si_folds(float64_t value)
        {
            float64_t magnitude = fabs(value);
            uint32_t folds = 0;
            while (magnitude >= 1000.0 && folds + 1 < PYCO_COUNT_OF(SI_SUFFIXES))
            {
                magnitude /= 1000.0;
                folds++;
            }
            return folds;
        }

        uint32_t scale_fold_decimals(float64_t step, float64_t value) { return scale_label_decimals(step / pow(1000.0, (float64_t)_si_folds(value))); }

        uint32_t scale_format_value(char *buffer, size_t size, float64_t value, uint32_t decimals, bool si)
        {
            if (!buffer || size == 0)
            {
                return 0;
            }
            uint32_t folds = si ? _si_folds(value) : 0;
            if (folds)
            {
                // `decimals` is the folded number's places. It was one place below ten and none above,
                // whatever was asked: a 2 500 step wrote 12 500 as "13k", and an axis's own `decimals`
                // reached no folded label at all.
                uint32_t written = float64_to_string(buffer, size, value / pow(1000.0, (float64_t)folds), decimals);
                size_t suffix_length = strlen(SI_SUFFIXES[folds]);
                if ((size_t)written + suffix_length + 1 <= size)
                {
                    memcpy(buffer + written, SI_SUFFIXES[folds], suffix_length + 1);
                    written += (uint32_t)suffix_length;
                }
                return written;
            }
            // A zero has no sign: "-0" is a value nobody wants on an axis, and it is what a small
            // negative value rounds to - a heatmap's cell of -0.3 said "-0" - as well as what -0.0 is.
            // Asked of the text written, since whether -0.5 rounds to 0 or to -1 is the rounding's.
            uint32_t written = float64_to_string(buffer, size, value, decimals);
            bool negative_zero = written > 1 && buffer[0] == '-';
            for (uint32_t index = 1; negative_zero && index < written; index++)
            {
                negative_zero = buffer[index] == '0' || buffer[index] == '.';
            }
            if (negative_zero)
            {
                memmove(buffer, buffer + 1, written); // the terminator comes along
                written--;
            }
            return written;
        }

        uint32_t _scale_format_exact(char *buffer, size_t size, float64_t value, uint32_t decimals, bool si)
        {
            uint32_t folds = si ? _si_folds(value) : 0;
            if (!folds || !buffer || size == 0)
            {
                return scale_format_value(buffer, size, value, decimals, false);
            }
            // the unfolded precision with the point moved three places a fold, and the zeros the move
            // brought in dropped - the point too, when nothing is left after it
            uint32_t written = float64_to_string(buffer, size, value / pow(1000.0, (float64_t)folds), decimals + 3 * folds);
            uint32_t dropped = 0;
            while (dropped < 3 * folds && written > 0 && buffer[written - 1] == '0')
            {
                written--;
                dropped++;
            }
            if (written > 0 && buffer[written - 1] == '.')
            {
                written--;
            }
            buffer[written] = 0;
            size_t suffix_length = strlen(SI_SUFFIXES[folds]);
            if ((size_t)written + suffix_length + 1 <= size)
            {
                memcpy(buffer + written, SI_SUFFIXES[folds], suffix_length + 1);
                written += (uint32_t)suffix_length;
            }
            return written;
        }

        static const char *_copy_label(allocator_t *scratch, const char *text)
        {
            size_t length = strlen(text) + 1;
            char *copy = allocate_array<char>(scratch, length);
            if (copy)
            {
                memcpy(copy, text, length);
            }
            return copy;
        }

        // ---- the value ladder ---------------------------------------------------------------

        // The smallest rung m * 10^n, m drawn from 1, 2, 2.5, 5, whose spacing in points is at
        // least `minimum_spacing`.
        static float64_t _value_step(float64_t span, float32_t range_span, float32_t minimum_spacing)
        {
            if (span <= 0.0 || range_span <= 0.0f)
            {
                return 1.0;
            }
            float64_t wanted = span * (float64_t)minimum_spacing / (float64_t)range_span;
            if (wanted <= 0.0)
            {
                return 1.0;
            }
            float64_t decade = pow(10.0, floor(::log10(wanted)));
            static const float64_t MULTIPLIERS[] = {1.0, 2.0, 2.5, 5.0, 10.0};
            for (uint32_t index = 0; index < PYCO_COUNT_OF(MULTIPLIERS); index++)
            {
                float64_t step = MULTIPLIERS[index] * decade;
                if (step >= wanted - wanted * 1.0e-9)
                {
                    return step;
                }
            }
            return 10.0 * decade;
        }

        // How a rung subdivides: 1 and 5 by five, 2 and 2.5 by four, so a minor is a round number
        // too rather than a third of something.
        static uint32_t _minor_count(float64_t step)
        {
            float64_t decade = pow(10.0, floor(::log10(fabs(step)) + 1.0e-9));
            float64_t multiplier = fabs(step) / decade;
            if (fabs(multiplier - 2.0) < 0.01 || fabs(multiplier - 2.5) < 0.01)
            {
                return 4;
            }
            return 5;
        }

        static uint32_t _linear_ticks(const scale_t &scale, tick_t *out, uint32_t capacity, const tick_options_t &options, allocator_t *scratch)
        {
            float64_t low = scale.domain_minimum < scale.domain_maximum ? scale.domain_minimum : scale.domain_maximum;
            float64_t high = scale.domain_minimum < scale.domain_maximum ? scale.domain_maximum : scale.domain_minimum;
            float32_t range_span = fabsf(scale.range_maximum - scale.range_minimum);
            float32_t spacing = options.minimum_spacing > 0.0f ? options.minimum_spacing : CHART_TICK_SPACING;
            if (options.target)
            {
                spacing = range_span / (float32_t)(options.target ? options.target : 1);
            }
            float64_t step = _value_step(high - low, range_span, spacing);
            uint32_t decimals = scale_label_decimals(step);
            uint32_t minors = options.minor_per_major ? options.minor_per_major : _minor_count(step);
            float64_t minor_step = minors > 1 ? step / (float64_t)minors : step;

            uint32_t written = 0;
            float64_t first = ceil(low / minor_step - 1.0e-9) * minor_step;
            char text[64];
            for (float64_t value = first; value <= high + fabs(minor_step) * 1.0e-9 && written < capacity; value += minor_step)
            {
                // the accumulated sum drifts; snapping to the nearest multiple keeps 0.30000000004 off an axis
                float64_t snapped = floor(value / minor_step + 0.5) * minor_step;
                bool major = fabs(snapped / step - floor(snapped / step + 0.5)) < 1.0e-6;
                tick_t tick = {};
                tick.value = fabs(snapped) < fabs(step) * 1.0e-9 ? 0.0 : snapped;
                tick.position = scale_project(scale, tick.value);
                tick.major = major || minors <= 1;
                if (tick.major)
                {
                    // folded, the places are the step's in the label's own unit: a 2 500 step is 2.5k,
                    // so every k label has one place, and the labels below a thousand the step's own
                    uint32_t places = options.si ? scale_fold_decimals(step, tick.value) : decimals;
                    scale_format_value(text, sizeof(text), tick.value, places, options.si);
                    tick.label = _copy_label(scratch, text);
                }
                out[written++] = tick;
            }
            return written;
        }

        // ---- the log ladder -----------------------------------------------------------------
        // Majors are the powers of the base; minors are the 2..9 multiples inside each decade,
        // dropped from the top down when they would crowd - which is what keeps a log axis
        // readable at the bottom of a decade, where its ticks are furthest apart.

        uint32_t _chart_log_ticks(const scale_t &scale, tick_t *out, uint32_t capacity, const tick_options_t &options, allocator_t *scratch, uint64_t *steps)
        {
            float64_t base = scale.base > 1.0 ? scale.base : 10.0;
            float64_t low = scale.domain_minimum < scale.domain_maximum ? scale.domain_minimum : scale.domain_maximum;
            float64_t high = scale.domain_minimum < scale.domain_maximum ? scale.domain_maximum : scale.domain_minimum;
            // the powers through the pixel boundary: the domain is above 0 (`scale_valid`), but a base a hair
            // above 1 over a wide one asks past 2^31 powers - held at 2^30 a side, so `power++` never overflows; a log that is
            // no number is no ticks
            int64_t power_first = 0;
            int64_t power_last = 0;
            if (!float_to_integer(floor(::log(low) / ::log(base) - 1.0e-9), -((int64_t)1 << 30), (int64_t)1 << 30, &power_first) ||
                !float_to_integer(ceil(::log(high) / ::log(base) + 1.0e-9), -((int64_t)1 << 30), (int64_t)1 << 30, &power_last))
            {
                return 0;
            }
            int32_t first_power = (int32_t)power_first;
            int32_t last_power = (int32_t)power_last;
            float32_t range_span = fabsf(scale.range_maximum - scale.range_minimum);
            float32_t decade_points = (float32_t)((float64_t)range_span / (::log(high / low) / ::log(base)));
            float32_t spacing = options.minimum_spacing > 0.0f ? options.minimum_spacing : CHART_TICK_SPACING;
            // how many of 2..9 a decade has room for; 0 leaves only the powers
            // held to 2^30, so `minor_limit + 1` below never wraps to 0 and drops every minor
            int64_t minors_held = 0; // a NaN: no minors
            uint32_t minor_limit = decade_points > 0.0f && float_to_integer((float64_t)(decade_points / (spacing * 2.0f)), 0, 1 << 30, &minors_held) ? (uint32_t)minors_held : 0;
            // the base's multipliers, held to [1, 2^30]: a base past it has more multipliers than any decade shows (one in
            // (1, 2) has the power alone, as its truncation always gave)
            int64_t multipliers_held = 1; // base is a number above 1 here: `scale.base > 1.0` or 10
            float_to_integer(base, 1, 1 << 30, &multipliers_held);
            uint32_t multipliers = (uint32_t)multipliers_held;
            char text[64];
            uint32_t written = 0;
            uint64_t taken = 0;
            float64_t lowest = low - low * 1.0e-9;
            float64_t highest = high + high * 1.0e-9;
            for (int32_t power = first_power; power <= last_power && written < capacity; power++)
            {
                float64_t decade = pow(base, (float64_t)power);
                // **Every step writes or ends its power**: a power's values ascend with the multiplier, so
                // it begins one before the first multiplier that can reach `lowest` - one, as the quotient's rounding may
                // put the first a multiplier early, and the multipliers lie within 2^30, far inside a double's 2^53 - and
                // ends at the first value past `highest`, or the first minor past `minor_limit + 1`: nothing after either
                // is written. The ticks are the ones the whole walk wrote. A decade that underflowed to 0 takes one step, at
                // the last multiplier; one that overflowed begins at 1 and ends there.
                int64_t reaching = 1;
                float_to_integer(ceil(lowest / decade), 1, (int64_t)multipliers + 1, &reaching);
                uint32_t first_multiplier = reaching > 1 ? (uint32_t)reaching - 1 : 1;
                for (uint32_t multiplier = first_multiplier; multiplier <= multipliers && written < capacity; multiplier++)
                {
                    taken++;
                    float64_t value = decade * (float64_t)multiplier;
                    if (value < lowest)
                    {
                        continue; // the one before the first that can be in range
                    }
                    if (value > highest)
                    {
                        break;
                    }
                    bool major = multiplier == 1;
                    if (!major && (minor_limit == 0 || multiplier > minor_limit + 1))
                    {
                        break;
                    }
                    tick_t tick = {};
                    tick.value = value;
                    tick.position = scale_project(scale, value);
                    tick.major = major;
                    if (major)
                    {
                        scale_format_value(text, sizeof(text), value, value < 1.0 ? scale_label_decimals(value) : 0, options.si);
                        tick.label = _copy_label(scratch, text);
                    }
                    out[written++] = tick;
                }
            }
            if (steps)
            {
                *steps = taken;
            }
            return written;
        }

        // ---- the band ladder ----------------------------------------------------------------
        // Every band is a tick. When they do not fit they are thinned by a stride that keeps the
        // first and the last - never by dropping from one end, which reads as data missing.

        static uint32_t _band_ticks(const scale_t &scale, tick_t *out, uint32_t capacity, const tick_options_t &options, allocator_t *scratch)
        {
            PYCO_UNUSED(options);
            PYCO_UNUSED(scratch);
            if (scale.count == 0)
            {
                return 0;
            }
            float32_t range_span = fabsf(scale.range_maximum - scale.range_minimum);
            float32_t spacing = options.minimum_spacing > 0.0f ? options.minimum_spacing : CHART_TICK_SPACING;
            int64_t room_held = 0; // a span that is no number has no room
            uint32_t room = spacing > 0.0f ? (float_to_integer((float64_t)(range_span / spacing), 0, UINT32_MAX, &room_held) ? (uint32_t)room_held : 0) : scale.count;
            uint32_t stride = 1;
            if (room > 0 && scale.count > room)
            {
                stride = (scale.count + room - 1) / room;
            }
            uint32_t written = 0;
            for (uint32_t index = 0; index < scale.count && written < capacity; index++)
            {
                uint32_t last = scale.count - 1;
                bool keep = index % stride == 0 || index == last;
                if (!keep)
                {
                    continue;
                }
                // The last band is kept whatever the stride, and it takes the place of the band
                // kept before it when the two are closer than the stride: seven names at a stride
                // of four kept 0, 4 and 6, and the names at 4 and 6 ran into each other - the very
                // collision the stride was chosen to prevent.
                if (index == last && last % stride != 0 && written > 1 && last - out[written - 1].band < stride)
                {
                    written--;
                }
                float32_t width = 0.0f;
                tick_t tick = {};
                tick.band = index;
                tick.value = (float64_t)index;
                tick.position = scale_band_position(scale, index, &width) + width * 0.5f; // a band's tick is its middle
                tick.major = true;
                out[written++] = tick; // the label is the caller's: a band's name is data, not a number
            }
            return written;
        }

        // ---- the time ladder ----------------------------------------------------------------

        enum class _rung_unit_t : uint32_t
        {
            millisecond = 0,
            second,
            minute,
            hour,
            day,
            week,
            month,
            year,
        };

        struct _rung_t
        {
            _rung_unit_t unit;
            int32_t count;
            int64_t approximate; // nanoseconds, for picking the rung by spacing alone
            const char *format;
            const char *boundary_format; // the first tick of a larger unit: null = the same
        };

        // 1 2 5 10 20 50 100 200 500 ms | 1 2 5 10 15 30 s | 1 2 5 10 15 30 min
        // 1 2 3 6 12 h | 1 2 d | 1 w | 1 3 6 month | 1 2 5 10 20 50 100 year
        static const _rung_t TIME_RUNGS[] = {
            {_rung_unit_t::millisecond, 1, NANOSECONDS_PER_MILLISECOND, "ss.fff", nullptr},
            {_rung_unit_t::millisecond, 2, 2 * NANOSECONDS_PER_MILLISECOND, "ss.fff", nullptr},
            {_rung_unit_t::millisecond, 5, 5 * NANOSECONDS_PER_MILLISECOND, "ss.fff", nullptr},
            {_rung_unit_t::millisecond, 10, 10 * NANOSECONDS_PER_MILLISECOND, "ss.fff", nullptr},
            {_rung_unit_t::millisecond, 20, 20 * NANOSECONDS_PER_MILLISECOND, "ss.fff", nullptr},
            {_rung_unit_t::millisecond, 50, 50 * NANOSECONDS_PER_MILLISECOND, "ss.fff", nullptr},
            {_rung_unit_t::millisecond, 100, 100 * NANOSECONDS_PER_MILLISECOND, "ss.fff", nullptr},
            {_rung_unit_t::millisecond, 200, 200 * NANOSECONDS_PER_MILLISECOND, "ss.fff", nullptr},
            {_rung_unit_t::millisecond, 500, 500 * NANOSECONDS_PER_MILLISECOND, "ss.fff", nullptr},
            {_rung_unit_t::second, 1, NANOSECONDS_PER_SECOND, "HH:mm:ss", nullptr},
            {_rung_unit_t::second, 2, 2 * NANOSECONDS_PER_SECOND, "HH:mm:ss", nullptr},
            {_rung_unit_t::second, 5, 5 * NANOSECONDS_PER_SECOND, "HH:mm:ss", nullptr},
            {_rung_unit_t::second, 10, 10 * NANOSECONDS_PER_SECOND, "HH:mm:ss", nullptr},
            {_rung_unit_t::second, 15, 15 * NANOSECONDS_PER_SECOND, "HH:mm:ss", nullptr},
            {_rung_unit_t::second, 30, 30 * NANOSECONDS_PER_SECOND, "HH:mm:ss", nullptr},
            {_rung_unit_t::minute, 1, NANOSECONDS_PER_MINUTE, "HH:mm", nullptr},
            {_rung_unit_t::minute, 2, 2 * NANOSECONDS_PER_MINUTE, "HH:mm", nullptr},
            {_rung_unit_t::minute, 5, 5 * NANOSECONDS_PER_MINUTE, "HH:mm", nullptr},
            {_rung_unit_t::minute, 10, 10 * NANOSECONDS_PER_MINUTE, "HH:mm", nullptr},
            {_rung_unit_t::minute, 15, 15 * NANOSECONDS_PER_MINUTE, "HH:mm", nullptr},
            {_rung_unit_t::minute, 30, 30 * NANOSECONDS_PER_MINUTE, "HH:mm", nullptr},
            {_rung_unit_t::hour, 1, NANOSECONDS_PER_HOUR, "HH:mm", "MMM D"},
            {_rung_unit_t::hour, 2, 2 * NANOSECONDS_PER_HOUR, "HH:mm", "MMM D"},
            {_rung_unit_t::hour, 3, 3 * NANOSECONDS_PER_HOUR, "HH:mm", "MMM D"},
            {_rung_unit_t::hour, 6, 6 * NANOSECONDS_PER_HOUR, "HH:mm", "MMM D"},
            {_rung_unit_t::hour, 12, 12 * NANOSECONDS_PER_HOUR, "HH:mm", "MMM D"},
            {_rung_unit_t::day, 1, NANOSECONDS_PER_DAY, "D", "MMM D"},
            {_rung_unit_t::day, 2, 2 * NANOSECONDS_PER_DAY, "D", "MMM D"},
            {_rung_unit_t::week, 1, 7 * NANOSECONDS_PER_DAY, "MMM D", "MMM D"},
            {_rung_unit_t::month, 1, 30 * NANOSECONDS_PER_DAY, "MMM", "MMM YYYY"},
            {_rung_unit_t::month, 3, 91 * NANOSECONDS_PER_DAY, "MMM", "MMM YYYY"},
            {_rung_unit_t::month, 6, 182 * NANOSECONDS_PER_DAY, "MMM", "MMM YYYY"},
            {_rung_unit_t::year, 1, 365 * NANOSECONDS_PER_DAY, "YYYY", nullptr},
            {_rung_unit_t::year, 2, 730 * NANOSECONDS_PER_DAY, "YYYY", nullptr},
            {_rung_unit_t::year, 5, 1826 * NANOSECONDS_PER_DAY, "YYYY", nullptr},
            {_rung_unit_t::year, 10, 3652 * NANOSECONDS_PER_DAY, "YYYY", nullptr},
            {_rung_unit_t::year, 20, 7305 * NANOSECONDS_PER_DAY, "YYYY", nullptr},
            {_rung_unit_t::year, 50, 18262 * NANOSECONDS_PER_DAY, "YYYY", nullptr},
            {_rung_unit_t::year, 100, 36524 * NANOSECONDS_PER_DAY, "YYYY", nullptr},
        };

        // The labels are written in the scale's own offset, carried on the scale so that a golden
        // page pins it and never reads the machine's.
        // **An instant and its civil time, both ways, asked** (A2): an instant is what int64
        // nanoseconds hold, and the scale's offset moves it - near either end of that range the moved one is not an
        // instant, and a tick there is not drawn rather than wrapped to another century.
        static bool _civil_of(const scale_t &scale, int64_t nanoseconds, date_time_t *value)
        {
            int64_t local = 0;
            return add_checked(nanoseconds, (int64_t)scale.time_offset * NANOSECONDS_PER_SECOND, &local) && date_time_from_epoch(local, value);
        }

        static bool _epoch_of(const scale_t &scale, date_time_t value, int64_t *nanoseconds)
        {
            int64_t local = 0;
            return date_time_to_epoch(value, &local) && add_checked(local, -(int64_t)scale.time_offset * NANOSECONDS_PER_SECOND, nanoseconds);
        }

        // The first tick at or after `from`, on the rung's own boundary. Everything above a second
        // goes through the civil calendar: there is no fixed number of nanoseconds in a month, and
        // a day is not 86 400 seconds wherever the offset changes.
        // False where the first tick is not an instant (A2): there is no tick.
        static bool _rung_first(const scale_t &scale, const _rung_t &rung, int64_t from, int64_t *first)
        {
            if (rung.unit == _rung_unit_t::millisecond)
            {
                int64_t step = (int64_t)rung.count * NANOSECONDS_PER_MILLISECOND;
                int64_t snapped = (from / step) * step;
                if (snapped >= from)
                {
                    *first = snapped;
                    return true;
                }
                return add_checked(snapped, step, first);
            }
            date_time_t civil = {};
            if (!_civil_of(scale, from, &civil))
            {
                return false;
            }
            date_time_t floored = civil;
            floored.nanosecond = 0;
            switch (rung.unit)
            {
            case _rung_unit_t::second:
            {
                floored.second = (uint32_t)(((int32_t)floored.second / rung.count) * rung.count);
                break;
            }
            case _rung_unit_t::minute:
            {
                floored.second = 0;
                floored.minute = (uint32_t)(((int32_t)floored.minute / rung.count) * rung.count);
                break;
            }
            case _rung_unit_t::hour:
            {
                floored.second = 0;
                floored.minute = 0;
                floored.hour = (uint32_t)(((int32_t)floored.hour / rung.count) * rung.count);
                break;
            }
            case _rung_unit_t::day:
            {
                floored.second = 0;
                floored.minute = 0;
                floored.hour = 0;
                break;
            }
            case _rung_unit_t::week:
            {
                floored.second = 0;
                floored.minute = 0;
                floored.hour = 0;
                // back to the ISO week's Monday: weekday_t is Sunday-first
                int32_t weekday = (int32_t)day_of_week(floored);
                int32_t back = weekday == 0 ? 6 : weekday - 1;
                floored = date_time_add_days(floored, -back);
                break;
            }
            case _rung_unit_t::month:
            {
                floored.second = 0;
                floored.minute = 0;
                floored.hour = 0;
                floored.day = 1;
                floored.month = (uint32_t)((((int32_t)floored.month - 1) / rung.count) * rung.count + 1);
                break;
            }
            case _rung_unit_t::year:
            {
                floored.second = 0;
                floored.minute = 0;
                floored.hour = 0;
                floored.day = 1;
                floored.month = 1;
                // a negative year must floor downwards, not towards zero
                int32_t year = floored.year;
                int32_t remainder = year % rung.count;
                floored.year = year - (remainder < 0 ? remainder + rung.count : remainder);
                break;
            }
            default:
            {
                break;
            }
            }
            return _epoch_of(scale, floored, first); // at or before `from`: stepped forward by the caller until it is inside
        }

        // The tick after `nanoseconds`, or false where it is not an instant - past either end of what int64 nanoseconds
        // hold, or its civil time under the offset: the walk ends there as it ends at the scale's own,
        // where it once wrapped to a tick centuries away.
        static bool _rung_next(const scale_t &scale, const _rung_t &rung, int64_t nanoseconds, int64_t *next)
        {
            if (rung.unit == _rung_unit_t::millisecond)
            {
                return add_checked(nanoseconds, (int64_t)rung.count * NANOSECONDS_PER_MILLISECOND, next);
            }
            date_time_t civil = {};
            if (!_civil_of(scale, nanoseconds, &civil))
            {
                return false;
            }
            date_time_t moved = civil;
            switch (rung.unit)
            {
            case _rung_unit_t::second:
                moved = date_time_add_seconds(civil, rung.count);
                break;
            case _rung_unit_t::minute:
                moved = date_time_add_seconds(civil, (int64_t)rung.count * 60);
                break;
            case _rung_unit_t::hour:
                moved = date_time_add_seconds(civil, (int64_t)rung.count * 3600);
                break;
            case _rung_unit_t::day:
                moved = date_time_add_days(civil, rung.count);
                break;
            case _rung_unit_t::week:
                moved = date_time_add_days(civil, 7 * rung.count);
                break;
            case _rung_unit_t::month:
                moved = date_time_add_months(civil, rung.count);
                break;
            case _rung_unit_t::year:
                moved = date_time_add_years(civil, rung.count);
                break;
            default:
                return add_checked(nanoseconds, rung.approximate, next);
            }
            // a step the calendar could not take answers the value as it was: no tick after it
            return date_time_compare(moved, civil) != 0 && _epoch_of(scale, moved, next);
        }

        // A tick is `major` when it begins a unit larger than its rung's, which is what lets a day
        // rung label "12" and name the month only where it changes.
        static bool _rung_boundary(const _rung_t &rung, const date_time_t &civil)
        {
            switch (rung.unit)
            {
            case _rung_unit_t::millisecond:
                return civil.nanosecond == 0;
            case _rung_unit_t::second:
                return civil.second == 0;
            case _rung_unit_t::minute:
                return civil.minute == 0;
            case _rung_unit_t::hour:
                return civil.hour == 0;
            case _rung_unit_t::day:
            case _rung_unit_t::week:
                return civil.day == 1;
            case _rung_unit_t::month:
                return civil.month == 1;
            case _rung_unit_t::year:
                return true;
            }
            return false;
        }

        static const _rung_t &_pick_rung(int64_t span, float32_t range_span, float32_t spacing)
        {
            if (range_span <= 0.0f || spacing <= 0.0f)
            {
                return TIME_RUNGS[PYCO_COUNT_OF(TIME_RUNGS) - 1];
            }
            // the smallest rung whose ticks would be at least `spacing` apart
            float64_t wanted = (float64_t)span * (float64_t)spacing / (float64_t)range_span;
            for (uint32_t index = 0; index < PYCO_COUNT_OF(TIME_RUNGS); index++)
            {
                if ((float64_t)TIME_RUNGS[index].approximate >= wanted)
                {
                    return TIME_RUNGS[index];
                }
            }
            return TIME_RUNGS[PYCO_COUNT_OF(TIME_RUNGS) - 1];
        }

        static uint32_t _time_ticks(const scale_t &scale, tick_t *out, uint32_t capacity, const tick_options_t &options, allocator_t *scratch)
        {
            int64_t low = scale.time_minimum < scale.time_maximum ? scale.time_minimum : scale.time_maximum;
            int64_t high = scale.time_minimum < scale.time_maximum ? scale.time_maximum : scale.time_minimum;
            float32_t range_span = fabsf(scale.range_maximum - scale.range_minimum);
            float32_t spacing = options.minimum_spacing > 0.0f ? options.minimum_spacing : CHART_TICK_SPACING * 1.6f; // a date label is wider than a number
            if (options.target)
            {
                spacing = range_span / (float32_t)options.target;
            }
            const _rung_t &rung = _pick_rung(high - low, range_span, spacing);
            const date_time_names_t *names = options.names ? options.names : date_time_names_english();
            char text[64];
            uint32_t written = 0;
            int64_t at = 0;
            if (!_rung_first(scale, rung, low, &at))
            {
                return 0;
            }
            while (at < low)
            {
                if (!_rung_next(scale, rung, at, &at))
                {
                    return 0; // no instant inside: no ticks
                }
            }
            date_time_t civil = {};
            while (at <= high && written < capacity && _civil_of(scale, at, &civil))
            {
                tick_t tick = {};
                tick.nanoseconds = at;
                tick.value = (float64_t)at;
                tick.position = scale_project_time(scale, at);
                tick.major = true; // every time tick is labelled; `boundary` chooses which label
                bool boundary = rung.boundary_format && _rung_boundary(rung, civil);
                const char *format = options.format ? options.format : (boundary ? rung.boundary_format : rung.format);
                date_time_to_string(text, sizeof(text), civil, format, names);
                tick.label = _copy_label(scratch, text);
                out[written++] = tick;
                int64_t next = 0;
                if (!_rung_next(scale, rung, at, &next) || next <= at)
                {
                    break; // past the last instant, or a rung that cannot advance, which would spin
                }
                at = next;
            }
            return written;
        }

        // ---- the door -----------------------------------------------------------------------

        uint32_t scale_ticks(const scale_t &scale, tick_t *out, uint32_t capacity, const tick_options_t &options, allocator_t *scratch)
        {
            if (!out || capacity == 0 || !scale_valid(scale))
            {
                return 0;
            }
            if (capacity > CHART_MAXIMUM_TICKS)
            {
                capacity = CHART_MAXIMUM_TICKS;
            }
            uint32_t written = 0;
            switch (scale.kind)
            {
            case scale_kind_t::linear:
                written = _linear_ticks(scale, out, capacity, options, scratch);
                break;
            case scale_kind_t::logarithmic:
                written = _chart_log_ticks(scale, out, capacity, options, scratch, nullptr);
                break;
            case scale_kind_t::time:
                written = _time_ticks(scale, out, capacity, options, scratch);
                break;
            case scale_kind_t::band:
                written = _band_ticks(scale, out, capacity, options, scratch);
                break;
            }
            if (options.include_ends && written + 2 <= capacity && scale.kind != scale_kind_t::band)
            {
                // the ends, whatever the ladder said, for an axis that must show its extremes
                for (uint32_t end = 0; end < 2; end++)
                {
                    tick_t tick = {};
                    tick.major = true;
                    if (scale.kind == scale_kind_t::time)
                    {
                        tick.nanoseconds = end ? scale.time_maximum : scale.time_minimum;
                        tick.value = (float64_t)tick.nanoseconds;
                        tick.position = scale_project_time(scale, tick.nanoseconds);
                    }
                    else
                    {
                        tick.value = end ? scale.domain_maximum : scale.domain_minimum;
                        tick.position = scale_project(scale, tick.value);
                    }
                    out[written++] = tick;
                }
            }
            return written;
        }
    } // namespace ui
} // namespace pyco
