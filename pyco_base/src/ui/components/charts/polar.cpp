// pyco_base/src/ui/components/charts/polar.cpp - the one polar mark.
//
// Part-to-whole is a real question and no Cartesian mark answers it. A stacked 100 % bar is the
// honest alternative and it is genuinely worse at two to four categories, which is when the
// question is actually asked - so a pie ships, and radar, treemap, sunburst and sankey do not:
// each of those is its own layout problem over its own data shape, and the frame buys them
// nothing but the palette.
//
// It costs almost nothing now, which is the other half of the argument: a slice is one ribbon of
// quad records, the same door the area marks go through. Through add_path it would be a CPU
// rasterise and an atlas entry re-hashed on every frame the data moved.

#include "internal.h"
#include <math.h>

namespace pyco
{
    namespace ui
    {
        constexpr uint32_t PIE_SEGMENTS_PER_TURN = 128; // a slice's arc is flattened to this many
        constexpr uint32_t PIE_MAXIMUM_POINTS = 160;
        constexpr float32_t PIE_LABEL_BEARING = 1.5f; // points of a label's advance that are a glyph's side bearing rather than ink

        // One slice as one ribbon: the outer arc over the inner one - or over its centre repeated,
        // which makes every piece a triangle and the slice a fan - so the sides between the arc's
        // pieces are drawn hard and only the slice's own outline is feathered. A donut's slice was a
        // quad per segment through add_convex, each feathered on all four sides, which is a hairline
        // between every two segments on the gpu. A slice that is the **whole** turn - a pie of one
        // share - is a ring, closed by copying its first pair as its last: the same angle computed
        // again at two pi lands a few bits away, and the join would be drawn as an outline.
        static void _draw_slice(render_buffer_t buffer, vector2_t centre, float32_t radius, float32_t hole,
                                float32_t from, float32_t to, bool whole, color_t color)
        {
            float32_t sweep = to - from;
            if (sweep <= 0.0f || radius <= 0.0f)
            {
                return;
            }
            uint32_t segments = (uint32_t)(sweep / 6.2831853f * (float32_t)PIE_SEGMENTS_PER_TURN) + 2;
            segments = segments > PIE_MAXIMUM_POINTS - 1 ? PIE_MAXIMUM_POINTS - 1 : segments;
            float32_t inner = radius * hole;
            vector2_t outer_arc[PIE_MAXIMUM_POINTS];
            vector2_t inner_arc[PIE_MAXIMUM_POINTS];
            for (uint32_t index = 0; index <= segments; index++)
            {
                float32_t angle = from + sweep * (float32_t)index / (float32_t)segments;
                outer_arc[index] = {centre.x + cosf(angle) * radius, centre.y + sinf(angle) * radius};
                inner_arc[index] = hole > 0.0f ? vector2_t{centre.x + cosf(angle) * inner, centre.y + sinf(angle) * inner} : centre;
            }
            if (whole)
            {
                outer_arc[segments] = outer_arc[0];
                inner_arc[segments] = inner_arc[0];
            }
            add_ribbon(buffer, outer_arc, inner_arc, segments + 1, solid(color));
        }

        bool _pie_slices(const _chart_mark_t &mark, allocator_t *scratch, _pie_slices_t *out)
        {
            *out = {};
            const series_t &series = mark.series;
            const pie_options_t &options = mark.options.pie;
            if (series.count == 0)
            {
                return false;
            }
            out->values = allocate_array<float64_t>(scratch, series.count);
            out->order = allocate_array<uint32_t>(scratch, series.count);
            if (!out->values || !out->order)
            {
                return false;
            }
            uint32_t count = 0;
            for (uint32_t index = 0; index < series.count; index++)
            {
                float64_t value = _series_read(series, series.y, index);
                if (!isfinite(value) || value <= 0.0)
                {
                    continue; // a negative share is not a share
                }
                out->values[count] = value;
                out->order[count] = index;
                out->total += value;
                count++;
            }
            if (count == 0 || out->total <= 0.0)
            {
                return false;
            }
            if (!options.no_sort)
            {
                // descending, because a pie that is not sorted cannot be read at all
                for (uint32_t outer = 1; outer < count; outer++)
                {
                    float64_t value = out->values[outer];
                    uint32_t which = out->order[outer];
                    uint32_t at = outer;
                    while (at > 0 && out->values[at - 1] < value)
                    {
                        out->values[at] = out->values[at - 1];
                        out->order[at] = out->order[at - 1];
                        at--;
                    }
                    out->values[at] = value;
                    out->order[at] = which;
                }
            }
            // past `maximum_slices` the tail is folded into one `other`, which is what keeps a pie of
            // forty categories from being forty slivers nobody can tell apart
            uint32_t maximum = options.maximum_slices ? options.maximum_slices : 8;
            out->drawn = count > maximum ? maximum : count;
            for (uint32_t index = out->drawn; index < count; index++)
            {
                out->other += out->values[index];
            }
            return true;
        }

