// pyco_base/src/ui/components/charts/scales.cpp - a scale is a pair of functions.
//
// Value to position and position back, for the four kinds of axis a chart has, plus the tick
// ladders. Context-free arithmetic: no builder, no state, nothing drawn, so a tool with no ui at
// all can format an axis with it and every case here is checked headlessly.
//
// The inverse is written beside the projection and tested as a round trip, because every
// interactive feature of a chart is on that side - the crosshair's read-out, the nearest-sample
// pick, a box zoom's new domain, a brush's range, a drag of an axis. A scale that could project
// and not invert would make a picture rather than a control.
//
// Two things here are pyco base's rather than arithmetic anyone would write. A time domain is
// **int64 nanoseconds throughout** - a modern epoch is about 1.8e18 and a float64 carries 9.0e15
// of integer resolution, so putting it in a double loses the low eight bits before anything is
// drawn. And the time ladder above a second steps the **calendar**: a month is not 30 days, a year
// is not 365, and a day is not 86 400 seconds wherever the offset changes, so a month rung goes
// through date_time_add_months (which clamps the day) and a day rung through date_time_add_days,
// never by adding a fixed number of nanoseconds to the previous tick.

#include "../internal.h"
#include <math.h>
#include <string.h>

namespace pyco
{
    namespace ui
    {
        constexpr float64_t SCALE_EPSILON = 1.0e-12;

        // ---- construction ------------------------------------------------------------------

        scale_t scale_linear(float64_t minimum, float64_t maximum, float32_t range_minimum, float32_t range_maximum)
        {
            scale_t scale = {};
            scale.kind = scale_kind_t::linear;
            scale.domain_minimum = minimum;
            scale.domain_maximum = maximum;
            scale.range_minimum = range_minimum;
            scale.range_maximum = range_maximum;
            return scale;
        }

        scale_t scale_logarithmic(float64_t minimum, float64_t maximum, float32_t range_minimum, float32_t range_maximum, float64_t base)
        {
            scale_t scale = scale_linear(minimum, maximum, range_minimum, range_maximum);
            scale.kind = scale_kind_t::logarithmic;
            scale.base = base > 1.0 ? base : 10.0;
            return scale;
        }

        scale_t scale_time(int64_t minimum, int64_t maximum, float32_t range_minimum, float32_t range_maximum, int32_t utc_offset_seconds)
        {
            scale_t scale = {};
            scale.kind = scale_kind_t::time;
            scale.time_minimum = minimum;
            scale.time_maximum = maximum;
            scale.time_offset = utc_offset_seconds;
            scale.range_minimum = range_minimum;
            scale.range_maximum = range_maximum;
            return scale;
        }

        scale_t scale_band(uint32_t count, float32_t range_minimum, float32_t range_maximum)
        {
            scale_t scale = {};
            scale.kind = scale_kind_t::band;
            scale.count = count;
            scale.range_minimum = range_minimum;
            scale.range_maximum = range_maximum;
            return scale;
        }

        static float64_t _band_padding(const scale_t &scale) { return scale.band_padding > 0.0f ? (float64_t)scale.band_padding : 0.1; }
        static float64_t _band_outer(const scale_t &scale) { return scale.band_outer > 0.0f ? (float64_t)scale.band_outer : 0.05; }
        static float64_t _log_base(const scale_t &scale) { return scale.base > 1.0 ? scale.base : 10.0; }

        bool scale_valid(const scale_t &scale)
        {
            if (fabsf(scale.range_maximum - scale.range_minimum) < 1.0e-6f)
            {
                return false;
            }
            switch (scale.kind)
            {
            case scale_kind_t::linear:
            {
                return scale.domain_maximum - scale.domain_minimum > SCALE_EPSILON || scale.domain_minimum - scale.domain_maximum > SCALE_EPSILON;
            }
            case scale_kind_t::logarithmic:
            {
                // a log axis cannot contain or touch zero: there is no position for it
                return scale.domain_minimum > 0.0 && scale.domain_maximum > 0.0 && fabs(scale.domain_maximum - scale.domain_minimum) > SCALE_EPSILON;
            }
            case scale_kind_t::time:
            {
                return scale.time_maximum != scale.time_minimum;
            }
            case scale_kind_t::band:
            {
                return scale.count > 0;
            }
            }
            return false;
        }

