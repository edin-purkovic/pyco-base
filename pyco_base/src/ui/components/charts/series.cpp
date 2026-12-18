// pyco_base/src/ui/components/charts/series.cpp - the marks.
//
// A type is a different *mark*; an option is the same mark placed differently. That is what keeps
// thirteen marks and twenty options to about the cost of two: chart_bar alone covers grouped,
// stacked, normalized, horizontal, floating, rounded and extruded bars in one function.
//
// Every mark is two halves. The recording half is what the app calls: it copies the series and the
// options into the frame and computes what this mark contributes to the fit. The drawing half is
// called by end_chart once the fit and the ticks are settled, and it is the only half that touches
// a render buffer.
//
// A mark reads the scales and never the element, so a projection bug is one bug.

#include "internal.h"
#include <math.h>
#include <string.h>

namespace pyco
{
    namespace ui
    {
        constexpr float32_t CHART_DEFAULT_LINE_WIDTH = 1.5f;
        constexpr float32_t CHART_DEFAULT_MARKER = 6.0f;
        constexpr uint32_t CHART_MAXIMUM_POINTS = 8192; // points one mark emits per frame after decimation

        // ---- what every mark shares ----------------------------------------------------------

        static void _apply_style(_chart_mark_t *mark, const series_style_t &style)
        {
            mark->secondary = style.secondary;
            if (style.color.a > 0.0f)
            {
                mark->color = style.color;
            }
            if (style.opacity > 0.0f && style.opacity < 1.0f)
            {
                mark->color.a *= style.opacity;
            }
        }

        // What a mark contributes to a fitted domain, computed once at record time. For a series
        // with a decimation pyramid this is the pyramid's root; below the threshold it is a direct
        // scan. Either way the fit is never a pass over a long series at *draw* time.
        // Whether a series is worth a summary at all. Said once, because the record has to make the
        // same decision the resolve will - it skips its own scan on the strength of it.
        static bool _chart_wants_pyramid(const series_t &series)
        {
            return series.count >= CHART_DECIMATION_MINIMUM && !series.sample && series.y.data;
        }

        // The x half alone: O(1) for an ordered series, and all the record needs when the y half is
        // coming from a pyramid's root in end_chart.
        static void _record_x_extent(_chart_mark_t *mark)
        {
            const series_t &series = mark->series;
            float64_t low = 0.0;
            float64_t high = 0.0;
            if (!series_extent(series, series.x, &low, &high))
            {
                low = 0.0;
                high = (float64_t)(series.count ? series.count - 1 : 0);
            }
            mark->x_minimum = low;
            mark->x_maximum = high;
            mark->y_minimum = 0.0;
            mark->y_maximum = 0.0;
            mark->has_extent = false; // until the refit, which is where the y half arrives
        }

        // Once the pyramids are resolved - which happens in end_chart, the only moment every mark is
        // in and the store can be written once - a mark whose y extent was deferred takes it from
        // the pyramid's root, in O(1). **The record skips its own scan entirely** rather than doing
        // it and throwing it away: doing both is what kept a million-point line linear after the
        // drawing had already been made logarithmic, because the work had moved into the record.
        void _chart_refit(_chart_mark_t *mark)
        {
            if (!mark->deferred_extent)
            {
                return;
            }
            float64_t low = 0.0;
            float64_t high = 0.0;
            // No pyramid - it failed to allocate, or the series shrank under the threshold between
            // frames - means the scan the record skipped happens here instead. The degradation is a
            // slower frame and never a missing extent.
            bool found = mark->pyramid ? _chart_pyramid_extent(mark->pyramid, mark->series, &low, &high)
                                       : series_extent(mark->series, mark->series.y, &low, &high);
            if (!found)
            {
                return;
            }
            mark->y_minimum = low;
            mark->y_maximum = high;
            if (mark->kind == _mark_kind_t::area)
            {
                mark->y_minimum = mark->y_minimum > 0.0 ? 0.0 : mark->y_minimum;
                mark->y_maximum = mark->y_maximum < 0.0 ? 0.0 : mark->y_maximum;
            }
            mark->has_extent = true;
        }

        // A mark's extent from what it draws: its `y` where it draws one, and with `reads_low_high`
        // its low and high channels read as **absolute values**, which is what a range area, a
        // floating bar and a candle mean by them. An error bar may read them as offsets and has its
        // own axis to say them on, so it never comes here: `_error_bar_ends` is its answer
        // (chart_error_bars).
        static void _record_extent(_chart_mark_t *mark, bool reads_y, bool reads_low_high)
        {
            const series_t &series = mark->series;
            if (series.count == 0)
            {
                return;
            }
            float64_t x_low = 0.0;
            float64_t x_high = 0.0;
            float64_t y_low = 0.0;
            float64_t y_high = 0.0;
            if (!series_extent(series, series.x, &x_low, &x_high))
            {
                x_low = 0.0;
                x_high = (float64_t)(series.count ? series.count - 1 : 0);
            }
            // y where the mark draws one, and low and high where they are read as values: a floating
            // bar and a range band are *documented* as low to high, with no y at all, and the early
            // return on a missing y recorded no extent for either - the axis fell back to 0..1 and
            // a temperature range of 5 to 25 was drawn off the top of a plot two bands wide. Neither
            // draws a y, so neither is fitted to one: a callback series carries every channel, and a
            // y it left at {} pulled zero into a span's axis.
            bool found = reads_y && series_extent(series, series.y, &y_low, &y_high);
            if (reads_low_high && _series_carries(series, series.low) && _series_carries(series, series.high))
            {
                const channel_t *ends[2] = {&series.low, &series.high};
                for (uint32_t end = 0; end < 2; end++)
                {
                    float64_t low = 0.0;
                    float64_t high = 0.0;
                    if (!series_extent(series, *ends[end], &low, &high))
                    {
                        continue;
                    }
                    y_low = found && y_low < low ? y_low : low;
                    y_high = found && y_high > high ? y_high : high;
                    found = true;
                }
            }
            if (!found)
            {
                return;
            }
            mark->has_extent = true;
            mark->x_minimum = x_low;
            mark->x_maximum = x_high;
            mark->y_minimum = y_low;
            mark->y_maximum = y_high;
        }

        // ---- decimation ----------------------------------------------------------------------
        // Two samples per pixel column - the minimum and the maximum of those that fall in it,
        // emitted in the order they occurred - which is visually lossless for a line and is what
        // every oscilloscope and audio editor does. Below CHART_DECIMATION_MINIMUM the series is
        // walked directly: a summary over a few hundred points costs more than the walk it would
        // replace.
        //
        // Order preservation is the part that matters and the part a careless version gets wrong:
        // emitting the minimum before the maximum unconditionally makes a peak read as a notch.

        struct _projected_t
        {
            vector2_t *points;
            uint32_t count;
        };

        // The first sample whose x is at or past `value`. An ordered series is what makes this
        // sound, which is why `ordered` is on the series and not on a mark's options.
        static uint32_t _lower_bound_x(const series_t &series, float64_t value)
        {
            if (!series.x.data)
            {
                float64_t index = value < 0.0 ? 0.0 : value;
                return index >= (float64_t)series.count ? series.count : (uint32_t)index;
            }
            uint32_t low = 0;
            uint32_t high = series.count;
            while (low < high)
            {
                uint32_t middle = low + (high - low) / 2;
                if (series_value(series.x, middle) < value)
                {
                    low = middle + 1;
                }
                else
                {
                    high = middle;
                }
            }
            return low;
        }

        static _projected_t _project_series(const chart_t &chart, const _chart_mark_t &mark, allocator_t *scratch, bool *broke_out)
        {
            const series_t &series = mark.series;
            _projected_t out = {};
            if (series.count == 0)
            {
                return out;
            }
            float32_t plot_width = chart.plot.width;
            uint32_t columns = (uint32_t)(plot_width > 1.0f ? plot_width : 1.0f);
            // Decimation needs a summary to descend and an ordering to bound each column by, so a
            // series without either takes the strided path - bounded too, just coarser.
            bool decimate = mark.pyramid && series.ordered && !series.sample && series.count > columns * 4;
            uint32_t capacity = decimate ? columns * 2 + 4 : (series.count < CHART_MAXIMUM_POINTS ? series.count : CHART_MAXIMUM_POINTS);
            out.points = allocate_array<vector2_t>(scratch, capacity);
            if (!out.points)
            {
                return out;
            }
            if (!decimate)
            {
                uint32_t stride = series.count > capacity ? (series.count + capacity - 1) / capacity : 1;
                for (uint32_t index = 0; index < series.count && out.count < capacity; index += stride)
                {
                    chart_sample_t sample = {};
                    if (!_series_sample(series, index, &sample))
                    {
                        continue;
                    }
                    if (!isfinite(sample.y))
                    {
                        if (broke_out)
                        {
                            *broke_out = true;
                        }
                        out.points[out.count++] = {NAN, NAN};
                        continue;
                    }
                    float64_t x = chart.x.kind == scale_kind_t::time ? (float64_t)sample.nanoseconds : sample.x;
                    out.points[out.count++] = _chart_project(chart, mark, x, sample.y);
                }
                return out;
            }
            // One column at a time. With a pyramid the column's extremes are a **descent** rather
            // than a walk - O(log n) per column instead of O(samples) - which is what makes the
            // frame's cost per column of pixels and not per sample. The pyramid stores the
            // *indices* of the extremes, so the order the two occurred in survives: emitting the
            // minimum before the maximum unconditionally makes a peak read as a notch.
            //
            // The column's sample range is a binary search on x, which an ordered series makes
            // sound and which is O(log n) as well.
            float32_t left = chart.plot.x;
            for (uint32_t column = 0; column < columns && out.count + 2 <= capacity; column++)
            {
                float64_t from_value = scale_invert(chart.x, left + (float32_t)column);
                float64_t to_value = scale_invert(chart.x, left + (float32_t)(column + 1));
                uint32_t first = _lower_bound_x(series, from_value);
                uint32_t last = column + 1 == columns ? series.count : _lower_bound_x(series, to_value);
                if (first >= last)
                {
                    continue;
                }
                uint32_t minimum_index = 0;
                uint32_t maximum_index = 0;
                if (!_chart_pyramid_column(mark.pyramid, series, first, last, &minimum_index, &maximum_index))
                {
                    continue;
                }
                uint32_t earlier = minimum_index < maximum_index ? minimum_index : maximum_index;
                uint32_t later = minimum_index < maximum_index ? maximum_index : minimum_index;
                chart_sample_t sample = {};
                _series_sample(series, earlier, &sample);
                float64_t x = chart.x.kind == scale_kind_t::time ? (float64_t)sample.nanoseconds : sample.x;
                out.points[out.count++] = _chart_project(chart, mark, x, sample.y);
                if (later != earlier)
                {
                    _series_sample(series, later, &sample);
                    x = chart.x.kind == scale_kind_t::time ? (float64_t)sample.nanoseconds : sample.x;
                    out.points[out.count++] = _chart_project(chart, mark, x, sample.y);
                }
            }
            return out;
        }

        // A step turns n samples into up to 2n points; the caller sizes for it.
        static uint32_t _apply_step(const vector2_t *in, uint32_t count, step_mode_t step, vector2_t *out)
        {
            if (step == step_mode_t::none || count < 2)
            {
                memcpy(out, in, sizeof(vector2_t) * count);
                return count;
            }
            uint32_t written = 0;
            out[written++] = in[0];
            for (uint32_t index = 1; index < count; index++)
            {
                switch (step)
                {
                case step_mode_t::after:
                    out[written++] = {in[index].x, in[index - 1].y};
                    break;
                case step_mode_t::before:
                    out[written++] = {in[index - 1].x, in[index].y};
                    break;
                case step_mode_t::middle:
                {
                    float32_t middle = (in[index - 1].x + in[index].x) * 0.5f;
                    out[written++] = {middle, in[index - 1].y};
                    out[written++] = {middle, in[index].y};
                    break;
                }
                default:
                    break;
                }
                out[written++] = in[index];
            }
            return written;
        }