        // The slice under the pointer. A pie's geometry is its own - sorted, folded past
        // `maximum_slices`, started where `start_angle` says - so the walk that finds a slice has
        // to be the same walk that drew one, which is why the ordering is derived again rather
        // than remembered, through the one function the drawing and the legend ask: a remembered
        // order is a second copy that drifts the moment the draw changes.
        uint32_t _chart_pie_at(const chart_t &chart, const _chart_mark_t &mark, vector2_t pointer)
        {
            const series_t &series = mark.series;
            const pie_options_t &options = mark.options.pie;
            if (series.count == 0)
            {
                return series.count;
            }
            rectangle_t plot = chart.plot;
            vector2_t centre = {plot.x + plot.width * 0.5f, plot.y + plot.height * 0.5f};
            float32_t radius = (plot.width < plot.height ? plot.width : plot.height) * 0.5f - 4.0f;
            float32_t hole = options.hole > 0.0f ? (options.hole < 0.95f ? options.hole : 0.95f) : 0.0f;
            float32_t dx = pointer.x - centre.x;
            float32_t dy = pointer.y - centre.y;
            float32_t distance = sqrtf(dx * dx + dy * dy);
            if (distance > radius || distance < radius * hole)
            {
                return series.count; // outside the ring, which for a donut includes its middle
            }
            _pie_slices_t slices = {};
            if (!_pie_slices(mark, allocator_temporary(), &slices))
            {
                return series.count;
            }
            float32_t angle = -1.5707963f + options.start_angle * 0.0174532925f;
            float32_t pointer_angle = atan2f(dy, dx);
            for (uint32_t index = 0; index < slices.drawn; index++)
            {
                float32_t sweep = (float32_t)(slices.values[index] / slices.total) * 6.2831853f;
                // the pointer's angle brought into [angle, angle + 2pi), so the comparison needs no
                // case for a slice that crosses the seam
                float32_t local = pointer_angle - angle;
                while (local < 0.0f)
                {
                    local += 6.2831853f;
                }
                while (local >= 6.2831853f)
                {
                    local -= 6.2831853f;
                }
                if (local < sweep)
                {
                    return slices.order[index];
                }
                angle += sweep;
            }
            return series.count; // in the `other` bucket, which has no one sample to name
        }

        bool _pie_label_inside(vector2_t centre, float32_t inner, float32_t outer, float32_t from, float32_t to, rectangle_t label)
        {
            float32_t sweep = to - from;
            if (sweep <= 0.0f)
            {
                return false;
            }
            // the box's corners and the middles of its sides: a box much smaller than the slice is
            // inside the annular wedge when these are, which is the only size a label can be
            float32_t xs[3] = {label.x, label.x + label.width * 0.5f, label.x + label.width};
            float32_t ys[3] = {label.y, label.y + label.height * 0.5f, label.y + label.height};
            for (uint32_t row = 0; row < 3; row++)
            {
                for (uint32_t column = 0; column < 3; column++)
                {
                    if (row == 1 && column == 1)
                    {
                        continue;
                    }
                    float32_t dx = xs[column] - centre.x;
                    float32_t dy = ys[row] - centre.y;
                    float32_t distance = sqrtf(dx * dx + dy * dy);
                    if (distance > outer || distance < inner)
                    {
                        return false;
                    }
                    if (sweep >= 6.2831853f)
                    {
                        continue; // a whole turn holds every angle
                    }
                    float32_t local = atan2f(dy, dx) - from;
                    while (local < 0.0f)
                    {
                        local += 6.2831853f;
                    }
                    while (local >= 6.2831853f)
                    {
                        local -= 6.2831853f;
                    }
                    if (local > sweep)
                    {
                        return false;
                    }
                }
            }
            return true;
        }

        color_t _pie_slice_color(builder_t builder, const _chart_mark_t &mark, uint32_t index, uint32_t slice_count, bool is_other)
        {
            if (is_other)
            {
                return theme(builder).text_disabled;
            }
            if (mark.options.pie.style.color.a > 0.0f && slice_count == 1)
            {
                return mark.color;
            }
            return chart_series_color(context(builder), index, nullptr);
        }