        // ---- projection and its inverse ----------------------------------------------------

        static float32_t _lerp_range(const scale_t &scale, float64_t t)
        {
            return (float32_t)((float64_t)scale.range_minimum + t * ((float64_t)scale.range_maximum - (float64_t)scale.range_minimum));
        }

        static float64_t _unlerp_range(const scale_t &scale, float32_t position)
        {
            float64_t span = (float64_t)scale.range_maximum - (float64_t)scale.range_minimum;
            if (fabs(span) < 1.0e-9)
            {
                return 0.0;
            }
            return ((float64_t)position - (float64_t)scale.range_minimum) / span;
        }

        static float64_t _clamp_unit(float64_t t, bool clamp)
        {
            if (!clamp)
            {
                return t;
            }
            return t < 0.0 ? 0.0 : (t > 1.0 ? 1.0 : t);
        }

        float32_t scale_project(const scale_t &scale, float64_t value)
        {
            if (!scale_valid(scale))
            {
                return scale.range_minimum;
            }
            switch (scale.kind)
            {
            case scale_kind_t::linear:
            {
                float64_t t = (value - scale.domain_minimum) / (scale.domain_maximum - scale.domain_minimum);
                return _lerp_range(scale, _clamp_unit(t, scale.clamp));
            }
            case scale_kind_t::logarithmic:
            {
                if (value <= 0.0)
                {
                    // not on the axis at all; a caller drawing with it must test, which is why
                    // this is a NaN rather than an end of the range that would look plausible
                    return (float32_t)NAN;
                }
                float64_t low = ::log(scale.domain_minimum);
                float64_t high = ::log(scale.domain_maximum);
                float64_t t = (::log(value) - low) / (high - low);
                return _lerp_range(scale, _clamp_unit(t, scale.clamp));
            }
            case scale_kind_t::time:
            {
                return scale_project_time(scale, (int64_t)value);
            }
            case scale_kind_t::band:
            {
                return scale_band_position(scale, (uint32_t)(value < 0.0 ? 0 : value), nullptr);
            }
            }
            return scale.range_minimum;
        }

        float64_t scale_invert(const scale_t &scale, float32_t position)
        {
            if (!scale_valid(scale))
            {
                return scale.domain_minimum;
            }
            float64_t t = _clamp_unit(_unlerp_range(scale, position), scale.clamp);
            switch (scale.kind)
            {
            case scale_kind_t::linear:
            {
                return scale.domain_minimum + t * (scale.domain_maximum - scale.domain_minimum);
            }
            case scale_kind_t::logarithmic:
            {
                float64_t low = ::log(scale.domain_minimum);
                float64_t high = ::log(scale.domain_maximum);
                return exp(low + t * (high - low));
            }
            case scale_kind_t::time:
            {
                return (float64_t)scale_invert_time(scale, position);
            }
            case scale_kind_t::band:
            {
                return (float64_t)scale_band_at(scale, position);
            }
            }
            return scale.domain_minimum;
        }

        // A time domain is int64 and the division is done **before** the multiplication wherever
        // the span is large, so that (value - minimum) * span_points does not overflow: a century
        // in nanoseconds is 3.2e18, and multiplying that by even a few hundred points would.
        float32_t scale_project_time(const scale_t &scale, int64_t nanoseconds)
        {
            if (scale.kind != scale_kind_t::time || scale.time_maximum == scale.time_minimum)
            {
                return scale.range_minimum;
            }
            float64_t span = (float64_t)(scale.time_maximum - scale.time_minimum);
            float64_t t = (float64_t)(nanoseconds - scale.time_minimum) / span;
            return _lerp_range(scale, _clamp_unit(t, scale.clamp));
        }