        // A **monotone** cubic through the samples (Fritsch-Carlson): it never overshoots into a
        // value the data does not have, which is the property it is chosen for - an ordinary
        // Catmull-Rom spline through a series that rises and then flattens dips below the flat part,
        // and a chart that invents a value is worse than one drawn with straight lines.
        static uint32_t _smooth_points(const vector2_t *in, uint32_t count, vector2_t *out, uint32_t capacity, uint32_t per_segment)
        {
            if (count < 3)
            {
                uint32_t copied = count < capacity ? count : capacity;
                memcpy(out, in, sizeof(vector2_t) * copied);
                return copied;
            }
            allocator_t *scratch = allocator_temporary();
            float32_t *slope = allocate_array<float32_t>(scratch, count);
            if (!slope)
            {
                uint32_t copied = count < capacity ? count : capacity;
                memcpy(out, in, sizeof(vector2_t) * copied);
                return copied;
            }
            // pyco::monotone_slopes, in core: the curve editor's `automatic` tangent is the
            // same limiter over the same points, and a second copy of it would drift the first
            // time either was fixed. The samples below are the Hermite the slopes describe.
            monotone_slopes(in, count, slope);
            uint32_t written = 0;
            for (uint32_t index = 0; index + 1 < count && written < capacity; index++)
            {
                float32_t run = in[index + 1].x - in[index].x;
                for (uint32_t step = 0; step < per_segment && written < capacity; step++)
                {
                    float32_t t = (float32_t)step / (float32_t)per_segment;
                    float32_t t2 = t * t;
                    float32_t t3 = t2 * t;
                    float32_t h00 = 2.0f * t3 - 3.0f * t2 + 1.0f;
                    float32_t h10 = t3 - 2.0f * t2 + t;
                    float32_t h01 = -2.0f * t3 + 3.0f * t2;
                    float32_t h11 = t3 - t2;
                    out[written++] = {in[index].x + run * t,
                                      h00 * in[index].y + h10 * run * slope[index] + h01 * in[index + 1].y + h11 * run * slope[index + 1]};
                }
            }
            if (written < capacity)
            {
                out[written++] = in[count - 1];
            }
            return written;
        }

        // ---- markers -------------------------------------------------------------------------

        void _draw_marker(render_buffer_t buffer, marker_shape_t shape, vector2_t at, float32_t size, color_t color, float32_t outline, color_t outline_color)
        {
            float32_t half = size * 0.5f;
            switch (shape)
            {
            case marker_shape_t::square:
            {
                add_rect(buffer, {at.x - half, at.y - half, size, size}, {.fill = solid(color)});
                return;
            }
            case marker_shape_t::diamond:
            {
                vector2_t points[4] = {{at.x, at.y - half}, {at.x + half, at.y}, {at.x, at.y + half}, {at.x - half, at.y}};
                add_convex(buffer, points, 4, solid(color));
                return;
            }
            case marker_shape_t::triangle:
            {
                vector2_t points[3] = {{at.x, at.y - half}, {at.x + half, at.y + half * 0.8f}, {at.x - half, at.y + half * 0.8f}};
                add_convex(buffer, points, 3, solid(color));
                return;
            }
            case marker_shape_t::cross:
            {
                vector2_t first[2] = {{at.x - half, at.y - half}, {at.x + half, at.y + half}};
                vector2_t second[2] = {{at.x + half, at.y - half}, {at.x - half, at.y + half}};
                add_stroke(buffer, first, 2, {.width = points(size * 0.22f), .paint = solid(color)});
                add_stroke(buffer, second, 2, {.width = points(size * 0.22f), .paint = solid(color)});
                return;
            }
            case marker_shape_t::plus:
            {
                vector2_t first[2] = {{at.x - half, at.y}, {at.x + half, at.y}};
                vector2_t second[2] = {{at.x, at.y - half}, {at.x, at.y + half}};
                add_stroke(buffer, first, 2, {.width = points(size * 0.22f), .paint = solid(color)});
                add_stroke(buffer, second, 2, {.width = points(size * 0.22f), .paint = solid(color)});
                return;
            }
            case marker_shape_t::ring:
            {
                add_rect(buffer, {at.x - half, at.y - half, size, size},
                         {.border = solid(color), .border_width = points(size * 0.22f), .corner_radius = corners(FULLY_ROUNDED)});
                return;
            }
            case marker_shape_t::circle:
            default:
            {
                style_t style = {};
                style.fill = solid(color);
                style.corner_radius = corners(FULLY_ROUNDED);
                if (outline > 0.0f)
                {
                    style.border = solid(outline_color);
                    style.border_width = points(outline);
                }
                add_rect(buffer, {at.x - half, at.y - half, size, size}, style);
                return;
            }
            }
        }

        // ---- stacking ---------------------------------------------------------------------------
        // A stacked mark records the accumulator as it stood **before** it - its base - and then
        // adds itself, so the fit is exact at record time with no second pass. `normalized` cannot
        // be: it needs the totals, which are only final once every mark has been recorded, so it
        // is applied in the draw. Grouped bars are the same shape from the other side, since a
        // group's size is only known when the last of them has been called.

        static float64_t *_stack_base(chart_t *chart, _chart_mark_t *mark)
        {
            _chart_frame_t *frame = &chart->_frame;
            uint32_t count = mark->series.count;
            if (count == 0)
            {
                return nullptr;
            }
            if (!frame->stack || frame->stack_length < count)
            {
                float64_t *grown = allocate_array<float64_t>(allocator_temporary(), count);
                if (!grown)
                {
                    return nullptr;
                }
                for (uint32_t index = 0; index < frame->stack_length && index < count; index++)
                {
                    grown[index] = frame->stack[index];
                }
                frame->stack = grown;
                frame->stack_length = count;
            }
            float64_t *base = allocate_array<float64_t>(allocator_temporary(), count);
            if (!base)
            {
                return nullptr;
            }
            for (uint32_t index = 0; index < count; index++)
            {
                base[index] = frame->stack[index];
                float64_t value = _series_read(mark->series, mark->series.y, index);
                frame->stack[index] += isfinite(value) ? value : 0.0;
            }
            return base;
        }

        // The extent of a stacked mark is its base plus itself, not its own values.
        static void _record_stacked_extent(_chart_mark_t *mark, const float64_t *base)
        {
            const series_t &series = mark->series;
            float64_t low = 0.0;
            float64_t high = 0.0;
            if (!series_extent(series, series.x, &low, &high))
            {
                low = 0.0;
                high = (float64_t)(series.count ? series.count - 1 : 0);
            }
            mark->has_extent = true;
            mark->x_minimum = low;
            mark->x_maximum = high;
            mark->y_minimum = 0.0;
            mark->y_maximum = 0.0;
            for (uint32_t index = 0; index < series.count; index++)
            {
                float64_t value = _series_read(series, series.y, index);
                if (!isfinite(value))
                {
                    continue;
                }
                float64_t top = base[index] + value;
                mark->y_minimum = top < mark->y_minimum ? top : mark->y_minimum;
                mark->y_maximum = top > mark->y_maximum ? top : mark->y_maximum;
                mark->y_minimum = base[index] < mark->y_minimum ? base[index] : mark->y_minimum;
            }
        }

        // ---- line and area -------------------------------------------------------------------

        void chart_line(builder_t builder, chart_t *chart, const series_t &series, const line_options_t &options)
        {
            _chart_mark_t *mark = _chart_record(builder, chart, _mark_kind_t::line, series, options.style.label, options.style.color);
            if (!mark)
            {
                return;
            }
            _apply_style(mark, options.style);
            mark->options.line = options;
            mark->deferred_extent = _chart_wants_pyramid(series);
            if (mark->deferred_extent)
            {
                _record_x_extent(mark);
            }
            else
            {
                _record_extent(mark, true, false);
            }
        }

        void chart_area(builder_t builder, chart_t *chart, const series_t &series, const area_options_t &options)
        {
            _chart_mark_t *mark = _chart_record(builder, chart, _mark_kind_t::area, series, options.style.label, options.style.color);
            if (!mark)
            {
                return;
            }
            _apply_style(mark, options.style);
            mark->options.area = options;
            if (options.stacked || options.normalized)
            {
                mark->derived = _stack_base(chart, mark);
                mark->derived_count = mark->derived ? series.count : 0;
                if (mark->derived)
                {
                    _record_stacked_extent(mark, mark->derived);
                    return;
                }
            }
            mark->deferred_extent = _chart_wants_pyramid(series) && !options.range;
            if (mark->deferred_extent)
            {
                _record_x_extent(mark);
            }
            else
            {
                _record_extent(mark, !options.range, options.range);
            }
            if (mark->has_extent && !options.range)
            {
                // an area is read against a baseline, so the baseline is part of what must be shown
                mark->y_minimum = mark->y_minimum > 0.0 ? 0.0 : mark->y_minimum;
                mark->y_maximum = mark->y_maximum < 0.0 ? 0.0 : mark->y_maximum;
            }
        }

        // The value a stacked sample is drawn at: its base plus itself, divided by the frame's
        // final total when the mark is normalized - which is why normalizing cannot happen at
        // record time, and why the totals are read from the frame here rather than remembered.
        static void _stacked_pair(const chart_t &chart, const _chart_mark_t &mark, uint32_t index, bool normalized, float64_t *base, float64_t *top)
        {
            float64_t value = _series_read(mark.series, mark.series.y, index);
            value = isfinite(value) ? value : 0.0;
            float64_t low = mark.derived ? mark.derived[index] : 0.0;
            float64_t high = low + value;
            if (normalized)
            {
                // a share of 100, so the axis is a percentage as it stands: `unit = "%"` says so
                float64_t total = index < chart._frame.stack_length && chart._frame.stack ? chart._frame.stack[index] : 0.0;
                if (total > 0.0 || total < 0.0)
                {
                    low = low / total * 100.0;
                    high = high / total * 100.0;
                }
                else
                {
                    low = 0.0;
                    high = 0.0;
                }
            }
            *base = low;
            *top = high;
        }

        bool _chart_point_at(const chart_t &chart, const _chart_mark_t &mark, uint32_t index, chart_sample_t *sample, vector2_t *at)
        {
            *sample = {};
            if (!_series_sample(mark.series, index, sample))
            {
                return false;
            }
            float64_t x = chart.x.kind == scale_kind_t::time ? (float64_t)sample->nanoseconds : sample->x;
            if (mark.kind == _mark_kind_t::area && mark.options.area.range)
            {
                vector2_t high = _chart_project(chart, mark, x, sample->high);
                vector2_t low = _chart_project(chart, mark, x, sample->low);
                *at = {high.x, (high.y + low.y) * 0.5f};
            }
            else
            {
                if (!isfinite(sample->y))
                {
                    return false;
                }
                float64_t value = sample->y;
                if (mark.kind == _mark_kind_t::area && (mark.options.area.stacked || mark.options.area.normalized) && mark.derived)
                {
                    float64_t base = 0.0;
                    _stacked_pair(chart, mark, index, mark.options.area.normalized, &base, &value);
                }
                *at = _chart_project(chart, mark, x, value);
            }
            return isfinite(at->x) && isfinite(at->y);
        }

        void _chart_normalized_extent(const chart_t &chart, _chart_mark_t *mark)
        {
            bool normalized = mark->kind == _mark_kind_t::bar ? mark->options.bar.normalized : (mark->kind == _mark_kind_t::area && mark->options.area.normalized);
            if (!normalized || !mark->derived || !mark->has_extent)
            {
                return;
            }
            float64_t low = 0.0; // a share's axis holds zero, as a stack's does
            float64_t high = 0.0;
            for (uint32_t index = 0; index < mark->series.count; index++)
            {
                float64_t base = 0.0;
                float64_t top = 0.0;
                _stacked_pair(chart, *mark, index, true, &base, &top);
                low = base < low ? base : low;
                low = top < low ? top : low;
                high = base > high ? base : high;
                high = top > high ? top : high;
            }
            if (mark->kind == _mark_kind_t::bar && mark->options.bar.horizontal)
            {
                mark->x_minimum = low;
                mark->x_maximum = high;
            }
            else
            {
                mark->y_minimum = low;
                mark->y_maximum = high;
            }
        }

