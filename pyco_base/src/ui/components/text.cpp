// pyco_base/src/ui/components/text.cpp - the shared metrics every
// control resolves its size from, and the text conveniences over the core's text element.
//
// The core's text() is the primitive: a plain string, a text_options_t, one element the solver
// measures. What lives here is the naming of the common styles over it - muted, disabled,
// colored, wrapped, a heading - and the separator, which is a one-pixel box rather than a text
// element at all. None of them formats: format(builder, ...) does that, into the frame's arena,
// so a format string is never mistaken for a literal.

#include "internal.h"
#include <math.h>

namespace pyco
{
    namespace ui
    {
        float32_t _resolved_control_height(builder_t builder, control_size_t size)
        {
            const theme_t &tokens = theme(builder);
            float32_t height = tokens.control_height > 0.0f ? tokens.control_height : font_size(builder) + 8.0f;
            if (size == control_size_t::small)
            {
                // 0.75 is the density step the presets already use (32 -> 24), and the small
                // height is rounded so that a control keeps whole points at 100 %.
                height = tokens.control_height_small > 0.0f ? tokens.control_height_small : (float32_t)(int32_t)(height * 0.75f + 0.5f);
            }
            return height;
        }

        _metrics_t _metrics(builder_t builder)
        {
            const theme_t &tokens = theme(builder);
            _metrics_t metrics = {};
            metrics.font_size = font_size(builder);
            metrics.heading_size = tokens.heading_size > 0.0f ? tokens.heading_size : metrics.font_size * 1.4f;
            metrics.control_height = _resolved_control_height(builder, scope(builder).control_size);
            metrics.corner_radius = tokens.corner_radius;
            metrics.corner_radius_large = tokens.corner_radius_large > 0.0f ? tokens.corner_radius_large : tokens.corner_radius;
            metrics.border_width = tokens.border_width;
            metrics.padding_x = tokens.padding_x;
            metrics.spacing_x = tokens.spacing_x;
            metrics.spacing_y = tokens.spacing_y;
            return metrics;
        }

        float32_t control_height(builder_t builder) { return _resolved_control_height(builder, scope(builder).control_size); }
        float32_t control_height(builder_t builder, control_size_t size) { return _resolved_control_height(builder, size); }

        // The conveniences differ from text() in one style field each, and a caller's own
        // options win over it: text_muted(builder, "x", {.style = {.text = solid(red)}}) is red,
        // exactly as merge_style says everywhere else.
        static element_t _styled(builder_t builder, const char *value, const text_options_t &options, paint_t paint, source_t source)
        {
            text_options_t local = options;
            local.style.text = options.style.text.kind != paint_kind_t::unset ? options.style.text : paint;
            return text(builder, value, local, source); // text() falls back to `source` when the options carry none
        }

        bool _control_tab_stop(builder_t builder, bool disabled)
        {
            return !disabled && layer_takes_focus(builder, current_layer(builder));
        }

        element_t text_muted(builder_t builder, const char *value, const text_options_t &options, source_t source)
        {
            return _styled(builder, value, options, solid(theme(builder).text_muted), source);
        }

        element_t text_disabled(builder_t builder, const char *value, const text_options_t &options, source_t source)
        {
            return _styled(builder, value, options, solid(theme(builder).text_disabled), source);
        }

        element_t text_colored(builder_t builder, color_t color, const char *value, const text_options_t &options, source_t source)
        {
            return _styled(builder, value, options, solid(color), source);
        }

        // Wrapping needs a width to wrap against, and fit is the unwrapped line: a caller that
        // says nothing gets grow(), which is the available width of the parent. What "nothing"
        // means is in internal.h, shared with every other component that has to ask.
        bool _extent_unset(const extent_t &extent)
        {
            return extent.kind == extent_kind_t::fit && extent.value == 0.0f && extent.minimum == 0.0f && extent.maximum == 0.0f && !extent.device_pixels && !extent.shrinks_first;
        }

        element_t text_wrapped(builder_t builder, const char *value, const text_options_t &options, source_t source)
        {
            text_options_t local = options;
            local.wrap = options.wrap != pyco::text::wrap_t::none ? options.wrap : pyco::text::wrap_t::word;
            local.width = _extent_unset(options.width) ? grow() : options.width;
            return text(builder, value, local, source);
        }

        // A heading is the theme's heading size with a line of space above it, so a page reads
        // as sections without every caller adding a spacer. The space is padding on the element
        // rather than a spacer element: it stays with the heading when the parent wraps.
        element_t heading(builder_t builder, const char *value, const text_options_t &options, source_t source)
        {
            _metrics_t metrics = _metrics(builder);
            text_options_t local = options;
            local.style.font_size = options.style.font_size.set ? options.style.font_size : points(metrics.heading_size);
            if (!local.padding.top.set)
            {
                local.padding.top = points(metrics.spacing_y * 2.0f);
            }
            return text(builder, value, local, source);
        }

        // A rule across the parent's direction, not along it: in a column it is a full-width
        // line, in a row a full-height one. fixed(pixels(1)) is one device pixel at any scale -
        // a hairline that stays a hairline on a Retina display, which is what a separator is.
        element_t separator(builder_t builder, source_t source)
        {
            bool down = direction(builder) == direction_t::column;
            box_t rule = {};
            rule.width = down ? grow() : fixed(pixels(1.0f));
            rule.height = down ? fixed(pixels(1.0f)) : grow();
            rule.style.fill = solid(theme(builder).divider);
            rule.source = source;
            return box(builder, rule, source);
        }

        // A dashed polyline. The renderer has no dash pattern and should not grow one for this: a
        // dash is a run of short strokes, and saying so here costs one function and keeps the
        // primitive set honest about what it draws. One definition for every component that dashes
        // a line - the charts' series and the dock's held place - moved here from
        // the charts, where it was theirs alone, so a dock does not carry a chart to dash a rule.
        void _stroke_dashed(render_buffer_t buffer, const vector2_t *points, uint32_t count, const stroke_t &stroke, float32_t on, float32_t off)
        {
            if (count < 2)
            {
                return;
            }
            float32_t remaining = on;
            bool drawing = true;
            vector2_t from = points[0];
            for (uint32_t index = 1; index < count; index++)
            {
                vector2_t to = points[index];
                if (!isfinite(to.x) || !isfinite(to.y) || !isfinite(from.x))
                {
                    from = to;
                    continue;
                }
                float32_t dx = to.x - from.x;
                float32_t dy = to.y - from.y;
                float32_t length = sqrtf(dx * dx + dy * dy);
                float32_t walked = 0.0f;
                while (length - walked > 1.0e-4f)
                {
                    float32_t step = length - walked < remaining ? length - walked : remaining;
                    float32_t t0 = walked / length;
                    float32_t t1 = (walked + step) / length;
                    if (drawing)
                    {
                        vector2_t segment[2] = {{from.x + dx * t0, from.y + dy * t0}, {from.x + dx * t1, from.y + dy * t1}};
                        add_stroke(buffer, segment, 2, stroke);
                    }
                    walked += step;
                    remaining -= step;
                    if (remaining <= 1.0e-4f)
                    {
                        drawing = !drawing;
                        remaining = drawing ? on : off;
                    }
                }
                from = to;
            }
        }
    } // namespace ui
} // namespace pyco