        int64_t scale_invert_time(const scale_t &scale, float32_t position)
        {
            if (scale.kind != scale_kind_t::time || scale.time_maximum == scale.time_minimum)
            {
                return scale.time_minimum;
            }
            float64_t t = _clamp_unit(_unlerp_range(scale, position), scale.clamp);
            float64_t span = (float64_t)(scale.time_maximum - scale.time_minimum);
            // round rather than truncate: the round trip must land on the value it started from
            return scale.time_minimum + (int64_t)(t * span + (t * span >= 0.0 ? 0.5 : -0.5));
        }

        // ---- bands --------------------------------------------------------------------------
        // The range is outer padding, then `count` slots each of (band + gap), with the last gap
        // absent. Solving for the slot width from the range keeps the edges summing to the range
        // exactly, which is what scale_band_at inverts.

        static void _band_metrics(const scale_t &scale, float64_t *out_start, float64_t *out_step, float64_t *out_width)
        {
            float64_t span = (float64_t)scale.range_maximum - (float64_t)scale.range_minimum;
            float64_t outer = _band_outer(scale);
            float64_t padding = _band_padding(scale);
            float64_t count = (float64_t)(scale.count ? scale.count : 1);
            // span = 2 * outer * step + count * step - padding * step, with step the slot pitch
            float64_t divisor = 2.0 * outer + count - padding;
            float64_t step = divisor > SCALE_EPSILON ? span / divisor : span;
            *out_start = (float64_t)scale.range_minimum + outer * step;
            *out_step = step;
            *out_width = step * (1.0 - padding);
        }

        float32_t scale_band_position(const scale_t &scale, uint32_t index, float32_t *width)
        {
            if (scale.kind != scale_kind_t::band || scale.count == 0)
            {
                if (width)
                {
                    *width = 0.0f;
                }
                return scale.range_minimum;
            }
            if (index >= scale.count)
            {
                // one past the end answers the far end with no width, so a caller that walks one
                // too far draws nothing rather than reading off the end of its own data
                if (width)
                {
                    *width = 0.0f;
                }
                return scale.range_maximum;
            }
            float64_t start = 0.0;
            float64_t step = 0.0;
            float64_t band_width = 0.0;
            _band_metrics(scale, &start, &step, &band_width);
            if (width)
            {
                *width = (float32_t)fabs(band_width);
            }
            float64_t position = start + step * (float64_t)index;
            return (float32_t)(step < 0.0 ? position + band_width : position);
        }

        uint32_t scale_band_at(const scale_t &scale, float32_t position)
        {
            if (scale.kind != scale_kind_t::band || scale.count == 0)
            {
                return 0;
            }
            float64_t start = 0.0;
            float64_t step = 0.0;
            float64_t band_width = 0.0;
            _band_metrics(scale, &start, &step, &band_width);
            if (fabs(step) < SCALE_EPSILON)
            {
                return scale.count;
            }
            float64_t local = ((float64_t)position - start) / step;
            if (local < 0.0)
            {
                return scale.count; // in the outer padding before the first band
            }
            uint32_t index = (uint32_t)local;
            if (index >= scale.count)
            {
                return scale.count;
            }
            // inside the slot but past the band itself is the gap after it, which is nobody's
            float64_t fraction = local - (float64_t)index;
            if (fraction > 1.0 - _band_padding(scale) + SCALE_EPSILON)
            {
                return scale.count;
            }
            return index;
        }

        // ---- fitting, panning and zooming ----------------------------------------------------