        static void _draw_stacked_area(chart_t *chart, _chart_mark_t *mark, render_buffer_t buffer)
        {
            const area_options_t &options = mark->options.area;
            const series_t &series = mark->series;
            bool normalized = options.normalized;
            float32_t opacity = options.fill_opacity > 0.0f ? options.fill_opacity : 0.45f;
            color_t fill = mark->color;
            fill.a *= opacity;
            // One ribbon between this layer's tops and its bases, which are the layer below's
            // tops: the sides two samples share hard, so a translucent layer has no seam in it.
            allocator_t *scratch = allocator_temporary();
            vector2_t *tops = allocate_array<vector2_t>(scratch, series.count);
            vector2_t *bases = allocate_array<vector2_t>(scratch, series.count);
            if (tops && bases && series.count >= 2)
            {
                for (uint32_t index = 0; index < series.count; index++)
                {
                    float64_t base = 0.0;
                    float64_t top = 0.0;
                    _stacked_pair(*chart, *mark, index, normalized, &base, &top);
                    chart_sample_t sample = {};
                    _series_sample(series, index, &sample);
                    float64_t x = chart->x.kind == scale_kind_t::time ? (float64_t)sample.nanoseconds : sample.x;
                    tops[index] = _chart_project(*chart, *mark, x, top);
                    bases[index] = _chart_project(*chart, *mark, x, base);
                }
                add_ribbon(buffer, tops, bases, series.count, solid(fill));
            }
            if (options.width > 0.0f)
            {
                // the outline at the width asked for, and none at {} - the one rule the plain area
                // follows, where a negative width drew one at 1.5 here and none there
                vector2_t *line = allocate_array<vector2_t>(scratch, series.count);
                if (!line)
                {
                    return;
                }
                for (uint32_t index = 0; index < series.count; index++)
                {
                    float64_t base = 0.0;
                    float64_t top = 0.0;
                    _stacked_pair(*chart, *mark, index, normalized, &base, &top);
                    chart_sample_t sample = {};
                    _series_sample(series, index, &sample);
                    float64_t x = chart->x.kind == scale_kind_t::time ? (float64_t)sample.nanoseconds : sample.x;
                    line[index] = _chart_project(*chart, *mark, x, top);
                }
                add_stroke(buffer, line, series.count,
                           {.width = points(options.width), .cap = shapes::cap_t::round, .join = shapes::join_t::round, .paint = solid(mark->color)});
            }
        }

        static void _draw_line_like(builder_t builder, chart_t *chart, _chart_mark_t *mark, render_buffer_t buffer, bool area)
        {
            if (area && (mark->options.area.stacked || mark->options.area.normalized) && mark->derived)
            {
                _draw_stacked_area(chart, mark, buffer);
                return;
            }
            allocator_t *scratch = allocator_temporary();
            bool has_gaps = false;
            _projected_t projected = _project_series(*chart, *mark, scratch, &has_gaps);
            if (projected.count < 1)
            {
                return;
            }
            step_mode_t step = area ? mark->options.area.step : mark->options.line.step;
            float32_t width = area ? mark->options.area.width : mark->options.line.width;
            if (width <= 0.0f && !area)
            {
                width = CHART_DEFAULT_LINE_WIDTH;
            }
            bool smooth = area ? mark->options.area.smooth : mark->options.line.smooth;
            bool dashed = !area && mark->options.line.dashed;
            vector2_t *stepped = projected.points;
            uint32_t count = projected.count;
            if (step != step_mode_t::none)
            {
                stepped = allocate_array<vector2_t>(scratch, projected.count * 3 + 2);
                count = stepped ? _apply_step(projected.points, projected.count, step, stepped) : 0;
            }
            else if (smooth && projected.count >= 3)
            {
                // a step and a smooth are two different answers to "what is between two samples",
                // so a mark that asks for both gets the step: it is the one that claims less
                uint32_t capacity = projected.count * CHART_SMOOTH_STEPS + 2;
                vector2_t *curved = allocate_array<vector2_t>(scratch, capacity);
                if (curved)
                {
                    count = _smooth_points(projected.points, projected.count, curved, capacity, CHART_SMOOTH_STEPS);
                    stepped = curved;
                }
            }
            if (!stepped || count == 0)
            {
                return;
            }
            // A non-finite sample breaks the line and the fill into runs. `connect_gaps` joins the
            // ends across the hole instead, which is what a sparse series sometimes wants - and it
            // is the fill's rule as much as the line's, which the fill once ignored: an area said to
            // connect its gaps drew the outline across the hole and left the band under it broken.
            // Compacted into a copy rather than special-cased, so neither the ribbon nor the stroke
            // ever sees the gap, and the markers below still read every sample where it was projected.
            bool connect = area ? mark->options.area.connect_gaps : mark->options.line.connect_gaps;
            if (connect)
            {
                vector2_t *kept_points = allocate_array<vector2_t>(scratch, count);
                if (!kept_points)
                {
                    return;
                }
                uint32_t kept = 0;
                for (uint32_t index = 0; index < count; index++)
                {
                    if (isfinite(stepped[index].x) && isfinite(stepped[index].y))
                    {
                        kept_points[kept++] = stepped[index];
                    }
                }
                stepped = kept_points;
                count = kept;
            }
            if (area && mark->options.area.range)
            {
                // A **range band**: the fill is between the series' own high and low channels, not
                // between a line and a baseline - one ribbon, so the sides two samples share are
                // drawn hard and a translucent band has no seam at any of them, and a sample with no
                // low is a gap that ends one run and begins the next.
                const series_t &series = mark->series;
                color_t fill = mark->color;
                fill.a *= mark->options.area.fill_opacity > 0.0f ? mark->options.area.fill_opacity : 0.25f;
                vector2_t *highs = allocate_array<vector2_t>(scratch, series.count);
                vector2_t *lows = allocate_array<vector2_t>(scratch, series.count);
                uint32_t pairs = 0;
                for (uint32_t index = 0; highs && lows && index < series.count; index++)
                {
                    // Asked of the projected pair rather than the sample, so a missing sample, a
                    // missing channel and a value a log axis cannot place are all the same gap.
                    chart_sample_t sample = {};
                    vector2_t high = {NAN, NAN};
                    vector2_t low = {NAN, NAN};
                    if (_series_sample(series, index, &sample))
                    {
                        float64_t x = chart->x.kind == scale_kind_t::time ? (float64_t)sample.nanoseconds : sample.x;
                        high = _chart_project(*chart, *mark, x, sample.high);
                        low = _chart_project(*chart, *mark, x, sample.low);
                    }
                    bool finite = isfinite(high.x) && isfinite(high.y) && isfinite(low.x) && isfinite(low.y);
                    if (!finite && connect)
                    {
                        continue;
                    }
                    highs[pairs] = finite ? high : vector2_t{NAN, NAN};
                    lows[pairs] = finite ? low : vector2_t{NAN, NAN};
                    pairs++;
                }
                if (pairs >= 2)
                {
                    add_ribbon(buffer, highs, lows, pairs, solid(fill));
                    if (width > 0.0f)
                    {
                        // A band's outline is its two edges, broken where the band is. It was drawn
                        // along `y`, which a band need not have - an absent channel reads as zero,
                        // so the outline was a line along the foot of the axis.
                        stroke_t edge = {.width = points(width), .cap = shapes::cap_t::round, .join = shapes::join_t::round, .paint = solid(mark->color)};
                        add_stroke(buffer, highs, pairs, edge);
                        add_stroke(buffer, lows, pairs, edge);
                    }
                }
            }
            else if (area && count >= 2)
            {
                // The fill: the band between the line and the baseline, as one ribbon. The line's
                // gaps are the ribbon's (a non-finite point breaks it into runs, each feathered at
                // its ends), a step's jump is cut rather than drawn twice, and a line that crosses
                // the baseline between two samples is split at the crossing - a trapezoid per pair
                // of samples was a bowtie there, which is no convex shape.
                float32_t baseline = scale_project(_chart_y(*chart, *mark), 0.0);
                float32_t opacity = mark->options.area.fill_opacity > 0.0f ? mark->options.area.fill_opacity : 0.25f;
                color_t fill = mark->color;
                fill.a *= opacity;
                vector2_t *floor = allocate_array<vector2_t>(scratch, count);
                if (floor)
                {
                    for (uint32_t index = 0; index < count; index++)
                    {
                        floor[index] = {stepped[index].x, baseline};
                    }
                    add_ribbon(buffer, stepped, floor, count, solid(fill));
                }
            }
            if (width > 0.0f && !(area && mark->options.area.range))
            {
                // a run at a time, so what is left of a gap after `connect_gaps` breaks the line
                uint32_t run_begin = 0;
                for (uint32_t index = 0; index <= count; index++)
                {
                    bool finite = index < count && isfinite(stepped[index].x) && isfinite(stepped[index].y);
                    if (finite)
                    {
                        continue;
                    }
                    if (index > run_begin + 1)
                    {
                        stroke_t line = {.width = points(width), .cap = shapes::cap_t::round, .join = shapes::join_t::round, .paint = solid(mark->color)};
                        if (dashed)
                        {
                            _stroke_dashed(buffer, stepped + run_begin, index - run_begin, line, CHART_DASH_ON, CHART_DASH_OFF);
                        }
                        else
                        {
                            add_stroke(buffer, stepped + run_begin, index - run_begin, line);
                        }
                    }
                    run_begin = index + 1;
                }
            }
            bool markers = !area && mark->options.line.markers;
            if (markers)
            {
                float32_t size = mark->options.line.marker_size > 0.0f ? mark->options.line.marker_size : 5.0f;
                uint32_t stride = count > 200 ? count / 200 : 1; // thinned to what is legible
                for (uint32_t index = 0; index < projected.count; index += stride)
                {
                    if (!isfinite(projected.points[index].x))
                    {
                        continue;
                    }
                    _draw_marker(buffer, mark->options.line.shape, projected.points[index], size, mark->color, 0.0f, {});
                }
            }
        }

        // ---- bar -----------------------------------------------------------------------------

        void chart_bar(builder_t builder, chart_t *chart, const series_t &series, const bar_options_t &options)
        {
            _chart_mark_t *mark = _chart_record(builder, chart, _mark_kind_t::bar, series, options.style.label, options.style.color);
            if (!mark)
            {
                return;
            }
            _apply_style(mark, options.style);
            mark->options.bar = options;
            if (options.grouped)
            {
                // its slot inside the group; the group's size is counted by the frame and read in
                // the draw, which is the only moment it is final
                mark->derived_count = chart->_frame.grouped_bars++;
            }
            // The value's extent and the places', as a vertical bar has them; a horizontal one swaps
            // them below. A stack is recorded the same way in either orientation: the horizontal
            // branch returned before it and drew a horizontal stack as bars overlapping at zero.
            if ((options.stacked || options.normalized) && !options.floating)
            {
                mark->derived = _stack_base(chart, mark);
                if (mark->derived)
                {
                    mark->derived_count = series.count;
                    _record_stacked_extent(mark, mark->derived);
                }
            }
            if (!mark->derived)
            {
                _record_extent(mark, !options.floating, options.floating);
                if (mark->has_extent && !options.floating)
                {
                    // a bar's length is its value, so its axis holds zero; a floating bar's length
                    // is its span, low to high, and an axis forced to zero squashed a range of
                    // temperatures into the top of the plot
                    mark->y_minimum = mark->y_minimum > 0.0 ? 0.0 : mark->y_minimum;
                    mark->y_maximum = mark->y_maximum < 0.0 ? 0.0 : mark->y_maximum;
                }
            }
            if (options.horizontal && mark->has_extent)
            {
                // The band is on **y** and the value on **x**, so the extent swaps too. Recording
                // it the other way round is what drew the bars against the wrong axis entirely.
                float64_t value_low = mark->y_minimum;
                float64_t value_high = mark->y_maximum;
                mark->y_minimum = 0.0;
                mark->y_maximum = (float64_t)(series.count ? series.count - 1 : 0);
                mark->x_minimum = value_low;
                mark->x_maximum = value_high;
            }
        }