        void _draw_pie(builder_t builder, chart_t *chart, _chart_mark_t *mark, render_buffer_t buffer)
        {
            const series_t &series = mark->series;
            const pie_options_t &options = mark->options.pie;
            if (series.count == 0)
            {
                return;
            }
            allocator_t *scratch = allocator_temporary();
            _pie_slices_t ordered = {};
            if (!_pie_slices(*mark, scratch, &ordered))
            {
                return;
            }
            float64_t *values = ordered.values;
            uint32_t *order = ordered.order;
            float64_t total = ordered.total;
            uint32_t drawn = ordered.drawn;
            float64_t other = ordered.other;
            bool has_other = other > 0.0;

            rectangle_t plot = chart->plot;
            vector2_t centre = {plot.x + plot.width * 0.5f, plot.y + plot.height * 0.5f};
            float32_t radius = (plot.width < plot.height ? plot.width : plot.height) * 0.5f - 4.0f;
            float32_t hole = options.hole > 0.0f ? (options.hole < 0.95f ? options.hole : 0.95f) : 0.0f;
            // clockwise from twelve o'clock, which is where every pie starts
            float32_t angle = -1.5707963f + options.start_angle * 0.0174532925f;
            float32_t pad = options.pad_angle * 0.0174532925f;
            uint32_t slices = drawn + (has_other ? 1 : 0);
            for (uint32_t index = 0; index < slices; index++)
            {
                bool is_other = has_other && index == drawn;
                float64_t value = is_other ? other : values[index];
                float32_t sweep = (float32_t)(value / total) * 6.2831853f;
                color_t color = _pie_slice_color(builder, *mark, index, slices, is_other);
                bool whole = slices == 1 && !(pad > 0.0f); // one share and no padding: the slice is the whole turn
                _draw_slice(buffer, centre, radius, hole, angle + pad * 0.5f, angle + sweep - pad * 0.5f, whole, color);
                if (options.labels)
                {
                    // The share, on the slice's own middle. A slice too narrow for its label carries
                    // none rather than one spilling over its neighbours: a pie with forty slivers is
                    // what `maximum_slices` is for, and a label that has to be leader-lined out of a
                    // two-degree slice is not a label. "Too narrow" is the label's **ink** inside the
                    // slice's share, at the first of a few radii where it is - the middle of the ring
                    // first, then out and in, since a wedge widens outward and a word does not fit it
                    // at every depth. The arc against the label's *height* let a word as wide as
                    // "Docs 5%" onto a slice as wide as one line is tall, over its neighbour's.
                    float32_t middle = angle + sweep * 0.5f; // the slice spans [angle, angle + sweep]: `angle` moves on below
                    const char *name = is_other ? (options.other_label ? options.other_label : "Other")
                                                : (options.names && order[index] < options.name_count ? options.names[order[index]] : nullptr);
                    float64_t share = value / total * 100.0;
                    const char *text = name ? format(builder, "%s %.0f%%", name, share) : format(builder, "%.0f%%", share);
                    pyco::text::text_style_t style = {};
                    style.face = face(builder);
                    style.pixel_size = font_size(builder) * 0.85f * scale(builder);
                    pyco::text::context_t text_context = ui::text_context(context(builder));
                    vector2_t size = pyco::text::measure(text_context, style, string(text));
                    vector2_t extent = {size.x / scale(builder), size.y / scale(builder)};
                    // the ink's box rather than the line's: the em, centred in a line that carries its
                    // leading above and below, and the advance less the side bearings at its two ends
                    float32_t em = font_size(builder) * 0.85f;
                    float32_t leading = (extent.y - em) * 0.5f > 0.0f ? (extent.y - em) * 0.5f : 0.0f;
                    float32_t ring_middle = (hole + 1.0f) * 0.5f;
                    const float32_t depths[5] = {hole > 0.0f ? ring_middle : 0.62f, hole > 0.0f ? ring_middle + (1.0f - hole) * 0.2f : 0.72f,
                                                 hole > 0.0f ? ring_middle - (1.0f - hole) * 0.2f : 0.52f, hole > 0.0f ? ring_middle : 0.82f,
                                                 hole > 0.0f ? ring_middle : 0.42f};
                    for (uint32_t depth = 0; depth < PYCO_COUNT_OF(depths); depth++)
                    {
                        float32_t at_radius = radius * depths[depth];
                        vector2_t at = {centre.x + cosf(middle) * at_radius - extent.x * 0.5f, centre.y + sinf(middle) * at_radius - extent.y * 0.5f};
                        rectangle_t ink = {at.x + PIE_LABEL_BEARING, at.y + leading, extent.x - PIE_LABEL_BEARING * 2.0f, extent.y - leading * 2.0f};
                        if (!_pie_label_inside(centre, radius * hole, radius, angle, angle + sweep, ink))
                        {
                            continue;
                        }
                        pyco::text::paragraph_t paragraph = pyco::text::layout(text_context, style, string(text), {}, scratch);
                        color_t ink_color = (0.2126f * color.r + 0.7152f * color.g + 0.0722f * color.b) > 0.55f ? color_t{0.0f, 0.0f, 0.0f, 0.85f}
                                                                                                                : color_t{1.0f, 1.0f, 1.0f, 0.92f};
                        add_text(buffer, paragraph, at, solid(ink_color));
                        break;
                    }
                }
                angle += sweep;
            }
        }
    } // namespace ui
} // namespace pyco