        // The ladder's rungs, shared with ticks.cpp: rounding a fitted domain out to one is what
        // gives an axis round numbers at its ends.
        static float64_t _nice_step(float64_t span, uint32_t target)
        {
            if (span <= 0.0)
            {
                return 1.0;
            }
            float64_t wanted = span / (float64_t)(target ? target : 5);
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

        scale_t scale_nice(const scale_t &scale, uint32_t target_ticks)
        {
            scale_t result = scale;
            switch (scale.kind)
            {
            case scale_kind_t::linear:
            {
                float64_t low = scale.domain_minimum < scale.domain_maximum ? scale.domain_minimum : scale.domain_maximum;
                float64_t high = scale.domain_minimum < scale.domain_maximum ? scale.domain_maximum : scale.domain_minimum;
                float64_t step = _nice_step(high - low, target_ticks);
                float64_t nice_low = floor(low / step) * step;
                float64_t nice_high = ceil(high / step) * step;
                bool reversed = scale.domain_minimum > scale.domain_maximum;
                result.domain_minimum = reversed ? nice_high : nice_low;
                result.domain_maximum = reversed ? nice_low : nice_high;
                break;
            }
            case scale_kind_t::logarithmic:
            {
                float64_t base = _log_base(scale);
                if (scale.domain_minimum > 0.0 && scale.domain_maximum > 0.0)
                {
                    result.domain_minimum = pow(base, floor(::log(scale.domain_minimum) / ::log(base)));
                    result.domain_maximum = pow(base, ceil(::log(scale.domain_maximum) / ::log(base)));
                }
                break;
            }
            case scale_kind_t::time:
            {
                // rounded to the calendar unit the ladder would pick, which scale_ticks owns:
                // a nice time domain is one whose ends are on a tick, and the first and last
                // ticks are exactly that. Nothing here has to reimplement the ladder.
                break;
            }
            case scale_kind_t::band:
            {
                break; // a band domain is its count; there is nothing to round
            }
            }
            return result;
        }

        scale_t scale_pan(const scale_t &scale, float32_t by_points)
        {
            scale_t result = scale;
            if (!scale_valid(scale))
            {
                return result;
            }
            if (scale.kind == scale_kind_t::time)
            {
                int64_t at_zero = scale_invert_time(scale, scale.range_minimum);
                int64_t at_by = scale_invert_time(scale, scale.range_minimum + by_points);
                int64_t delta = at_by - at_zero;
                result.time_minimum -= delta;
                result.time_maximum -= delta;
                return result;
            }
            if (scale.kind == scale_kind_t::band)
            {
                return result; // a band axis has no continuum to slide along
            }
            if (scale.kind == scale_kind_t::logarithmic)
            {
                // a pan on a log axis is a multiplication, which is what "the same distance" means there
                float64_t factor = scale_invert(scale, scale.range_minimum + by_points) / scale_invert(scale, scale.range_minimum);
                if (factor > 0.0)
                {
                    result.domain_minimum /= factor;
                    result.domain_maximum /= factor;
                }
                return result;
            }
            float64_t delta = scale_invert(scale, scale.range_minimum + by_points) - scale_invert(scale, scale.range_minimum);
            result.domain_minimum -= delta;
            result.domain_maximum -= delta;
            return result;
        }

        // Holds the value under `about_points` fixed, which is the whole specification of a wheel
        // zoom and the one property its test asserts.
        scale_t scale_zoom(const scale_t &scale, float32_t about_points, float32_t factor)
        {
            scale_t result = scale;
            if (!scale_valid(scale) || factor <= 0.0f || scale.kind == scale_kind_t::band)
            {
                return result;
            }
            if (scale.kind == scale_kind_t::time)
            {
                int64_t anchor = scale_invert_time(scale, about_points);
                result.time_minimum = anchor + (int64_t)((float64_t)(scale.time_minimum - anchor) / (float64_t)factor);
                result.time_maximum = anchor + (int64_t)((float64_t)(scale.time_maximum - anchor) / (float64_t)factor);
                if (result.time_minimum == result.time_maximum)
                {
                    return scale; // zoomed past what an int64 can tell apart
                }
                return result;
            }
            if (scale.kind == scale_kind_t::logarithmic)
            {
                float64_t anchor = ::log(scale_invert(scale, about_points));
                float64_t low = ::log(scale.domain_minimum);
                float64_t high = ::log(scale.domain_maximum);
                result.domain_minimum = exp(anchor + (low - anchor) / (float64_t)factor);
                result.domain_maximum = exp(anchor + (high - anchor) / (float64_t)factor);
                return result;
            }
            float64_t anchor = scale_invert(scale, about_points);
            result.domain_minimum = anchor + (scale.domain_minimum - anchor) / (float64_t)factor;
            result.domain_maximum = anchor + (scale.domain_maximum - anchor) / (float64_t)factor;
            return result;
        }

    } // namespace ui
} // namespace pyco