        static void _draw_bar(builder_t builder, chart_t *chart, _chart_mark_t *mark, render_buffer_t buffer)
        {
            PYCO_UNUSED(builder);
            const series_t &series = mark->series;
            const bar_options_t &options = mark->options.bar;
            // Horizontal swaps which axis carries the band and which carries the value. Everything
            // below is written once against `band_scale` and `value_scale` rather than twice: a
            // second copy of the geometry is how the two drift.
            const scale_t &value_scale = options.horizontal ? chart->x : _chart_y(*chart, *mark);
            const scale_t &band_scale = options.horizontal ? _chart_y(*chart, *mark) : chart->x;
            float32_t band_extent = options.horizontal ? chart->plot.height : chart->plot.width;
            float32_t baseline = scale_project(value_scale, 0.0);
            float32_t fraction = options.width > 0.0f ? options.width : 0.8f;
            // the band width: a band scale's own, else the gap between two samples
            float32_t band = 0.0f;
            if (band_scale.kind == scale_kind_t::band)
            {
                scale_band_position(band_scale, 0, &band);
            }
            else if (series.count > 1)
            {
                band = fabsf(band_extent / (float32_t)series.count);
            }
            else
            {
                band = band_extent * 0.5f;
            }
            float32_t bar_width = band * fraction;
            // A group's size is only final once every bar has been recorded, which is why it is
            // read here and not there: the slot was stamped at record time, the count is the
            // frame's, and the two meet in the draw.
            uint32_t group_size = options.grouped ? chart->_frame.grouped_bars : 1;
            uint32_t group_slot = options.grouped ? mark->derived_count : 0;
            mark->group_size = group_size; // what the hit reads, so both ask the same question
            mark->group_slot = group_slot;
            if (group_size > 1)
            {
                bar_width = band * fraction / (float32_t)group_size;
            }
            bool stacked = (options.stacked || options.normalized) && mark->derived;
            color_t top_face = mark->color;
            top_face.r *= 0.82f;
            top_face.g *= 0.82f;
            top_face.b *= 0.82f;
            color_t side_face = mark->color;
            side_face.r *= 0.65f;
            side_face.g *= 0.65f;
            side_face.b *= 0.65f;
            for (uint32_t index = 0; index < series.count; index++)
            {
                chart_sample_t sample = {};
                if (!_series_sample(series, index, &sample) || !isfinite(sample.y))
                {
                    continue;
                }
                float32_t centre = band_scale.kind == scale_kind_t::band
                                       ? scale_band_position(band_scale, index, nullptr) + band * 0.5f
                                       : scale_project(band_scale, options.horizontal ? (float64_t)index : sample.x);
                float32_t from = options.floating ? scale_project(value_scale, sample.low) : baseline;
                float32_t to = options.floating ? scale_project(value_scale, sample.high) : scale_project(value_scale, sample.y);
                if (stacked)
                {
                    float64_t base = 0.0;
                    float64_t top = 0.0;
                    _stacked_pair(*chart, *mark, index, options.normalized, &base, &top);
                    from = scale_project(value_scale, base);
                    to = scale_project(value_scale, top);
                }
                float32_t top = from < to ? from : to;
                float32_t height = fabsf(to - from);
                float32_t group_offset = group_size > 1 ? ((float32_t)group_slot - (float32_t)(group_size - 1) * 0.5f) * bar_width : 0.0f;
                rectangle_t rectangle = options.horizontal
                                            ? rectangle_t{top, centre + group_offset - bar_width * 0.5f, height, bar_width}
                                            : rectangle_t{centre + group_offset - bar_width * 0.5f, top, bar_width, height};
                // The extrusion. The bar's height is exactly what the scale says and the top face
                // is drawn ABOVE it rather than the bar being shortened to make room, so two equal
                // values are two equal front faces wherever they sit.
                if (options.depth > 0.0f)
                {
                    float32_t depth = options.depth;
                    vector2_t top_quad[4] = {{rectangle.x, rectangle.y},
                                             {rectangle.x + depth, rectangle.y - depth},
                                             {rectangle.x + rectangle.width + depth, rectangle.y - depth},
                                             {rectangle.x + rectangle.width, rectangle.y}};
                    vector2_t side_quad[4] = {{rectangle.x + rectangle.width, rectangle.y},
                                              {rectangle.x + rectangle.width + depth, rectangle.y - depth},
                                              {rectangle.x + rectangle.width + depth, rectangle.y + rectangle.height - depth},
                                              {rectangle.x + rectangle.width, rectangle.y + rectangle.height}};
                    add_convex(buffer, side_quad, 4, solid(side_face));
                    add_convex(buffer, top_quad, 4, solid(top_face));
                }
                style_t style = {};
                style.fill = solid(mark->color);
                if (options.corner_radius.set)
                {
                    // The bar's free end is rounded, and only that: its value's end, away from the
                    // baseline - right of a horizontal bar, under a negative one - both ends of a
                    // floating bar, and in a stack the end of its last layer alone, the layers under
                    // it meeting square. The top two corners were rounded whatever the bar was, so a
                    // horizontal bar's value end had one round corner and one square.
                    length_t radius = options.corner_radius;
                    bool free_end = true;
                    if (stacked)
                    {
                        float64_t value = _series_read(series, series.y, index);
                        float64_t raw_top = mark->derived[index] + (isfinite(value) ? value : 0.0);
                        float64_t total = index < chart->_frame.stack_length && chart->_frame.stack ? chart->_frame.stack[index] : raw_top;
                        free_end = fabs(raw_top - total) <= 1.0e-9 * (fabs(total) > 1.0 ? fabs(total) : 1.0);
                    }
                    bool towards_start = to < from; // the value's end is at the smaller coordinate
                    if (options.floating)
                    {
                        style.corner_radius = {radius, radius, radius, radius};
                    }
                    else if (free_end && options.horizontal)
                    {
                        style.corner_radius = towards_start ? corners_t{radius, {}, {}, radius} : corners_t{{}, radius, radius, {}};
                    }
                    else if (free_end)
                    {
                        style.corner_radius = towards_start ? corners_t{radius, radius, {}, {}} : corners_t{{}, {}, radius, radius};
                    }
                }
                add_rect(buffer, rectangle, style);
            }
        }

        // ---- scatter -------------------------------------------------------------------------

        void chart_scatter(builder_t builder, chart_t *chart, const series_t &series, const scatter_options_t &options)
        {
            _chart_mark_t *mark = _chart_record(builder, chart, _mark_kind_t::scatter, series, options.style.label, options.style.color);
            if (!mark)
            {
                return;
            }
            _apply_style(mark, options.style);
            mark->options.scatter = options;
            _record_extent(mark, true, false);
        }

        static void _draw_scatter(builder_t builder, chart_t *chart, _chart_mark_t *mark, render_buffer_t buffer)
        {
            const series_t &series = mark->series;
            const scatter_options_t &options = mark->options.scatter;
            float32_t base_size = options.size > 0.0f ? options.size : CHART_DEFAULT_MARKER;
            float32_t minimum_size = options.minimum_size > 0.0f ? options.minimum_size : 4.0f;
            float32_t maximum_size = options.maximum_size > 0.0f ? options.maximum_size : 24.0f;
            float64_t size_low = 0.0;
            float64_t size_high = 1.0;
            if (options.size_channel)
            {
                series_extent(series, series.size, &size_low, &size_high);
            }
            float64_t color_low = options.color_minimum;
            float64_t color_high = options.color_maximum;
            if (options.color_channel && color_low == color_high)
            {
                series_extent(series, series.color, &color_low, &color_high);
            }
            // The outline is drawn in the plot's ground, which is what separates two markers lying
            // over each other. It was the series' color - the fill itself unless a color channel was
            // on, so a plain scatter's outline was not there to be seen, and a channel's markers were
            // all ringed in the color of a series.
            color_t outline = _chart_ground(builder, merge_style(chart->_frame.options.box.style, chart->_frame.options.style));
            for (uint32_t index = 0; index < series.count; index++)
            {
                chart_sample_t sample = {};
                if (!_series_sample(series, index, &sample) || !isfinite(sample.y) || !isfinite(sample.x))
                {
                    continue;
                }
                float64_t x = chart->x.kind == scale_kind_t::time ? (float64_t)sample.nanoseconds : sample.x;
                vector2_t at = _chart_project(*chart, *mark, x, sample.y);
                float32_t size = base_size;
                if (options.size_channel && size_high > size_low)
                {
                    // the value drives the marker's AREA, never its radius: a radius mapping makes
                    // a value of 4 look sixteen times a value of 1
                    float64_t t = (sample.size - size_low) / (size_high - size_low);
                    t = t < 0.0 ? 0.0 : (t > 1.0 ? 1.0 : t);
                    float64_t area_low = (float64_t)minimum_size * minimum_size;
                    float64_t area_high = (float64_t)maximum_size * maximum_size;
                    size = (float32_t)sqrt(area_low + t * (area_high - area_low));
                }
                color_t color = mark->color;
                if (options.color_channel && color_high > color_low)
                {
                    color = _chart_channel_color(context(builder), options.diverging, sample.color, color_low, color_high);
                }
                _draw_marker(buffer, options.shape, at, size, color, options.outline, outline);
            }
        }

        // ---- statistics the marks own -----------------------------------------------------------
        // A few lines each, belonging to the mark that needs them. pyco base has no statistics module
        // and this does not start one: a regression, a smoothing filter or a confidence band is the
        // app's, computed by it and drawn as an ordinary series.

        static void _sort_ascending(float64_t *values, uint32_t count)
        {
            // insertion sort over a shell gap sequence: no allocation, no recursion, and the
            // samples a box plot is built from are hundreds rather than millions
            for (uint32_t gap = count / 2; gap > 0; gap /= 2)
            {
                for (uint32_t index = gap; index < count; index++)
                {
                    float64_t value = values[index];
                    uint32_t at = index;
                    while (at >= gap && values[at - gap] > value)
                    {
                        values[at] = values[at - gap];
                        at -= gap;
                    }
                    values[at] = value;
                }
            }
        }

        // The linear-interpolation quantile (R's type 7, and what every plotting library uses),
        // which is exact for an even count rather than picking one of the two middle samples.
        static float64_t _quantile(const float64_t *sorted, uint32_t count, float64_t fraction)
        {
            if (count == 0)
            {
                return 0.0;
            }
            if (count == 1)
            {
                return sorted[0];
            }
            float64_t position = fraction * (float64_t)(count - 1);
            uint32_t low = (uint32_t)position;
            uint32_t high = low + 1 < count ? low + 1 : count - 1;
            float64_t t = position - (float64_t)low;
            return sorted[low] + (sorted[high] - sorted[low]) * t;
        }

        static uint32_t _freedman_diaconis(const series_t &series, float64_t low, float64_t high)
        {
            uint32_t count = series.count;
            if (count < 4 || high <= low)
            {
                return count < 1 ? 1 : (count < 8 ? count : 8);
            }
            float64_t *sorted = allocate_array<float64_t>(allocator_temporary(), count);
            if (!sorted)
            {
                return 16;
            }
            uint32_t valid = 0;
            for (uint32_t index = 0; index < count; index++)
            {
                float64_t value = _series_read(series, series.y, index);
                if (isfinite(value))
                {
                    sorted[valid++] = value;
                }
            }
            if (valid < 4)
            {
                return 8;
            }
            _sort_ascending(sorted, valid);
            float64_t spread = _quantile(sorted, valid, 0.75) - _quantile(sorted, valid, 0.25);
            if (spread <= 0.0)
            {
                return 16;
            }
            float64_t width = 2.0 * spread / cbrt((float64_t)valid);
            uint32_t bins = width > 0.0 ? (uint32_t)((high - low) / width + 0.5) : 16;
            return bins < 1 ? 1 : (bins > 256 ? 256 : bins);
        }

        // ---- the rest, recording ---------------------------------------------------------------

        void chart_histogram(builder_t builder, chart_t *chart, const series_t &series, const histogram_options_t &options)
        {
            _chart_mark_t *mark = _chart_record(builder, chart, _mark_kind_t::histogram, series, options.style.label, options.style.color);
            if (!mark)
            {
                return;
            }
            _apply_style(mark, options.style);
            mark->options.histogram = options;
            // The bins are counted **here**, not in the draw: the y axis is fitted to the counts,
            // so a draw-time binning would fit the axis to a frame-old answer. They depend only on
            // the series and the options, never on the scales, so there is nothing to wait for.
            float64_t low = 0.0;
            float64_t high = 0.0;
            if (!series_extent(series, series.y, &low, &high) || series.count == 0)
            {
                return;
            }
            if (options.minimum != options.maximum)
            {
                low = options.minimum;
                high = options.maximum;
            }
            uint32_t bins = options.bins;
            if (!bins && options.bin_width > 0.0)
            {
                bins = (uint32_t)((high - low) / options.bin_width + 0.5);
            }
            if (!bins)
            {
                // Freedman-Diaconis: 2 * IQR / cbrt(n), which survives a skewed sample where
                // Sturges' rule - a function of the count alone - does not
                bins = _freedman_diaconis(series, low, high);
            }
            bins = bins < 1 ? 1 : (bins > 512 ? 512 : bins);
            mark->derived = allocate_array<float64_t>(allocator_temporary(), bins);
            if (!mark->derived)
            {
                return;
            }
            mark->derived_count = bins;
            mark->derived_low = low;
            mark->derived_high = high;
            float64_t span = high - low;
            for (uint32_t index = 0; index < series.count; index++)
            {
                float64_t value = _series_read(series, series.y, index);
                if (!isfinite(value) || value < low || value > high)
                {
                    continue;
                }
                uint32_t bin = span > 0.0 ? (uint32_t)((value - low) / span * (float64_t)bins) : 0;
                bin = bin >= bins ? bins - 1 : bin;
                mark->derived[bin] += 1.0;
            }
            if (options.cumulative)
            {
                for (uint32_t index = 1; index < bins; index++)
                {
                    mark->derived[index] += mark->derived[index - 1];
                }
            }
            if (options.density && span > 0.0)
            {
                float64_t width = span / (float64_t)bins;
                for (uint32_t index = 0; index < bins; index++)
                {
                    mark->derived[index] /= (float64_t)series.count * width;
                }
            }
            float64_t tallest = 0.0;
            for (uint32_t index = 0; index < bins; index++)
            {
                tallest = mark->derived[index] > tallest ? mark->derived[index] : tallest;
            }
            mark->has_extent = true;
            mark->x_minimum = low;
            mark->x_maximum = high;
            mark->y_minimum = 0.0;
            mark->y_maximum = tallest > 0.0 ? tallest : 1.0;
        }

        void chart_candlestick(builder_t builder, chart_t *chart, const series_t &series, const candlestick_options_t &options)
        {
            _chart_mark_t *mark = _chart_record(builder, chart, _mark_kind_t::candlestick, series, options.style.label, options.style.color);
            if (!mark)
            {
                return;
            }
            _apply_style(mark, options.style);
            mark->options.candlestick = options;
            _record_extent(mark, true, true);
            // the body's other end is its own channel, so the extent has to take it in: a period
            // whose open is its high would otherwise be drawn outside the axis
            float64_t low = 0.0;
            float64_t high = 0.0;
            if (mark->has_extent && series_extent(series, series.open, &low, &high))
            {
                mark->y_minimum = low < mark->y_minimum ? low : mark->y_minimum;
                mark->y_maximum = high > mark->y_maximum ? high : mark->y_maximum;
            }
        }

        void chart_box(builder_t builder, chart_t *chart, const series_t &series, const box_options_t &options)
        {
            _chart_mark_t *mark = _chart_record(builder, chart, _mark_kind_t::box, series, options.style.label, options.style.color);
            if (!mark)
            {
                return;
            }
            _apply_style(mark, options.style);
            mark->options.box = options;
            // the five numbers, computed here because the axis is fitted to the whiskers and the
            // outliers rather than to the samples
            if (series.count == 0)
            {
                return;
            }
            float64_t *sorted = allocate_array<float64_t>(allocator_temporary(), series.count);
            if (!sorted)
            {
                return;
            }
            uint32_t valid = 0;
            for (uint32_t index = 0; index < series.count; index++)
            {
                float64_t value = _series_read(series, series.y, index);
                if (isfinite(value))
                {
                    sorted[valid++] = value;
                }
            }
            if (!valid)
            {
                return;
            }
            _sort_ascending(sorted, valid);
            mark->derived = allocate_array<float64_t>(allocator_temporary(), 5);
            if (!mark->derived)
            {
                return;
            }
            mark->derived_count = 5;
            float64_t quartile_low = _quantile(sorted, valid, 0.25);
            float64_t median = _quantile(sorted, valid, 0.5);
            float64_t quartile_high = _quantile(sorted, valid, 0.75);
            float64_t reach = (options.whisker_factor > 0.0f ? (float64_t)options.whisker_factor : 1.5) * (quartile_high - quartile_low);
            float64_t whisker_low = sorted[0];
            float64_t whisker_high = sorted[valid - 1];
            for (uint32_t index = 0; index < valid; index++)
            {
                if (sorted[index] >= quartile_low - reach)
                {
                    whisker_low = sorted[index];
                    break;
                }
            }
            for (uint32_t index = valid; index > 0; index--)
            {
                if (sorted[index - 1] <= quartile_high + reach)
                {
                    whisker_high = sorted[index - 1];
                    break;
                }
            }
            mark->derived[0] = whisker_low;
            mark->derived[1] = quartile_low;
            mark->derived[2] = median;
            mark->derived[3] = quartile_high;
            mark->derived[4] = whisker_high;
            mark->has_extent = true;
            mark->x_minimum = 0.0;
            mark->x_maximum = 1.0;
            mark->y_minimum = options.no_outliers ? whisker_low : sorted[0];
            mark->y_maximum = options.no_outliers ? whisker_high : sorted[valid - 1];
        }

        void chart_heatmap(builder_t builder, chart_t *chart, const series_t &series, const heatmap_options_t &options)
        {
            _chart_mark_t *mark = _chart_record(builder, chart, _mark_kind_t::heatmap, series, options.style.label, options.style.color);
            if (!mark)
            {
                return;
            }
            _apply_style(mark, options.style);
            mark->options.heatmap = options;
            mark->has_extent = true;
            mark->x_minimum = 0.0;
            mark->x_maximum = (float64_t)(options.columns ? options.columns - 1 : 0);
            mark->y_minimum = 0.0;
            mark->y_maximum = (float64_t)(options.rows ? options.rows - 1 : 0);
        }

        float64_t _gantt_row(const series_t &series, uint32_t index, const chart_sample_t &sample)
        {
            return _series_carries(series, series.y) ? sample.y : (float64_t)index;
        }

        // A gantt sample's interval and row, or false for one that draws no bar: no sample, or an end
        // or a row that is not finite. The fit, the drawing and the pick all ask this, so a bar the
        // fit has not seen is never drawn - the error bar's rule.
        static bool _gantt_place(const series_t &series, uint32_t index, chart_sample_t *sample, float64_t *row)
        {
            *sample = {};
            if (!_series_sample(series, index, sample) || !isfinite(sample->low) || !isfinite(sample->high))
            {
                return false;
            }
            *row = _gantt_row(series, index, *sample);
            return isfinite(*row);
        }

        void chart_gantt(builder_t builder, chart_t *chart, const series_t &series, const gantt_options_t &options)
        {
            _chart_mark_t *mark = _chart_record(builder, chart, _mark_kind_t::gantt, series, options.style.label, options.style.color);
            if (!mark)
            {
                return;
            }
            _apply_style(mark, options.style);
            mark->options.gantt = options;
            // A gantt's x is an interval per row, low to high, and its y the rows - padded by half a
            // row either side, so the first and the last bars are whole on a value axis, where they
            // stood on the plot's own edges, half outside it; a band axis counts the same rows. One
            // pass over the bars as the drawing places them: the rows were the `y` channel's extent
            // asked of its memory, so a callback series - whose rows are its samples' `y` - was
            // fitted to rows 0 to count - 1 whatever rows its bars were on.
            bool any = false;
            float64_t first = 0.0;
            float64_t last = 0.0;
            for (uint32_t index = 0; index < series.count; index++)
            {
                chart_sample_t sample = {};
                float64_t row = 0.0;
                if (!_gantt_place(series, index, &sample, &row))
                {
                    continue;
                }
                float64_t from = sample.low < sample.high ? sample.low : sample.high;
                float64_t to = sample.low < sample.high ? sample.high : sample.low;
                mark->x_minimum = !any || from < mark->x_minimum ? from : mark->x_minimum;
                mark->x_maximum = !any || to > mark->x_maximum ? to : mark->x_maximum;
                first = !any || row < first ? row : first;
                last = !any || row > last ? row : last;
                any = true;
            }
            if (!any)
            {
                return;
            }
            mark->has_extent = true;
            mark->y_minimum = first - 0.5;
            mark->y_maximum = last + 0.5;
        }

        _gantt_geometry_t _gantt_geometry(const chart_t &chart, const _chart_mark_t &mark, uint32_t index)
        {
            _gantt_geometry_t out = {};
            chart_sample_t sample = {};
            float64_t row = 0.0;
            if (!_gantt_place(mark.series, index, &sample, &row))
            {
                return out;
            }
            const scale_t &vertical = _chart_y(chart, mark);
            float32_t fraction = mark.options.gantt.height > 0.0f ? mark.options.gantt.height : 0.6f;
            if (vertical.kind == scale_kind_t::band)
            {
                float32_t band = 0.0f;
                float32_t start = scale_band_position(vertical, (uint32_t)(row < 0.0 ? 0.0 : row + 0.5), &band);
                out.centre = start + band * 0.5f;
                out.height = band * fraction;
            }
            else
            {
                out.centre = scale_project(vertical, row);
                out.height = fabsf(scale_project(vertical, row + 1.0) - out.centre) * fraction;
            }
            bool time = chart.x.kind == scale_kind_t::time;
            out.from = time ? scale_project_time(chart.x, (int64_t)sample.low) : scale_project(chart.x, sample.low);
            out.to = time ? scale_project_time(chart.x, (int64_t)sample.high) : scale_project(chart.x, sample.high);
            if (out.to < out.from)
            {
                float32_t swap = out.from;
                out.from = out.to;
                out.to = swap;
            }
            out.valid = isfinite(out.from) && isfinite(out.to) && isfinite(out.centre) && isfinite(out.height);
            out.sample = sample;
            return out;
        }

        bool _error_bar_ends(const error_bars_options_t &options, const chart_sample_t &sample, float64_t *low, float64_t *high)
        {
            *low = options.relative ? sample.y - sample.low : sample.low;
            *high = options.relative ? sample.y + sample.high : sample.high;
            return isfinite(*low) && isfinite(*high);
        }

        float32_t _error_bar_place(const chart_t &chart, const _chart_mark_t &mark, uint32_t index, const chart_sample_t &sample)
        {
            // On a **band** axis the bar this decorates is at the band's centre, not at the sample's
            // x - which is where they were drawn, so every whisker stood between two bars rather than
            // on one. A decoration has to agree with what it decorates.
            bool horizontal = mark.options.error_bars.horizontal;
            const scale_t &place = horizontal ? _chart_y(chart, mark) : chart.x;
            if (place.kind == scale_kind_t::band)
            {
                float32_t band = 0.0f;
                return scale_band_position(place, index, &band) + band * 0.5f;
            }
            if (horizontal)
            {
                return scale_project(place, (float64_t)index);
            }
            if (place.kind == scale_kind_t::time)
            {
                return scale_project_time(place, sample.nanoseconds);
            }
            return scale_project(place, sample.x);
        }

        vector2_t _error_bar_point(const chart_t &chart, const _chart_mark_t &mark, uint32_t index, const chart_sample_t &sample)
        {
            float32_t place = _error_bar_place(chart, mark, index, sample);
            if (mark.options.error_bars.horizontal)
            {
                return {scale_project(chart.x, sample.y), place};
            }
            return {place, scale_project(_chart_y(chart, mark), sample.y)};
        }

        void chart_error_bars(builder_t builder, chart_t *chart, const series_t &series, const error_bars_options_t &options)
        {
            _chart_mark_t *mark = _chart_record(builder, chart, _mark_kind_t::error_bars, series, options.style.label, options.style.color);
            if (!mark)
            {
                return;
            }
            _apply_style(mark, options.style);
            mark->options.error_bars = options;
            // The extent is the bars' ends and nothing else - the sample's own y is not drawn - on
            // the axis the error is on, and the places they stand on the other: the swap a
            // horizontal bar makes, its value along x and its index down y.
            float64_t value_low = 0.0;
            float64_t value_high = 0.0;
            bool found = false;
            for (uint32_t index = 0; index < series.count; index++)
            {
                chart_sample_t sample = {};
                float64_t low = 0.0;
                float64_t high = 0.0;
                if (!_series_sample(series, index, &sample) || !isfinite(sample.y) || !_error_bar_ends(options, sample, &low, &high))
                {
                    continue;
                }
                float64_t smaller = low < high ? low : high;
                float64_t larger = low < high ? high : low;
                value_low = found && value_low < smaller ? value_low : smaller;
                value_high = found && value_high > larger ? value_high : larger;
                found = true;
            }
            if (!found)
            {
                return;
            }
            float64_t place_low = 0.0;
            float64_t place_high = (float64_t)(series.count - 1);
            if (!options.horizontal && !series_extent(series, series.x, &place_low, &place_high))
            {
                place_low = 0.0;
                place_high = (float64_t)(series.count - 1);
            }
            mark->has_extent = true;
            mark->x_minimum = options.horizontal ? value_low : place_low;
            mark->x_maximum = options.horizontal ? value_high : place_high;
            mark->y_minimum = options.horizontal ? place_low : value_low;
            mark->y_maximum = options.horizontal ? place_high : value_high;
        }

        void chart_reference(builder_t builder, chart_t *chart, const reference_options_t &options)
        {
            // A reference takes **no palette slot**: it is an annotation on the data, not one more
            // series, and letting it take one shifts every series after it - a histogram declared
            // after its own mean line came out in the second color, which reads as a different
            // series. Unset, it is drawn in the muted text color, which is what an annotation is.
            color_t color = options.style.color.a > 0.0f ? options.style.color : theme(builder).text_muted;
            _chart_mark_t *mark = _chart_record(builder, chart, _mark_kind_t::reference, {}, options.style.label, color);
            if (!mark)
            {
                return;
            }
            _apply_style(mark, options.style);
            mark->options.reference = options;
            // a reference line does not widen the domain: it is an annotation on the data, and a
            // threshold far outside it must not squash what is being read
        }

        void chart_pie(builder_t builder, chart_t *chart, const series_t &series, const pie_options_t &options)
        {
            _chart_mark_t *mark = _chart_record(builder, chart, _mark_kind_t::pie, series, options.style.label, options.style.color);
            if (!mark)
            {
                return;
            }
            _apply_style(mark, options.style);
            mark->options.pie = options;
        }

        // ---- histogram, candlestick, box, heatmap, gantt, error bars, reference ------------------

        static void _draw_histogram(chart_t *chart, _chart_mark_t *mark, render_buffer_t buffer)
        {
            if (!mark->derived || mark->derived_count == 0)
            {
                return;
            }
            const scale_t &vertical = _chart_y(*chart, *mark);
            float32_t baseline = scale_project(vertical, 0.0);
            float64_t width = (mark->derived_high - mark->derived_low) / (float64_t)mark->derived_count;
            for (uint32_t bin = 0; bin < mark->derived_count; bin++)
            {
                float64_t from = mark->derived_low + width * (float64_t)bin;
                float32_t left = scale_project(chart->x, from);
                float32_t right = scale_project(chart->x, from + width);
                float32_t top = scale_project(vertical, mark->derived[bin]);
                // a hairline between the bars, so a histogram reads as bins rather than as an area
                add_rect(buffer, {left, top, right - left > 1.0f ? right - left - 1.0f : right - left, baseline - top}, {.fill = solid(mark->color)});
            }
        }

        static void _draw_candlestick(builder_t builder, chart_t *chart, _chart_mark_t *mark, render_buffer_t buffer)
        {
            const series_t &series = mark->series;
            const candlestick_options_t &options = mark->options.candlestick;
            const theme_t &tokens = theme(builder);
            // direction picks the color, which is why the style's own is ignored here
            color_t up = options.up.a > 0.0f ? options.up : tokens.success;
            color_t down = options.down.a > 0.0f ? options.down : tokens.error;
            const scale_t &vertical = _chart_y(*chart, *mark);
            float32_t fraction = options.width > 0.0f ? options.width : 0.7f;
            float32_t pitch = series.count > 1 ? chart->plot.width / (float32_t)series.count : chart->plot.width * 0.5f;
            float32_t body = pitch * fraction;
            for (uint32_t index = 0; index < series.count; index++)
            {
                chart_sample_t sample = {};
                if (!_series_sample(series, index, &sample))
                {
                    continue;
                }
                // five numbers a period: x is when, `open` and y the body, low and high the wick
                float64_t open = sample.open;
                float64_t close = sample.y;
                float32_t centre = chart->x.kind == scale_kind_t::band
                                       ? scale_band_position(chart->x, index, nullptr) + pitch * 0.5f
                                       : (chart->x.kind == scale_kind_t::time ? scale_project_time(chart->x, sample.nanoseconds) : scale_project(chart->x, sample.x));
                bool rising = close >= open;
                color_t color = rising ? up : down;
                vector2_t wick[2] = {{centre, scale_project(vertical, sample.high)}, {centre, scale_project(vertical, sample.low)}};
                add_stroke(buffer, wick, 2, {.width = pixels(1), .paint = solid(color)});
                float32_t top = scale_project(vertical, rising ? close : open);
                float32_t bottom = scale_project(vertical, rising ? open : close);
                float32_t height = bottom - top;
                height = height < 1.0f ? 1.0f : height; // a doji is still a line, not nothing
                rectangle_t rectangle = {centre - body * 0.5f, top, body, height};
                if (options.bars)
                {
                    vector2_t open_tick[2] = {{centre - body * 0.5f, scale_project(vertical, open)}, {centre, scale_project(vertical, open)}};
                    vector2_t close_tick[2] = {{centre, scale_project(vertical, close)}, {centre + body * 0.5f, scale_project(vertical, close)}};
                    add_stroke(buffer, open_tick, 2, {.width = pixels(1), .paint = solid(color)});
                    add_stroke(buffer, close_tick, 2, {.width = pixels(1), .paint = solid(color)});
                }
                else if (rising && options.hollow_up)
                {
                    add_rect(buffer, rectangle, {.border = solid(color), .border_width = pixels(1)});
                }
                else
                {
                    add_rect(buffer, rectangle, {.fill = solid(color)});
                }
            }
        }

        static void _draw_box(chart_t *chart, _chart_mark_t *mark, render_buffer_t buffer)
        {
            if (!mark->derived || mark->derived_count < 5)
            {
                return;
            }
            const box_options_t &options = mark->options.box;
            const scale_t &vertical = _chart_y(*chart, *mark);
            float32_t fraction = options.width > 0.0f ? options.width : 0.6f;
            float32_t pitch = chart->x.kind == scale_kind_t::band ? 0.0f : chart->plot.width;
            if (chart->x.kind == scale_kind_t::band)
            {
                scale_band_position(chart->x, mark->index, &pitch);
            }
            float32_t centre = chart->x.kind == scale_kind_t::band ? scale_band_position(chart->x, mark->index, nullptr) + pitch * 0.5f
                                                                   : chart->plot.x + chart->plot.width * 0.5f;
            float32_t width = (chart->x.kind == scale_kind_t::band ? pitch : chart->plot.width * 0.3f) * fraction;
            float32_t whisker_low = scale_project(vertical, mark->derived[0]);
            float32_t quartile_low = scale_project(vertical, mark->derived[1]);
            float32_t median = scale_project(vertical, mark->derived[2]);
            float32_t quartile_high = scale_project(vertical, mark->derived[3]);
            float32_t whisker_high = scale_project(vertical, mark->derived[4]);
            vector2_t spine[2] = {{centre, whisker_high}, {centre, whisker_low}};
            add_stroke(buffer, spine, 2, {.width = pixels(1), .paint = solid(mark->color)});
            for (uint32_t end = 0; end < 2; end++)
            {
                float32_t at = end ? whisker_low : whisker_high;
                vector2_t cap[2] = {{centre - width * 0.3f, at}, {centre + width * 0.3f, at}};
                add_stroke(buffer, cap, 2, {.width = pixels(1), .paint = solid(mark->color)});
            }
            color_t fill = mark->color;
            fill.a *= 0.35f;
            if (options.notched)
            {
                // The median's 95 % confidence interval, +-1.58 * IQR / sqrt(n) - Chambers' rule,
                // which is what every notched box plot uses. Two boxes whose notches do not overlap
                // differ in median at about that confidence, which is the whole point of the shape.
                float64_t interval = 1.58 * (mark->derived[3] - mark->derived[1]) / sqrt((float64_t)(mark->series.count ? mark->series.count : 1));
                float32_t notch_top = scale_project(vertical, mark->derived[2] + interval);
                float32_t notch_bottom = scale_project(vertical, mark->derived[2] - interval);
                // The two sides at the same five heights - the hinges, the notch's two ends and the
                // median, where the notch pinches the box to half its width - so the fill is one
                // ribbon, right side against left: four trapezoids, hard where two meet and
                // feathered only on the box's own outline. It was two convex "halves" that were a
                // top and a bottom, each closed by a diagonal from the median to the box's left
                // corner, which left a wedge of the left side unfilled; and the outline had no left
                // notch-top, so the notch was only ever cut on the right.
                const float32_t heights[5] = {quartile_high, notch_top, median, notch_bottom, quartile_low};
                const float32_t reaches[5] = {width * 0.5f, width * 0.5f, width * 0.25f, width * 0.5f, width * 0.5f};
                vector2_t right_side[5];
                vector2_t left_side[5];
                vector2_t loop[10];
                for (uint32_t level = 0; level < 5; level++)
                {
                    right_side[level] = {centre + reaches[level], heights[level]};
                    left_side[level] = {centre - reaches[level], heights[level]};
                    loop[level] = right_side[level];    // down the right side
                    loop[9 - level] = left_side[level]; // and back up the left
                }
                add_ribbon(buffer, right_side, left_side, 5, solid(fill));
                add_stroke(buffer, loop, 10, {.width = pixels(1), .paint = solid(mark->color), .closed = true});
            }
            else
            {
                add_rect(buffer, {centre - width * 0.5f, quartile_high, width, quartile_low - quartile_high},
                         {.fill = solid(fill), .border = solid(mark->color), .border_width = pixels(1)});
            }
            vector2_t median_line[2] = {{centre - width * 0.5f, median}, {centre + width * 0.5f, median}};
            add_stroke(buffer, median_line, 2, {.width = points(2.0f), .paint = solid(mark->color)});
            if (!options.no_outliers)
            {
                const series_t &series = mark->series;
                for (uint32_t index = 0; index < series.count; index++)
                {
                    float64_t value = _series_read(series, series.y, index);
                    if (!isfinite(value) || (value >= mark->derived[0] && value <= mark->derived[4]))
                    {
                        continue;
                    }
                    _draw_marker(buffer, options.outlier_shape, {centre, scale_project(vertical, value)}, 5.0f, mark->color, 0.0f, {});
                }
            }
        }

        // The decimals a cell's number wants: from the ladder step over the range, never from the
        // value - the same rule an axis label follows, and for the same reason.
        static uint32_t _heatmap_decimals(float64_t low, float64_t high)
        {
            scale_t ladder = scale_nice(scale_linear(low, high, 0.0f, 1.0f), 4);
            return scale_label_decimals((ladder.domain_maximum - ladder.domain_minimum) / 4.0);
        }

        static void _draw_heatmap(builder_t builder, chart_t *chart, _chart_mark_t *mark, render_buffer_t buffer)
        {
            const series_t &series = mark->series;
            const heatmap_options_t &options = mark->options.heatmap;
            if (!options.columns || !options.rows)
            {
                return;
            }
            float64_t low = options.minimum;
            float64_t high = options.maximum;
            if (low == high)
            {
                series_extent(series, series.y, &low, &high);
            }
            float32_t cell_width = chart->plot.width / (float32_t)options.columns;
            float32_t cell_height = chart->plot.height / (float32_t)options.rows;
            float32_t gap = options.gap;
            for (uint32_t row = 0; row < options.rows; row++)
            {
                for (uint32_t column = 0; column < options.columns; column++)
                {
                    uint32_t index = row * options.columns + column;
                    if (index >= series.count)
                    {
                        continue;
                    }
                    float64_t value = _series_read(series, series.y, index);
                    if (!isfinite(value))
                    {
                        continue;
                    }
                    color_t color = _chart_channel_color(context(builder), options.diverging, value, low, high);
                    rectangle_t cell = {chart->plot.x + cell_width * (float32_t)column + gap * 0.5f,
                                        chart->plot.y + cell_height * (float32_t)row + gap * 0.5f,
                                        cell_width - gap, cell_height - gap};
                    add_rect(buffer, cell, {.fill = solid(color)});
                    if (options.values)
                    {
                        // The number in the cell **where it fits**, in whichever of black or white
                        // reads against the cell's own color - the ramp runs dark to light, so one
                        // ink cannot serve both ends. Perceived lightness rather than a mean of the
                        // channels: green carries most of it and blue almost none.
                        char text[32];
                        scale_format_value(text, sizeof(text), value, _heatmap_decimals(low, high), false);
                        pyco::text::text_style_t style = {};
                        style.face = face(builder);
                        style.pixel_size = font_size(builder) * 0.85f * scale(builder);
                        pyco::text::context_t text_context = ui::text_context(context(builder));
                        vector2_t size = pyco::text::measure(text_context, style, string(text));
                        if (size.x / scale(builder) < cell.width - 4.0f && size.y / scale(builder) < cell.height)
                        {
                            float32_t lightness = 0.2126f * color.r + 0.7152f * color.g + 0.0722f * color.b;
                            color_t ink = lightness > 0.55f ? color_t{0.0f, 0.0f, 0.0f, 0.85f} : color_t{1.0f, 1.0f, 1.0f, 0.9f};
                            pyco::text::paragraph_t paragraph =
                                pyco::text::layout(text_context, style, string(text), {}, allocator_temporary());
                            add_text(buffer, paragraph,
                                     {cell.x + (cell.width - size.x / scale(builder)) * 0.5f,
                                      cell.y + (cell.height - size.y / scale(builder)) * 0.5f},
                                     solid(ink));
                        }
                    }
                }
            }
        }

        static void _draw_gantt(builder_t builder, chart_t *chart, _chart_mark_t *mark, render_buffer_t buffer)
        {
            const gantt_options_t &options = mark->options.gantt;
            for (uint32_t index = 0; index < mark->series.count; index++)
            {
                _gantt_geometry_t geometry = _gantt_geometry(*chart, *mark, index);
                if (!geometry.valid)
                {
                    continue;
                }
                style_t style = {};
                // the `color` channel picks a palette entry per bar, which it was declared to do and
                // was read by nothing: every task came out in the series' one color
                color_t color = mark->color;
                if (options.color_channel && isfinite(geometry.sample.color) && geometry.sample.color >= 0.0)
                {
                    color = chart_series_color(context(builder), (uint32_t)geometry.sample.color, nullptr);
                }
                style.fill = solid(color);
                if (options.corner_radius.set)
                {
                    style.corner_radius = {options.corner_radius, options.corner_radius, options.corner_radius, options.corner_radius};
                }
                add_rect(buffer, {geometry.from, geometry.centre - geometry.height * 0.5f, geometry.to - geometry.from, geometry.height}, style);
            }
        }

        static void _draw_error_bars(chart_t *chart, _chart_mark_t *mark, render_buffer_t buffer)
        {
            const series_t &series = mark->series;
            const error_bars_options_t &options = mark->options.error_bars;
            // A horizontal error bar is the swap a horizontal bar makes - the value and its error
            // along x, the place down y - so error bars over horizontal bars take the bars' own
            // series, as error bars over vertical ones do. Written once against the two scales
            // rather than twice, the bar's own rule.
            const scale_t &value_scale = options.horizontal ? chart->x : _chart_y(*chart, *mark);
            float32_t cap = options.width > 0.0f ? options.width : 6.0f;
            float32_t thickness = options.thickness > 0.0f ? options.thickness : 1.0f;
            for (uint32_t index = 0; index < series.count; index++)
            {
                chart_sample_t sample = {};
                float64_t low = 0.0;
                float64_t high = 0.0;
                if (!_series_sample(series, index, &sample) || !isfinite(sample.y) || !_error_bar_ends(options, sample, &low, &high))
                {
                    continue;
                }
                float32_t at = _error_bar_place(*chart, *mark, index, sample);
                float32_t from = scale_project(value_scale, low);
                float32_t to = scale_project(value_scale, high);
                vector2_t spine[2] = {{at, from}, {at, to}};
                if (options.horizontal)
                {
                    spine[0] = {from, at};
                    spine[1] = {to, at};
                }
                add_stroke(buffer, spine, 2, {.width = points(thickness), .paint = solid(mark->color)});
                for (uint32_t end = 0; end < 2; end++)
                {
                    float32_t along = end ? to : from;
                    vector2_t whisker[2] = {{at - cap * 0.5f, along}, {at + cap * 0.5f, along}};
                    if (options.horizontal)
                    {
                        whisker[0] = {along, at - cap * 0.5f};
                        whisker[1] = {along, at + cap * 0.5f};
                    }
                    add_stroke(buffer, whisker, 2, {.width = points(thickness), .paint = solid(mark->color)});
                }
            }
        }

        // Where a reference's label goes: at the line's end, on its own side of the line - sitting
        // on a horizontal one, right of a vertical one - and on the other side when its own would
        // leave the plot, the way a tooltip flips against the window. A label is a statement about
        // its line, and the references panel's "ceiling", at 68 in a domain fitted to 70, was a word
        // with its top cut off by the plot's edge. A plot too small for either side keeps the label
        // inside it, over the line. `line` is the line's place across its own axis; `size` the
        // label's laid-out box, in points like everything else here.
        vector2_t _reference_label_at(const rectangle_t &plot, bool horizontal, float32_t line, vector2_t size, float32_t em)
        {
            const float32_t GAP = 2.0f;   // between the label and its line
            const float32_t INSET = 4.0f; // between the label and the plot's far end
            float32_t right = plot.x + plot.width;
            float32_t bottom = plot.y + plot.height;
            // A line outside the plot - a reference past the domain - is clipped away, and its label
            // goes with it rather than standing at the plot's edge over nothing.
            bool inside = horizontal ? line >= plot.y && line <= bottom : line >= plot.x && line <= right;
            if (horizontal)
            {
                float32_t x = maximum(plot.x, right - size.x - INSET);
                float32_t above = line - em - GAP; // the em, not the line box: the words sit on the line
                if (!inside)
                {
                    return {x, above};
                }
                float32_t y = above >= plot.y ? above : line + GAP;
                return {x, maximum(plot.y, minimum(y, bottom - size.y))};
            }
            float32_t beside = line + INSET;
            if (!inside)
            {
                return {beside, plot.y + GAP};
            }
            float32_t x = beside + size.x <= right ? beside : line - INSET - size.x;
            return {maximum(plot.x, minimum(x, right - size.x)), plot.y + GAP};
        }

        static void _draw_reference(builder_t builder, chart_t *chart, _chart_mark_t *mark, render_buffer_t buffer)
        {
            const reference_options_t &options = mark->options.reference;
            const scale_t &vertical = _chart_y(*chart, *mark);
            bool band = options.band;
            float32_t from = 0.0f;
            float32_t to = 0.0f;
            if (options.horizontal)
            {
                from = scale_project(vertical, options.value);
                to = band ? scale_project(vertical, options.to) : from;
            }
            else if (chart->x.kind == scale_kind_t::time)
            {
                from = scale_project_time(chart->x, options.time_value);
                to = band ? scale_project_time(chart->x, options.time_to) : from;
            }
            else
            {
                from = scale_project(chart->x, options.value);
                to = band ? scale_project(chart->x, options.to) : from;
            }
            if (band)
            {
                color_t fill = mark->color;
                fill.a *= 0.16f;
                rectangle_t rectangle = options.horizontal
                                            ? rectangle_t{chart->plot.x, from < to ? from : to, chart->plot.width, fabsf(to - from)}
                                            : rectangle_t{from < to ? from : to, chart->plot.y, fabsf(to - from), chart->plot.height};
                add_rect(buffer, rectangle, {.fill = solid(fill)});
            }
            // dashed by default, because a reference line is not data. A dash is a run of short
            // strokes: the renderer has no dash pattern, and a line made of segments is the
            // honest way to say so rather than a second primitive nobody else would use.
            bool dashed = options.solid ? false : true;
            float32_t width = options.width > 0.0f ? options.width : 1.0f;
            if (options.horizontal)
            {
                if (dashed)
                {
                    for (float32_t at = chart->plot.x; at < chart->plot.x + chart->plot.width; at += 8.0f)
                    {
                        float32_t end = at + 4.0f > chart->plot.x + chart->plot.width ? chart->plot.x + chart->plot.width : at + 4.0f;
                        vector2_t dash[2] = {{at, from}, {end, from}};
                        add_stroke(buffer, dash, 2, {.width = points(width), .paint = solid(mark->color)});
                    }
                }
                else
                {
                    vector2_t line[2] = {{chart->plot.x, from}, {chart->plot.x + chart->plot.width, from}};
                    add_stroke(buffer, line, 2, {.width = points(width), .paint = solid(mark->color)});
                }
            }
            else
            {
                if (dashed)
                {
                    for (float32_t at = chart->plot.y; at < chart->plot.y + chart->plot.height; at += 8.0f)
                    {
                        float32_t end = at + 4.0f > chart->plot.y + chart->plot.height ? chart->plot.y + chart->plot.height : at + 4.0f;
                        vector2_t dash[2] = {{from, at}, {from, end}};
                        add_stroke(buffer, dash, 2, {.width = points(width), .paint = solid(mark->color)});
                    }
                }
                else
                {
                    vector2_t line[2] = {{from, chart->plot.y}, {from, chart->plot.y + chart->plot.height}};
                    add_stroke(buffer, line, 2, {.width = points(width), .paint = solid(mark->color)});
                }
            }
            if (options.text)
            {
                pyco::text::text_style_t style = {};
                style.face = face(builder);
                style.pixel_size = font_size(builder) * scale(builder);
                pyco::text::paragraph_t paragraph =
                    pyco::text::layout(text_context(context(builder)), style, string(options.text), {}, allocator_temporary());
                vector2_t size = {paragraph.size.x / scale(builder), paragraph.size.y / scale(builder)};
                add_text(buffer, paragraph, _reference_label_at(chart->plot, options.horizontal, from, size, font_size(builder)), solid(mark->color));
            }
        }

        // ---- the sparkline, which is not a chart at all ------------------------------------------
        // No axes, no grid, no legend, no gestures and no chart_t: one call, sized by the box it is
        // given. What a table cell, a property row or a tooltip carries a trend in. It shares the
        // decimation and nothing else.

        void chart_sparkline(builder_t builder, const series_t &series, const sparkline_options_t &options)
        {
            const theme_t &tokens = theme(builder);
            box_t box = options.box;
            if (box.width.kind == extent_kind_t::fit && box.height.kind == extent_kind_t::fit)
            {
                box.width = grow();
                box.height = fixed(tokens.control_height);
            }
            if (!box.id)
            {
                box.id = "sparkline";
            }
            box.overflow = overflow_t::clip;
            element_t element = ui::box(builder, box);
            element_result_t result = element_result(builder, id(builder, box.id, box.key));
            rectangle_t solved = _chart_points(result.rectangle, result.scale); // pixels to the buffer's points, by the scale they were solved at
            float32_t width = solved.width;
            float32_t height = solved.height;
            if (series.count < 2 || width < 2.0f || height < 2.0f)
            {
                return;
            }
            float64_t low = options.minimum;
            float64_t high = options.maximum;
            if (low == high && !series_extent(series, series.y, &low, &high))
            {
                return;
            }
            if (high - low < 1.0e-12)
            {
                low -= 0.5;
                high += 0.5;
            }
            allocator_t *scratch = allocator_temporary();
            float32_t inset = 1.5f;
            uint32_t samples = series.count;
            uint32_t capacity = (uint32_t)width * 2 + 4;
            uint32_t stride = samples > capacity ? (samples + capacity - 1) / capacity : 1;
            uint32_t count = (samples + stride - 1) / stride;
            vector2_t *samples_out = allocate_array<vector2_t>(scratch, count + 1);
            if (!samples_out)
            {
                return;
            }
            uint32_t written = 0;
            for (uint32_t index = 0; index < samples && written < count; index += stride)
            {
                float64_t value = _series_read(series, series.y, index);
                if (!isfinite(value))
                {
                    continue;
                }
                float32_t t = samples > 1 ? (float32_t)index / (float32_t)(samples - 1) : 0.0f;
                float32_t y = (float32_t)((value - low) / (high - low));
                samples_out[written++] = {t * width, inset + (1.0f - y) * (height - inset * 2.0f)};
            }
            if (written < 2)
            {
                return;
            }
            render_buffer_t buffer = element_render(builder, element);
            color_t color = options.color.a > 0.0f ? options.color : tokens.accent;
            if (options.baseline && low <= 0.0 && high >= 0.0)
            {
                float32_t zero = inset + (float32_t)(1.0 - (0.0 - low) / (high - low)) * (height - inset * 2.0f);
                vector2_t line[2] = {{0.0f, zero}, {width, zero}};
                add_stroke(buffer, line, 2, {.width = pixels(1), .paint = solid(_fade(tokens.text_muted, 0.5f))});
            }
            if (options.area)
            {
                // one ribbon down to the element's foot, for the area mark's reason
                color_t fill = color;
                fill.a *= 0.22f;
                vector2_t *floor = allocate_array<vector2_t>(allocator_temporary(), written);
                if (floor)
                {
                    for (uint32_t index = 0; index < written; index++)
                    {
                        floor[index] = {samples_out[index].x, height};
                    }
                    add_ribbon(buffer, samples_out, floor, written, solid(fill));
                }
            }
            add_stroke(buffer, samples_out, written,
                       {.width = points(options.width > 0.0f ? options.width : 1.25f), .cap = shapes::cap_t::round, .join = shapes::join_t::round, .paint = solid(color)});
            if (options.markers)
            {
                // a dot on the last sample, which is what a sparkline is usually read for
                _draw_marker(buffer, marker_shape_t::circle, samples_out[written - 1], 4.0f, color, 0.0f, {});
            }
        }

        // One definition of where a bar is, used by the draw **and** by the hit. Two copies of this
        // would drift the first time either moved - the rule `_code_fold_mark` already follows for
        // the same reason: a mark a person can press has to be asked for by the press as well as by
        // the draw, or the hit box slides off the picture.
        struct _bar_geometry_t
        {
            float32_t centre, width; // along the band axis
            float32_t from, to;      // along the value axis
            bool valid;
        };

        static _bar_geometry_t _bar_geometry(const chart_t &chart, const _chart_mark_t &mark, uint32_t index, uint32_t group_size, uint32_t group_slot)
        {
            const bar_options_t &options = mark.options.bar;
            const series_t &series = mark.series;
            _bar_geometry_t out = {};
            chart_sample_t sample = {};
            if (!_series_sample(series, index, &sample) || !isfinite(sample.y))
            {
                return out;
            }
            const scale_t &value_scale = options.horizontal ? chart.x : _chart_y(chart, mark);
            const scale_t &band_scale = options.horizontal ? _chart_y(chart, mark) : chart.x;
            float32_t band_extent = options.horizontal ? chart.plot.height : chart.plot.width;
            float32_t fraction = options.width > 0.0f ? options.width : 0.8f;
            float32_t band = 0.0f;
            if (band_scale.kind == scale_kind_t::band)
            {
                scale_band_position(band_scale, 0, &band);
            }
            else if (series.count > 1)
            {
                band = fabsf(band_extent / (float32_t)series.count);
            }
            else
            {
                band = band_extent * 0.5f;
            }
            float32_t width = band * fraction / (float32_t)(group_size > 1 ? group_size : 1);
            float32_t centre = band_scale.kind == scale_kind_t::band
                                   ? scale_band_position(band_scale, index, nullptr) + band * 0.5f
                                   : scale_project(band_scale, options.horizontal ? (float64_t)index : sample.x);
            if (group_size > 1)
            {
                centre += ((float32_t)group_slot - (float32_t)(group_size - 1) * 0.5f) * width;
            }
            float32_t baseline = scale_project(value_scale, 0.0);
            float32_t from = options.floating ? scale_project(value_scale, sample.low) : baseline;
            float32_t to = options.floating ? scale_project(value_scale, sample.high) : scale_project(value_scale, sample.y);
            if ((options.stacked || options.normalized) && mark.derived)
            {
                float64_t base = 0.0;
                float64_t top = 0.0;
                _stacked_pair(chart, mark, index, options.normalized, &base, &top);
                from = scale_project(value_scale, base);
                to = scale_project(value_scale, top);
            }
            out.centre = centre;
            out.width = width;
            out.from = from < to ? from : to;
            out.to = from < to ? to : from;
            out.valid = true;
            return out;
        }

        // ---- what is under the pointer -----------------------------------------------------------
        // A line and a scatter are picked by **distance**, because a sample there is a point and
        // the nearest one is the answer. Every other mark draws an *area* - a bar, a bin, a candle,
        // a cell, a row, a slice - and for those the answer is the one the pointer is inside, which
        // is both exact and what a reader means by hovering it. Without this the automatic pick
        // resolved to `none` for all of them, so a bar chart, a heatmap, a candlestick and a box
        // plot had no tooltip at all: the only charts that answered were the ones made of points.
        //
        // `series.count` means "nothing here", which is the one value that cannot be an index.

        // The band a position falls in, for the marks whose x is categorical or one-per-sample.
        static uint32_t _band_at(const chart_t &chart, const series_t &series, float32_t at, bool horizontal)
        {
            const scale_t &band_scale = horizontal ? chart.y : chart.x;
            if (band_scale.kind == scale_kind_t::band)
            {
                uint32_t index = scale_band_at(band_scale, at);
                return index < series.count ? index : series.count;
            }
            if (series.count == 0)
            {
                return 0;
            }
            // no band scale: the samples are spread evenly across the plot, as the bar draw places them
            float32_t extent = horizontal ? chart.plot.height : chart.plot.width;
            float32_t origin = horizontal ? chart.plot.y : chart.plot.x;
            float32_t pitch = extent / (float32_t)series.count;
            if (at < origin || at > origin + extent || pitch <= 0.0f)
            {
                return series.count;
            }
            uint32_t index = (uint32_t)((at - origin) / pitch);
            return index < series.count ? index : series.count - 1;
        }

        uint32_t _chart_mark_at(const chart_t &chart, const _chart_mark_t &mark, vector2_t pointer)
        {
            const series_t &series = mark.series;
            switch (mark.kind)
            {
            case _mark_kind_t::bar:
            {
                // The band **and** the bar's own rectangle. A grouped bar occupies a slice of its
                // band and a stacked one a slice of its value range, so a hit that matched the band
                // alone reported whichever of them was drawn last however the pointer was placed -
                // and named a bar the pointer was nowhere near when it was above the bar's top.
                bool horizontal = mark.options.bar.horizontal;
                uint32_t index = _band_at(chart, series, horizontal ? pointer.y : pointer.x, horizontal);
                if (index >= series.count)
                {
                    return series.count;
                }
                _bar_geometry_t geometry = _bar_geometry(chart, mark, index, mark.group_size, mark.group_slot);
                if (!geometry.valid)
                {
                    return series.count;
                }
                float32_t along = horizontal ? pointer.y : pointer.x;
                float32_t across = horizontal ? pointer.x : pointer.y;
                bool in_band = along >= geometry.centre - geometry.width * 0.5f && along <= geometry.centre + geometry.width * 0.5f;
                bool in_value = across >= geometry.from && across <= geometry.to;
                return in_band && in_value ? index : series.count;
            }
            case _mark_kind_t::candlestick:
            {
                return _band_at(chart, series, pointer.x, false);
            }
            case _mark_kind_t::gantt:
            {
                // the bar the pointer is in, through the drawing's own geometry - the last drawn of
                // those it is in, which is the one on top. Rows counted from the plot's top named the
                // task drawn at the bottom whenever the pointer was on the top one.
                uint32_t found = series.count;
                for (uint32_t index = 0; index < series.count; index++)
                {
                    _gantt_geometry_t geometry = _gantt_geometry(chart, mark, index);
                    if (geometry.valid && pointer.x >= geometry.from && pointer.x <= geometry.to && fabsf(pointer.y - geometry.centre) <= geometry.height * 0.5f)
                    {
                        found = index;
                    }
                }
                return found;
            }
            case _mark_kind_t::histogram:
            {
                if (!mark.derived || mark.derived_count == 0)
                {
                    return series.count;
                }
                float64_t value = scale_invert(chart.x, pointer.x);
                if (value < mark.derived_low || value > mark.derived_high)
                {
                    return series.count;
                }
                float64_t span = mark.derived_high - mark.derived_low;
                uint32_t bin = span > 0.0 ? (uint32_t)((value - mark.derived_low) / span * (float64_t)mark.derived_count) : 0;
                // a bin is not a sample, so it is reported through `derived` rather than as an
                // index into the series - the caller asks the mark, which is why this is here
                return bin < mark.derived_count ? bin : mark.derived_count - 1;
            }
            case _mark_kind_t::heatmap:
            {
                const heatmap_options_t &options = mark.options.heatmap;
                if (!options.columns || !options.rows || chart.plot.width <= 0.0f || chart.plot.height <= 0.0f)
                {
                    return series.count;
                }
                if (pointer.x < chart.plot.x || pointer.x > chart.plot.x + chart.plot.width || pointer.y < chart.plot.y ||
                    pointer.y > chart.plot.y + chart.plot.height)
                {
                    return series.count;
                }
                uint32_t column = (uint32_t)((pointer.x - chart.plot.x) / (chart.plot.width / (float32_t)options.columns));
                uint32_t row = (uint32_t)((pointer.y - chart.plot.y) / (chart.plot.height / (float32_t)options.rows));
                column = column >= options.columns ? options.columns - 1 : column;
                row = row >= options.rows ? options.rows - 1 : row;
                uint32_t index = row * options.columns + column;
                return index < series.count ? index : series.count;
            }
            case _mark_kind_t::box:
            {
                // one distribution over the whole plot: inside it, the answer is that box
                return series.count && pointer.x >= chart.plot.x && pointer.x <= chart.plot.x + chart.plot.width ? 0 : series.count;
            }
            default:
                break;
            }
            return series.count; // picked by distance instead
        }

        // ---- the draw switch -------------------------------------------------------------------

        void _chart_draw_mark(builder_t builder, chart_t *chart, _chart_mark_t *mark, render_buffer_t buffer)
        {
            switch (mark->kind)
            {
            case _mark_kind_t::line:
                _draw_line_like(builder, chart, mark, buffer, false);
                break;
            case _mark_kind_t::area:
                _draw_line_like(builder, chart, mark, buffer, true);
                break;
            case _mark_kind_t::bar:
                _draw_bar(builder, chart, mark, buffer);
                break;
            case _mark_kind_t::scatter:
                _draw_scatter(builder, chart, mark, buffer);
                break;
            case _mark_kind_t::histogram:
                _draw_histogram(chart, mark, buffer);
                break;
            case _mark_kind_t::candlestick:
                _draw_candlestick(builder, chart, mark, buffer);
                break;
            case _mark_kind_t::box:
                _draw_box(chart, mark, buffer);
                break;
            case _mark_kind_t::heatmap:
                _draw_heatmap(builder, chart, mark, buffer);
                break;
            case _mark_kind_t::gantt:
                _draw_gantt(builder, chart, mark, buffer);
                break;
            case _mark_kind_t::error_bars:
                _draw_error_bars(chart, mark, buffer);
                break;
            case _mark_kind_t::reference:
                _draw_reference(builder, chart, mark, buffer);
                break;
            case _mark_kind_t::pie:
                _draw_pie(builder, chart, mark, buffer);
                break;
            default:
                break; // custom is dispatched by the frame, which owns the callback
            }
        }
    } // namespace ui
} // namespace pyco
