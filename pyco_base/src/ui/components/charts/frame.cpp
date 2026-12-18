// pyco_base/src/ui/components/charts/frame.cpp - what makes a chart a control.
//
// The decision the whole file hangs on: **a mark is recorded and end_chart draws.** A fitted
// domain is derived from the data, the data is known only when a mark is called, and a mark cannot
// be drawn before the domain exists. Drawing as each mark is called would mean fitting from the
// *previous* frame's extent - a frame of lag, visible as an axis that snaps a beat after the data
// changes, and the trap `toolbar_items` is written to avoid. So a mark call copies its series and
// options into the frame arena and returns, and one draw phase here resolves the fit, chooses the
// ticks, places the plot, draws the frame, then the marks in the order they were called, then the
// legend and the crosshair.
//
// Nothing is lost by it. Draw order is still declaration order; the legend could never have known
// its entries before the marks were called; the stacking accumulator and the pick both want one
// pass over all the marks anyway; and an app's own mark is chart_custom, a callback in that same
// phase with the scales resolved - the shape virtual_t::declare and code_section_t already use.
//
// A chart is deliberately not a transform root. ui::transform_t could carry the pan and the zoom,
// and it would scale the line widths, the markers and the axis labels along with the data. A chart
// projects its own points through the scales instead, so a zoom changes what is shown and nothing
// about how thick it is drawn.

#include "internal.h"
#include <math.h>
#include <string.h>

namespace pyco
{
    namespace ui
    {
        constexpr float32_t CHART_TITLE_GAP = 4.0f;   // under a title
        constexpr float32_t CHART_LEGEND_GAP = 12.0f; // between the legend and the plot
        constexpr float32_t CHART_LEGEND_SWATCH = 10.0f;
        constexpr float32_t CHART_COLORBAR_WIDTH = 12.0f;
        constexpr float32_t CHART_BAND_LABEL_GAP = 8.0f; // the least room between two band names side by side

        // The precision a number with no axis of its own wants - a colorbar's two end labels, a
        // scatter channel's tooltip row: the ladder step over the span, not the span itself.
        // scale_label_decimals answers about a *step*, which is round by construction, and a raw
        // span walks it to its cap.
        static uint32_t _channel_decimals(float64_t low, float64_t high)
        {
            scale_t ladder = scale_nice(scale_linear(low, high, 0.0f, 1.0f), 4);
            return scale_label_decimals((ladder.domain_maximum - ladder.domain_minimum) / 4.0);
        }
        constexpr float32_t CHART_TICK_LENGTH = 4.0f;
        constexpr float32_t CHART_MINIMUM_PLOT = 24.0f; // a plot smaller than this is not drawn at all
        constexpr float32_t CHART_PICK_RADIUS = 48.0f;  // points around the pointer a grid-backed pick considers

        // ---- the palette ---------------------------------------------------------------------

        color_t chart_series_color(context_t context, uint32_t index, bool *dashed)
        {
            const theme_t &tokens = theme(context);
            if (dashed)
            {
                *dashed = index >= CHART_PALETTE_SIZE;
            }
            return tokens.chart.series[index % CHART_PALETTE_SIZE];
        }

        static color_t _mix(color_t first, color_t second, float64_t t)
        {
            float32_t amount = (float32_t)(t < 0.0 ? 0.0 : (t > 1.0 ? 1.0 : t));
            return {first.r + (second.r - first.r) * amount, first.g + (second.g - first.g) * amount,
                    first.b + (second.b - first.b) * amount, first.a + (second.a - first.a) * amount};
        }

        color_t chart_sequential(context_t context, float64_t t)
        {
            const theme_t &tokens = theme(context);
            return _mix(tokens.chart.sequential_low, tokens.chart.sequential_high, t);
        }

        color_t chart_diverging(context_t context, float64_t t)
        {
            const theme_t &tokens = theme(context);
            if (t < 0.0)
            {
                return _mix(tokens.chart.diverging_middle, tokens.chart.diverging_low, -t);
            }
            return _mix(tokens.chart.diverging_middle, tokens.chart.diverging_high, t);
        }

        color_t _chart_channel_color(context_t context, bool diverging, float64_t value, float64_t low, float64_t high)
        {
            if (!diverging)
            {
                return chart_sequential(context, high > low ? (value - low) / (high - low) : 0.5);
            }
            // two slopes meeting at zero, each to its own end of the domain
            float64_t position = value >= 0.0 ? (high > 0.0 ? value / high : 0.0) : (low < 0.0 ? -(value / low) : 0.0);
            return chart_diverging(context, position < -1.0 ? -1.0 : (position > 1.0 ? 1.0 : position));
        }

        // ---- the tokens a chart reads, each with its fallback ---------------------------------

        struct _chart_tokens_t
        {
            color_t plot_background, grid, grid_minor, axis, axis_label, axis_title, crosshair, brush;
            float32_t font_size;
            pyco::text::context_t text;
            pyco::text::text_style_t style; // the face the solver would use, at the builder's scale
        };

        color_t _chart_ground(builder_t builder, const style_t &frame_style)
        {
            if (frame_style.fill.kind == paint_kind_t::solid)
            {
                return frame_style.fill.color;
            }
            const theme_t &tokens = theme(builder);
            return tokens.chart.plot_background.a > 0.0f ? tokens.chart.plot_background : tokens.background;
        }

        static _chart_tokens_t _chart_tokens(builder_t builder)
        {
            const theme_t &tokens = theme(builder);
            _chart_tokens_t out = {};
            out.plot_background = tokens.chart.plot_background.a > 0.0f ? tokens.chart.plot_background : tokens.background;
            // `border`, never `divider`: divider is every preset's background_recessed value so a
            // splitter melts into the chrome strips, and a grid line drawn in it on a plot whose
            // ground is the page is invisible on the light presets.
            out.grid = tokens.chart.grid.a > 0.0f ? tokens.chart.grid : tokens.border;
            out.grid_minor = tokens.chart.grid_minor.a > 0.0f ? tokens.chart.grid_minor : _fade(out.grid, 0.4f);
            out.axis = tokens.chart.axis.a > 0.0f ? tokens.chart.axis : tokens.border;
            out.axis_label = tokens.chart.axis_label.a > 0.0f ? tokens.chart.axis_label : tokens.text_muted;
            out.axis_title = tokens.chart.axis_title.a > 0.0f ? tokens.chart.axis_title : tokens.text;
            out.crosshair = tokens.chart.crosshair.a > 0.0f ? tokens.chart.crosshair : tokens.text_muted;
            out.brush = tokens.chart.brush.a > 0.0f ? tokens.chart.brush : _fade(tokens.selection, 0.35f);
            out.font_size = font_size(builder);
            out.text = text_context(context(builder));
            // the same face a text element declared here would be measured with, at the same
            // scale - a component laying a paragraph out itself must use it, or its labels and
            // the text beside them are shaped by different faces
            out.style.face = face(builder);
            out.style.pixel_size = out.font_size * scale(builder);
            return out;
        }

        // ---- the numbers a reader needs ------------------------------------------------------
        // Without these a chart leaves a reader measuring a mark against a grid line by eye, which
        // is what a crosshair exists to stop. The numbers are the **library's**: the axes already
        // know the domain, the ladder and the precision, so a tooltip that made the app format its
        // own value would be asking it to duplicate all three. `axis_options_t::unit` is the part
        // an axis cannot know, and `chart_options_t::format` is the escape hatch past both.

        constexpr float32_t READOUT_PADDING_X = 5.0f;
        constexpr float32_t READOUT_PADDING_Y = 2.0f;
        constexpr float32_t TOOLTIP_PADDING = 7.0f;
        constexpr float32_t TOOLTIP_GAP = 14.0f; // between the pointer and the sheet
        constexpr float32_t TOOLTIP_SWATCH = 8.0f;

        // One value as its axis would write it: the ladder's own precision unless the caller named
        // one, the axis's unit after it, and a date where the axis is a calendar.
        static const char *_axis_text(builder_t builder, const scale_t &scale_value, const axis_options_t &options, float64_t value, int64_t nanoseconds)
        {
            char text[96];
            if (scale_value.kind == scale_kind_t::time)
            {
                date_time_t civil = {};
                date_time_from_epoch(nanoseconds + (int64_t)scale_value.time_offset * 1000000000ll, &civil);
                int64_t span = scale_value.time_maximum - scale_value.time_minimum;
                // the pattern follows the span, for the same reason the ladder's rung does: a
                // read-out to the second over a year of data is noise, and to the day over an hour
                // of it says nothing
                const char *pattern = span < 60ll * 1000000000ll      ? "HH:mm:ss.fff"
                                      : span < 86400ll * 1000000000ll ? "HH:mm:ss"
                                      : span < 30ll * 86400ll * 1000000000ll
                                          ? "MMM D HH:mm"
                                          : "MMM D YYYY";
                date_time_to_string(text, sizeof(text), civil, pattern, options.ticks.names ? options.ticks.names : date_time_names_english());
                return format(builder, "%s", text);
            }
            // The axis's own folding as well, which the read-out and the tooltip never had - an axis
            // labelled 12.5k said 12500 at the pointer - and without rounding: the places the caller
            // named are the folded number's, as on the axis, and the ladder's are the unfolded one's
            // with the point moved.
            bool si = options.ticks.si;
            if (options.decimals)
            {
                scale_format_value(text, sizeof(text), value, options.decimals, si);
            }
            else
            {
                scale_t ladder = scale_nice(scale_value, 5);
                _scale_format_exact(text, sizeof(text), value, scale_label_decimals((ladder.domain_maximum - ladder.domain_minimum) / 5.0), si);
            }
            return options.unit ? format(builder, "%s %s", text, options.unit) : format(builder, "%s", text);
        }

        // A boxed number against an axis, at the pointer: under x, left of y, right of the second y.
        // Held inside the chart's own bounds, since half a number reads as a different number.
        static void _draw_readout(builder_t builder, render_buffer_t buffer, const _chart_tokens_t &tokens, const theme_t &theme_tokens,
                                  allocator_t *scratch, const char *text, vector2_t at, side_t side, rectangle_t bounds)
        {
            if (!text || !text[0])
            {
                return;
            }
            pyco::text::paragraph_t paragraph = pyco::text::layout(tokens.text, tokens.style, string(text), {}, scratch);
            if (!paragraph.lines)
            {
                return; // not laid out, and said: no readout this frame, never an empty box
            }
            float32_t width = paragraph.size.x / scale(builder);
            float32_t height = paragraph.size.y / scale(builder);
            rectangle_t box = {at.x, at.y - height * 0.5f - READOUT_PADDING_Y, width + READOUT_PADDING_X * 2.0f, height + READOUT_PADDING_Y * 2.0f};
            if (side == side_t::below)
            {
                box = {at.x - width * 0.5f - READOUT_PADDING_X, at.y, width + READOUT_PADDING_X * 2.0f, height + READOUT_PADDING_Y * 2.0f};
            }
            else if (side == side_t::left)
            {
                box.x = at.x - box.width;
            }
            box.x = box.x < bounds.x ? bounds.x : box.x;
            box.x = box.x + box.width > bounds.x + bounds.width ? bounds.x + bounds.width - box.width : box.x;
            box.y = box.y < bounds.y ? bounds.y : box.y;
            box.y = box.y + box.height > bounds.y + bounds.height ? bounds.y + bounds.height - box.height : box.y;
            add_rect(buffer, box,
                     {.fill = solid(tokens.crosshair), .corner_radius = corners(theme_tokens.corner_radius * 0.6f)});
            add_text(buffer, paragraph, {box.x + READOUT_PADDING_X, box.y + READOUT_PADDING_Y}, solid(tokens.plot_background));
        }

        // ---- recording -----------------------------------------------------------------------

        _chart_mark_t *_chart_record(builder_t builder, chart_t *chart, _mark_kind_t kind, const series_t &series, const char *label, color_t color)
        {
            if (!chart || !chart->_frame.active)
            {
                set_error("ui: a chart mark outside begin_chart / end_chart");
                return nullptr;
            }
            _chart_frame_t *frame = &chart->_frame;
            if (frame->mark_count >= frame->mark_capacity)
            {
                return nullptr; // CHART_MAXIMUM_SERIES; a chart with more marks than that is a mistake, not a need
            }
            _chart_mark_t *mark = &((_chart_mark_t *)frame->marks)[frame->mark_count];
            *mark = {};
            mark->kind = kind;
            mark->series = series;
            mark->label = label;
            mark->index = frame->mark_count;
            if (color.a > 0.0f)
            {
                mark->color = color;
            }
            else
            {
                mark->color = chart_series_color(context(builder), frame->palette_next, &mark->dashed);
                frame->palette_next++;
            }
            mark->hidden = (chart->hidden_series & (1ull << (mark->index & 63))) != 0;
            frame->mark_count++;
            return mark;
        }

        const scale_t &_chart_y(const chart_t &chart, const _chart_mark_t &mark)
        {
            return mark.secondary ? chart.y2 : chart.y;
        }

        rectangle_t _chart_points(rectangle_t pixels, float32_t points_scale)
        {
            float32_t divisor = points_scale > 0.0f ? points_scale : 1.0f;
            return {pixels.x / divisor, pixels.y / divisor, pixels.width / divisor, pixels.height / divisor};
        }

        rectangle_t _chart_content(rectangle_t solved, const edges_t &padding, float32_t points_scale)
        {
            float32_t divisor = points_scale > 0.0f ? points_scale : 1.0f;
            float32_t inset[4] = {};
            const length_t *sides[4] = {&padding.left, &padding.top, &padding.right, &padding.bottom};
            for (uint32_t side = 0; side < 4; side++)
            {
                inset[side] = !sides[side]->set ? 0.0f : (sides[side]->device_pixels ? sides[side]->value / divisor : sides[side]->value);
            }
            return {inset[0], inset[1], solved.width - inset[0] - inset[2], solved.height - inset[1] - inset[3]};
        }

        vector2_t _chart_project(const chart_t &chart, const _chart_mark_t &mark, float64_t x, float64_t y)
        {
            const scale_t &vertical = _chart_y(chart, mark);
            float32_t px = chart.x.kind == scale_kind_t::time ? scale_project_time(chart.x, (int64_t)x) : scale_project(chart.x, x);
            return {px, scale_project(vertical, y)};
        }

        // ---- the fit -------------------------------------------------------------------------
        // The extent comes from every recorded mark. For a series with a decimation pyramid it is
        // the pyramid's root and costs nothing; below the threshold it is a direct scan of a few
        // thousand values. Either way the fit is never a pass over a long series.

        struct _extent_t
        {
            bool any;
            float64_t minimum, maximum;
        };

        static void _widen(_extent_t *extent, float64_t low, float64_t high)
        {
            if (!isfinite(low) || !isfinite(high))
            {
                return;
            }
            extent->minimum = !extent->any || low < extent->minimum ? low : extent->minimum;
            extent->maximum = !extent->any || high > extent->maximum ? high : extent->maximum;
            extent->any = true;
        }

        // A domain of a single value is widened to that value either side by one rung, or a
        // constant series is a flat line on an axis labelled with one number repeated.
        static void _ensure_span(_extent_t *extent)
        {
            if (!extent->any)
            {
                extent->minimum = 0.0;
                extent->maximum = 1.0;
                extent->any = true;
                return;
            }
            if (extent->maximum - extent->minimum > 1.0e-12)
            {
                return;
            }
            float64_t magnitude = fabs(extent->minimum);
            float64_t pad = magnitude > 1.0e-12 ? magnitude * 0.1 : 1.0;
            extent->minimum -= pad;
            extent->maximum += pad;
        }

        static scale_t _resolve_axis(const axis_options_t &options, const _extent_t &extent, bool force_zero,
                                     float32_t range_minimum, float32_t range_maximum, bool reversed)
        {
            _extent_t fitted = extent;
            _ensure_span(&fitted);
            if (options.kind == scale_kind_t::time)
            {
                int64_t low = options.time_minimum;
                int64_t high = options.time_maximum;
                if (low == 0 && high == 0)
                {
                    low = (int64_t)fitted.minimum;
                    high = (int64_t)fitted.maximum;
                    if (low == high)
                    {
                        high = low + 1000000000ll;
                    }
                }
                scale_t scale = scale_time(low, high, reversed ? range_maximum : range_minimum, reversed ? range_minimum : range_maximum, options.time_offset);
                return scale;
            }
            if (options.kind == scale_kind_t::band)
            {
                uint32_t count = (uint32_t)(fitted.maximum + 1.0 > 0.0 ? fitted.maximum + 1.0 : 1.0);
                return scale_band(count, reversed ? range_maximum : range_minimum, reversed ? range_minimum : range_maximum);
            }
            float64_t low = fitted.minimum;
            float64_t high = fitted.maximum;
            bool explicit_low = options.minimum != 0.0 || options.maximum != 0.0;
            if (explicit_low)
            {
                low = options.minimum;
                high = options.maximum;
            }
            else
            {
                // A bar's length *is* its value, so an axis that started at 40 would draw 41 as ten
                // times the height of 40. The fit cannot turn this off; setting `minimum` outright
                // still can, because that is an explicit choice rather than a fit.
                if (force_zero || options.zero)
                {
                    low = low > 0.0 ? 0.0 : low;
                    high = high < 0.0 ? 0.0 : high;
                }
            }
            if (options.kind == scale_kind_t::logarithmic)
            {
                if (low <= 0.0)
                {
                    low = high > 0.0 ? high * 1.0e-3 : 1.0;
                }
                scale_t scale = scale_logarithmic(low, high, reversed ? range_maximum : range_minimum, reversed ? range_minimum : range_maximum);
                return !explicit_low && !options.no_nice ? scale_nice(scale) : scale;
            }
            scale_t scale = scale_linear(low, high, reversed ? range_maximum : range_minimum, reversed ? range_minimum : range_maximum);
            return !explicit_low && !options.no_nice ? scale_nice(scale) : scale;
        }

        // A view a gesture left is the domain, whatever the data says - until a reset, which is
        // what clears it. The range is always the plot's: a view is about *what* is shown and
        // never about where.
        static void _apply_view(chart_t *chart)
        {
            if (!chart->view_set)
            {
                return;
            }
            if (chart->x.kind == scale_kind_t::time)
            {
                chart->x.time_minimum = chart->view_time_minimum;
                chart->x.time_maximum = chart->view_time_maximum;
            }
            else if (chart->x.kind != scale_kind_t::band)
            {
                chart->x.domain_minimum = chart->view_x_minimum;
                chart->x.domain_maximum = chart->view_x_maximum;
            }
            chart->y.domain_minimum = chart->view_y_minimum;
            chart->y.domain_maximum = chart->view_y_maximum;
        }

        // The sheet itself: measured, placed beside the pick, flipped at the plot's far edge and
        // held inside the chart. Shared by every path that fills rows, so the placement rule has
        // one home - two copies of it would drift the first time one of them moved.
        static void _draw_tooltip_sheet(builder_t builder, chart_t *chart, render_buffer_t buffer, const _chart_tokens_t &tokens, allocator_t *scratch,
                                        const char **rows, const color_t *swatches, uint32_t row_count, rectangle_t plot, rectangle_t bounds)
        {
            if (row_count < 2)
            {
                return; // a heading with nothing under it says less than the crosshair already did
            }
            const theme_t &theme_tokens = theme(builder);
            float32_t line_height = 0.0f;
            float32_t widest = 0.0f;
            for (uint32_t index = 0; index < row_count; index++)
            {
                vector2_t size = pyco::text::measure(tokens.text, tokens.style, string(rows[index]));
                float32_t width = size.x / scale(builder) + (swatches[index].a > 0.0f ? TOOLTIP_SWATCH + 5.0f : 0.0f);
                widest = width > widest ? width : widest;
                line_height = size.y / scale(builder) > line_height ? size.y / scale(builder) : line_height;
            }
            rectangle_t sheet = {chart->picked.position.x + TOOLTIP_GAP, chart->picked.position.y - line_height,
                                 widest + TOOLTIP_PADDING * 2.0f, (float32_t)row_count * line_height + TOOLTIP_PADDING * 2.0f};
            // flipped rather than clamped on x: a sheet slid back over its own anchor hides the
            // sample it is about, which is the one thing it must not cover
            if (sheet.x + sheet.width > plot.x + plot.width)
            {
                sheet.x = chart->picked.position.x - TOOLTIP_GAP - sheet.width;
            }
            sheet.x = sheet.x < bounds.x ? bounds.x : sheet.x;
            sheet.y = sheet.y < bounds.y ? bounds.y : sheet.y;
            sheet.y = sheet.y + sheet.height > bounds.y + bounds.height ? bounds.y + bounds.height - sheet.height : sheet.y;

            add_rect(buffer, sheet,
                     {.fill = solid(theme_tokens.background_raised),
                      .border = solid(theme_tokens.border),
                      .border_width = pixels(1),
                      .corner_radius = corners(theme_tokens.corner_radius),
                      .shadow = {.blur = points(10.0f), .offset = {0.0f, 2.0f}, .color = _fade({0.0f, 0.0f, 0.0f, 1.0f}, 0.28f)}});
            for (uint32_t index = 0; index < row_count; index++)
            {
                float32_t row_y = sheet.y + TOOLTIP_PADDING + (float32_t)index * line_height;
                float32_t text_x = sheet.x + TOOLTIP_PADDING;
                if (swatches[index].a > 0.0f)
                {
                    add_rect(buffer, {text_x, row_y + (line_height - TOOLTIP_SWATCH) * 0.5f, TOOLTIP_SWATCH, TOOLTIP_SWATCH},
                             {.fill = solid(swatches[index]), .corner_radius = corners(2.0f)});
                    text_x += TOOLTIP_SWATCH + 5.0f;
                }
                pyco::text::paragraph_t paragraph = pyco::text::layout(tokens.text, tokens.style, string(rows[index]), {}, scratch);
                color_t ink = index == 0 ? tokens.axis_label : tokens.axis_title;
                add_text(buffer, paragraph, {text_x, row_y}, solid(ink));
            }
        }

        // A channel is a number the reader can only guess at from the drawing, which is the whole
        // reason it was mapped: a bubble's area *is* a value and a marker's place on a ramp *is* a
        // value, so a tooltip giving x and y alone leaves unsaid the one quantity the mark was
        // chosen for - the same rule that makes a candle say four numbers and a box five. Only the
        // caller can name them (`size_label` / `color_label`), and the precision is a ladder over
        // the channel's **own** extent: a channel is on no axis, so y's decimals are about a
        // different quantity's roundness.
        static void _scatter_channel_rows(builder_t builder, const _chart_mark_t &mark, uint32_t at, const char **rows, color_t *swatches,
                                          uint32_t *row_count, uint32_t maximum)
        {
            if (mark.kind != _mark_kind_t::scatter)
            {
                return;
            }
            const scatter_options_t &scatter = mark.options.scatter;
            chart_sample_t sample = {};
            if ((!scatter.size_channel && !scatter.color_channel) || !_series_sample(mark.series, at, &sample))
            {
                return;
            }
            for (uint32_t channel = 0; channel < 2 && *row_count < maximum; channel++)
            {
                bool is_size = channel == 0;
                float64_t number = is_size ? sample.size : sample.color;
                if ((is_size ? !scatter.size_channel : !scatter.color_channel) || !isfinite(number))
                {
                    continue;
                }
                float64_t low = 0.0;
                float64_t high = 0.0;
                series_extent(mark.series, is_size ? mark.series.size : mark.series.color, &low, &high);
                const char *name = is_size ? scatter.size_label : scatter.color_label;
                char text[64];
                scale_format_value(text, sizeof(text), number, _channel_decimals(low, high), false);
                rows[*row_count] = format(builder, "%s  %s", name ? name : (is_size ? "size" : "color"), text);
                swatches[*row_count] = {};
                (*row_count)++;
            }
        }

        // One row's text: the caller's formatter where there is one, else the value against its own
        // axis with the mark's name in front of it - and a bare number where the mark has no name.
        // A span's two ends as one number, smaller first, on the axis it is along: what a floating bar,
        // a range band, an error bar and a gantt's bar draw, which their rows say rather than a `y`
        // they need not have - a floating bar and a range band both said "0" there.
        static const char *_span_text(builder_t builder, const scale_t &axis_scale, const axis_options_t &axis, float64_t low, float64_t high)
        {
            float64_t smaller = low < high ? low : high;
            float64_t larger = low < high ? high : low;
            return format(builder, "%s - %s", _axis_text(builder, axis_scale, axis, smaller, (int64_t)smaller),
                          _axis_text(builder, axis_scale, axis, larger, (int64_t)larger));
        }

        static bool _is_range_band(const _chart_mark_t &mark) { return mark.kind == _mark_kind_t::area && mark.options.area.range; }

        // A row of a mark made of points, or null for a sample it draws nothing at.
        static const char *_tooltip_row_text(builder_t builder, chart_t *chart, const chart_options_t &options, const _chart_mark_t &mark,
                                             uint32_t index, uint32_t at, float64_t value, allocator_t *scratch)
        {
            chart_sample_t span = {};
            if (_is_range_band(mark) && (!_series_sample(mark.series, at, &span) || !isfinite(span.low) || !isfinite(span.high)))
            {
                return nullptr;
            }
            if (!_is_range_band(mark) && !isfinite(value))
            {
                return nullptr;
            }
            if (options.format)
            {
                chart_point_t row_point = chart->picked;
                row_point.series = index;
                row_point.index = at;
                row_point.y = value;
                const char *text = options.format(options.format_user_data, row_point, index, scratch);
                if (text)
                {
                    return text;
                }
            }
            const scale_t &vertical = _chart_y(*chart, mark);
            const axis_options_t &axis = mark.secondary ? options.y2 : options.y;
            const char *number = _is_range_band(mark) ? _span_text(builder, vertical, axis, span.low, span.high) : _axis_text(builder, vertical, axis, value, 0);
            return mark.label ? format(builder, "%s  %s", mark.label, number) : number;
        }

        // Where a mark stands and what it measures, said once. Most marks stand along x and measure up
        // y; a horizontal bar and a horizontal error bar are the swap - each sample's place down y (its
        // band, or its index) and its value along x - so their heading reads the place off y and their
        // value is said on x. A test of the horizontal *bar* alone was how a horizontal error bar's
        // tooltip came to name its place off x - its index, with x's unit - and its value with y's.
        static bool _place_on_y(const _chart_mark_t &mark)
        {
            return (mark.kind == _mark_kind_t::bar && mark.options.bar.horizontal) ||
                   (mark.kind == _mark_kind_t::error_bars && mark.options.error_bars.horizontal) || mark.kind == _mark_kind_t::gantt;
        }

        // Which place a picked sample names on its band axis: its index, or a gantt's row - several of
        // whose tasks may share one.
        static uint32_t _place_index(const _chart_mark_t &mark, uint32_t index)
        {
            chart_sample_t sample = {};
            if (mark.kind != _mark_kind_t::gantt || !_series_sample(mark.series, index, &sample))
            {
                return index;
            }
            float64_t row = _gantt_row(mark.series, index, sample);
            return isfinite(row) && row >= 0.0 ? (uint32_t)(row + 0.5) : index;
        }

        uint32_t _chart_tooltip_rows(builder_t builder, chart_t *chart, chart_tooltip_t kind, const char **rows, color_t *swatches, uint32_t capacity)
        {
            const _chart_frame_t *frame = &chart->_frame;
            const chart_options_t &options = frame->options;
            _chart_mark_t *marks = (_chart_mark_t *)frame->marks;
            allocator_t *scratch = allocator_temporary();
            uint32_t row_count = 0;
            if (!chart->picked.valid || chart->picked.series >= frame->mark_count || capacity < 2)
            {
                return 0;
            }

            // The heading: where on x this is, which every row shares and so is said once. A mark
            // that draws an *area* names the thing itself instead - a weekday, a cell, a slice -
            // because "the x value at the middle of a bar" is not what a reader is pointing at.
            _chart_mark_t *picked_mark = &marks[chart->picked.series];
            const scale_t &picked_vertical = _chart_y(*chart, *picked_mark);
            const axis_options_t &picked_axis = picked_mark->secondary ? options.y2 : options.y;
            bool area_mark = picked_mark->kind != _mark_kind_t::line && picked_mark->kind != _mark_kind_t::area &&
                             picked_mark->kind != _mark_kind_t::scatter;
            const char *heading = nullptr;
            // A mark standing down y names its place off y - a horizontal bar's weekday is there, and
            // reading it off x named the wrong axis and showed an index where the weekday belonged -
            // and measures along x, so its value is said with x's unit and x's decimals.
            bool place_on_y = _place_on_y(*picked_mark);
            const axis_options_t &band_axis = place_on_y ? picked_axis : options.x;
            const scale_t &band_scale = place_on_y ? picked_vertical : chart->x;
            const axis_options_t &value_axis = place_on_y ? options.x : picked_axis;
            const scale_t &value_scale = place_on_y ? chart->x : picked_vertical;
            uint32_t place = _place_index(*picked_mark, chart->picked.index);
            if (area_mark && band_scale.kind == scale_kind_t::band && place < band_axis.name_count && band_axis.names)
            {
                heading = band_axis.names[place];
            }
            if (!heading && picked_mark->kind == _mark_kind_t::heatmap)
            {
                const heatmap_options_t &heat = picked_mark->options.heatmap;
                heading = heat.columns ? format(builder, "row %u, column %u", chart->picked.index / heat.columns + 1,
                                                chart->picked.index % heat.columns + 1)
                                       : nullptr;
            }
            if (!heading && picked_mark->kind == _mark_kind_t::pie)
            {
                const pie_options_t &pie = picked_mark->options.pie;
                heading = pie.names && chart->picked.index < pie.name_count ? pie.names[chart->picked.index] : nullptr;
            }
            if (!heading && picked_mark->kind == _mark_kind_t::histogram && picked_mark->derived_count)
            {
                float64_t width = (picked_mark->derived_high - picked_mark->derived_low) / (float64_t)picked_mark->derived_count;
                float64_t from = picked_mark->derived_low + width * (float64_t)chart->picked.index;
                heading = format(builder, "%s - %s", _axis_text(builder, chart->x, options.x, from, 0),
                                 _axis_text(builder, chart->x, options.x, from + width, 0));
            }
            if (!heading)
            {
                // the place itself, on the axis it is on: a mark standing down y stands at its index there
                heading = place_on_y ? _axis_text(builder, picked_vertical, picked_axis, (float64_t)place, 0)
                                     : _axis_text(builder, chart->x, options.x, chart->picked.x, chart->picked.nanoseconds);
            }
            rows[row_count] = heading;
            swatches[row_count] = {};
            row_count++;

            // A mark that answers alone - every one that draws an area, and the ones whose sample is
            // several numbers - asks the app's formatter first, as the shared rows below do: it was
            // asked for those alone, so a bar's, a pie's or a candle's row never reached it.
            if (area_mark && options.format)
            {
                const char *text = options.format(options.format_user_data, chart->picked, chart->picked.series, scratch);
                if (text)
                {
                    rows[row_count] = text;
                    swatches[row_count] = picked_mark->color;
                    row_count++;
                    return row_count;
                }
            }

            // The marks whose sample is several numbers say all of them: a candle is four, a box is
            // five, and showing one of them would be choosing arbitrarily which the reader wanted.
            if (picked_mark->kind == _mark_kind_t::candlestick || picked_mark->kind == _mark_kind_t::box ||
                picked_mark->kind == _mark_kind_t::gantt)
            {
                chart_sample_t sample = {};
                _series_sample(picked_mark->series, chart->picked.index, &sample);
                static const char *CANDLE_NAMES[4] = {"open", "high", "low", "close"};
                static const char *BOX_NAMES[5] = {"maximum", "upper quartile", "median", "lower quartile", "minimum"};
                if (picked_mark->kind == _mark_kind_t::candlestick)
                {
                    float64_t numbers[4] = {sample.open, sample.high, sample.low, sample.y};
                    for (uint32_t index = 0; index < 4 && row_count < capacity; index++)
                    {
                        rows[row_count] = format(builder, "%s  %s", CANDLE_NAMES[index],
                                                 _axis_text(builder, picked_vertical, picked_axis, numbers[index], 0));
                        swatches[row_count] = index == 3 ? picked_mark->color : color_t{};
                        row_count++;
                    }
                }
                else if (picked_mark->kind == _mark_kind_t::box && picked_mark->derived_count >= 5)
                {
                    for (uint32_t index = 0; index < 5 && row_count < capacity; index++)
                    {
                        rows[row_count] = format(builder, "%s  %s", BOX_NAMES[index],
                                                 _axis_text(builder, picked_vertical, picked_axis, picked_mark->derived[4 - index], 0));
                        swatches[row_count] = index == 2 ? picked_mark->color : color_t{};
                        row_count++;
                    }
                }
                else
                {
                    rows[row_count] = _span_text(builder, chart->x, options.x, sample.low, sample.high);
                    swatches[row_count] = picked_mark->color;
                    row_count++;
                }
                return row_count;
            }
            // A mark with an area is hovered one at a time, so it answers alone: the shared form is
            // for a line's x, where every series genuinely has a value at the same place.
            if (area_mark)
            {
                const char *number = nullptr;
                if (picked_mark->kind == _mark_kind_t::error_bars)
                {
                    // What an error bar draws is its two ends - its sample's own value belongs to
                    // whatever it decorates, which answers for itself - so it says both, from the
                    // drawing's own function: the sheet cannot state an interval the whisker does not span.
                    chart_sample_t sample = {};
                    float64_t low = 0.0;
                    float64_t high = 0.0;
                    if (!_series_sample(picked_mark->series, chart->picked.index, &sample) ||
                        !_error_bar_ends(picked_mark->options.error_bars, sample, &low, &high))
                    {
                        return row_count;
                    }
                    number = _span_text(builder, value_scale, value_axis, low, high);
                }
                else if (picked_mark->kind == _mark_kind_t::bar && picked_mark->options.bar.floating)
                {
                    // a floating bar is the span it draws, low to high
                    chart_sample_t sample = {};
                    if (!_series_sample(picked_mark->series, chart->picked.index, &sample) || !isfinite(sample.low) || !isfinite(sample.high))
                    {
                        return row_count;
                    }
                    number = _span_text(builder, value_scale, value_axis, sample.low, sample.high);
                }
                else
                {
                    number = _axis_text(builder, value_scale, value_axis, chart->picked.y, 0);
                }
                rows[row_count] = picked_mark->label ? format(builder, "%s  %s", picked_mark->label, number) : number;
                swatches[row_count] = picked_mark->color;
                row_count++;
                return row_count;
            }

            // A label is what puts a mark in the list **among others**, which is how a caller says
            // "this one is a decoration" - the fill under a line, a shadow series - without a second
            // flag for it. It was also, wrongly, what decided whether a chart answered at all: a
            // scatter of bubbles - one mark, legend hidden, nothing named - showed no tooltip, while
            // an unlabelled *area* mark beside it (a histogram, a heatmap) answered, since that
            // branch never asks about a label. The same chart answering or not depending on which
            // side of the point-versus-area split it fell is not a rule anyone could state; the
            // second half of it is below, where nothing else has answered.
            for (uint32_t index = 0; index < frame->mark_count && row_count < capacity; index++)
            {
                _chart_mark_t *mark = &marks[index];
                bool picked = index == chart->picked.series;
                if (mark->hidden || !mark->label || mark->kind == _mark_kind_t::reference || mark->kind == _mark_kind_t::custom)
                {
                    continue;
                }
                if (kind == chart_tooltip_t::point && !picked)
                {
                    continue;
                }
                // the sample this series has at the picked x. For the picked series that is the
                // pick itself; for the others it is the nearest on x, which is what "shared" means.
                uint32_t at = chart->picked.index;
                float64_t value = chart->picked.y;
                if (!picked)
                {
                    if (!mark->series.ordered || mark->series.count == 0)
                    {
                        continue;
                    }
                    uint32_t low = 0;
                    uint32_t high = mark->series.count - 1;
                    while (low < high)
                    {
                        uint32_t middle = low + (high - low) / 2;
                        float64_t middle_x = _series_x(mark->series, middle);
                        if (middle_x < chart->picked.x)
                        {
                            low = middle + 1;
                        }
                        else
                        {
                            high = middle;
                        }
                    }
                    at = low;
                    chart_sample_t sample = {};
                    if (!_series_sample(mark->series, at, &sample))
                    {
                        continue;
                    }
                    value = sample.y;
                }
                const char *text = _tooltip_row_text(builder, chart, options, *mark, index, at, value, scratch);
                if (!text)
                {
                    continue;
                }
                rows[row_count] = text;
                swatches[row_count] = mark->color;
                row_count++;
                if (picked)
                {
                    _scatter_channel_rows(builder, *mark, at, rows, swatches, &row_count, capacity);
                }
            }

            // And the second half of the rule is "**nothing else answered**" rather than "nothing
            // else is named": a `point` tooltip lists the picked mark alone, and a named series can
            // drop out of the list for reasons of its own - unordered, no sample at that x, not
            // finite. Asked that way the fill under a labelled line is still a decoration (the line
            // answered, so the fill adds no second row for the same number), and a chart whose one
            // series is unnamed states its bare number instead of saying nothing at all.
            if (row_count < 2 && !picked_mark->hidden && !picked_mark->label && picked_mark->kind != _mark_kind_t::reference &&
                picked_mark->kind != _mark_kind_t::custom)
            {
                const char *text = _tooltip_row_text(builder, chart, options, *picked_mark, chart->picked.series, chart->picked.index, chart->picked.y, scratch);
                if (text)
                {
                    rows[row_count] = text;
                    swatches[row_count] = picked_mark->color;
                    row_count++;
                    _scatter_channel_rows(builder, *picked_mark, chart->picked.index, rows, swatches, &row_count, capacity);
                }
            }

            return row_count;
        }

        // The tooltip at the picked sample. Drawn into the chart's own buffer rather than opened as
        // a floating layer: the pick moves with every mouse motion, and a layer per frame would
        // carry the core's dwell and an anchor element that does not exist. It is placed beside the
        // pointer and flipped at the edges, which is what every charting library does and what a
        // reader expects.
        static void _draw_tooltip(builder_t builder, chart_t *chart, render_buffer_t buffer, const _chart_tokens_t &tokens, allocator_t *scratch,
                                  chart_tooltip_t kind, rectangle_t plot, rectangle_t bounds)
        {
            const char *rows[CHART_TOOLTIP_MAXIMUM_ROWS];
            color_t swatches[CHART_TOOLTIP_MAXIMUM_ROWS];
            uint32_t row_count = _chart_tooltip_rows(builder, chart, kind, rows, swatches, CHART_TOOLTIP_MAXIMUM_ROWS);
            _draw_tooltip_sheet(builder, chart, buffer, tokens, scratch, rows, swatches, row_count, plot, bounds);
        }

        // ---- the frame -----------------------------------------------------------------------

        // ---- the gestures ---------------------------------------------------------------------
        // Resolved here, in begin_chart, against **last frame's** scales - which is right rather
        // than a compromise. The core resolves input at `begin` against the previous frame's tree,
        // so the pointer position this frame is a position in the plot as it was last drawn, and
        // last frame's scales are exactly what turns it back into a value. The new domain then
        // goes into chart_t's view and end_chart resolves the axes with it, so a pan moves the
        // chart in the frame the pointer moved and not one later.
        //
        // `item_t::pointer` is in **pixels** in the item's own space; everything a chart places is
        // in points, so every read divides by the builder's scale.

        static void _chart_store_view(chart_t *chart, const scale_t &x, const scale_t &y)
        {
            chart->view_set = true;
            chart->view_x_minimum = x.domain_minimum;
            chart->view_x_maximum = x.domain_maximum;
            chart->view_time_minimum = x.time_minimum;
            chart->view_time_maximum = x.time_maximum;
            chart->view_y_minimum = y.domain_minimum;
            chart->view_y_maximum = y.domain_maximum;
        }

        static void _chart_gestures(builder_t builder, chart_t *chart, const item_t &item, const chart_options_t &options)
        {
            _chart_frame_t *frame = &chart->_frame;
            float32_t points_scale = scale(builder);                                     // a travel since the press is this frame's to say in points
            frame->pointer = {item.pointer.x / item.scale, item.pointer.y / item.scale}; // last frame's pixels, by the scale they were solved at
            frame->pointer_inside = item.hovered || item.held;
            if (!options.interactions || !scale_valid(chart->x))
            {
                return;
            }
            // A double click resets to the fit. Checked before the drag, because a reset that ran
            // after a pan would be undone by the same frame's motion.
            if ((options.interactions & CHART_RESET) && item.double_clicked)
            {
                chart->view_set = false;
                chart->event.domain_changed = true;
                return;
            }
            uint32_t held = modifiers(builder);
            bool box_zoom = (options.interactions & CHART_BOX_ZOOM) && (held & (application::MODIFIER_SHIFT | application::MODIFIER_ALT)) != 0;
            bool brushing = (options.interactions & (CHART_BRUSH_X | CHART_BRUSH_XY)) != 0 && !box_zoom;

            if (item.wheel.y != 0.0f && (options.interactions & (CHART_ZOOM | CHART_WHEEL_ZOOM)))
            {
                // the value under the pointer does not move, which is the whole specification of a
                // wheel zoom and what its case asserts
                float32_t factor = item.wheel.y > 0.0f ? 1.0f + item.wheel.y * 0.12f : 1.0f / (1.0f - item.wheel.y * 0.12f);
                factor = factor < 0.2f ? 0.2f : (factor > 5.0f ? 5.0f : factor);
                // Control and Super are the **gate** - they are what lets the wheel reach a chart
                // inside a scroll container at all - so they cannot also mean "x only", which is
                // what they meant before the gate existed. The result was a value axis that never
                // zoomed, and on a band x that is the whole chart: a bar chart could not be zoomed
                // at all. Shift narrows the zoom to x and Alt to y; neither is the gate.
                bool only_x = (held & application::MODIFIER_SHIFT) != 0;
                bool only_y = (held & application::MODIFIER_ALT) != 0;
                scale_t x = only_y ? chart->x : scale_zoom(chart->x, frame->pointer.x, factor);
                scale_t y = only_x ? chart->y : scale_zoom(chart->y, frame->pointer.y, factor);
                _chart_store_view(chart, x, y);
                chart->event.domain_changed = true;
            }
            if (item.pinch_scale > 0.0f && item.pinch_scale != 1.0f && (options.interactions & (CHART_ZOOM | CHART_WHEEL_ZOOM)))
            {
                scale_t x = scale_zoom(chart->x, frame->pointer.x, item.pinch_scale);
                scale_t y = scale_zoom(chart->y, frame->pointer.y, item.pinch_scale);
                _chart_store_view(chart, x, y);
                chart->event.domain_changed = true;
            }

            if (item.pressed)
            {
                frame->gesture_origin = frame->pointer;
                chart->_press_x_minimum = chart->x.domain_minimum;
                chart->_press_x_maximum = chart->x.domain_maximum;
                chart->_press_y_minimum = chart->y.domain_minimum;
                chart->_press_y_maximum = chart->y.domain_maximum;
                chart->_press_time_minimum = chart->x.time_minimum;
                chart->_press_time_maximum = chart->x.time_maximum;
            }
            if (item.dragging && (box_zoom || brushing))
            {
                // the rectangle or the span is drawn by end_chart, which is where the plot is
                frame->selecting = true;
                frame->selection_from = {frame->gesture_origin.x, frame->gesture_origin.y};
                frame->selection_to = frame->pointer;
                frame->selection_is_box = box_zoom;
                if (brushing)
                {
                    chart->event.brushed = true;
                }
            }
            else if (item.dragging && (options.interactions & CHART_PAN))
            {
                // absolute travel from the press against the domain the press began in, never
                // accumulated deltas: the property grid's divider rule, for the same reason
                scale_t x = chart->x;
                scale_t y = chart->y;
                x.domain_minimum = chart->_press_x_minimum;
                x.domain_maximum = chart->_press_x_maximum;
                x.time_minimum = chart->_press_time_minimum;
                x.time_maximum = chart->_press_time_maximum;
                y.domain_minimum = chart->_press_y_minimum;
                y.domain_maximum = chart->_press_y_maximum;
                x = scale_pan(x, item.drag_total.x / points_scale);
                y = scale_pan(y, item.drag_total.y / points_scale);
                _chart_store_view(chart, x, y);
                chart->event.domain_changed = true;
            }
            if (item.drag_ended && frame->selecting)
            {
                vector2_t from = frame->selection_from;
                vector2_t to = frame->pointer;
                if (frame->selection_is_box && fabsf(to.x - from.x) > 4.0f && fabsf(to.y - from.y) > 4.0f)
                {
                    scale_t x = chart->x;
                    scale_t y = chart->y;
                    if (chart->x.kind == scale_kind_t::time)
                    {
                        int64_t low = scale_invert_time(chart->x, from.x < to.x ? from.x : to.x);
                        int64_t high = scale_invert_time(chart->x, from.x < to.x ? to.x : from.x);
                        x.time_minimum = low;
                        x.time_maximum = high;
                    }
                    else
                    {
                        float64_t low = scale_invert(chart->x, from.x < to.x ? from.x : to.x);
                        float64_t high = scale_invert(chart->x, from.x < to.x ? to.x : from.x);
                        x.domain_minimum = low;
                        x.domain_maximum = high;
                    }
                    float64_t low = scale_invert(chart->y, from.y < to.y ? to.y : from.y);
                    float64_t high = scale_invert(chart->y, from.y < to.y ? from.y : to.y);
                    y.domain_minimum = low;
                    y.domain_maximum = high;
                    _chart_store_view(chart, x, y);
                    chart->event.domain_changed = true;
                }
                else if (!frame->selection_is_box)
                {
                    chart->event.brush_ended = true;
                    float64_t low = scale_invert(chart->x, from.x < to.x ? from.x : to.x);
                    float64_t high = scale_invert(chart->x, from.x < to.x ? to.x : from.x);
                    chart->event.brush_minimum = low;
                    chart->event.brush_maximum = high;
                    if (chart->x.kind == scale_kind_t::time)
                    {
                        chart->event.brush_time_minimum = scale_invert_time(chart->x, from.x < to.x ? from.x : to.x);
                        chart->event.brush_time_maximum = scale_invert_time(chart->x, from.x < to.x ? to.x : from.x);
                    }
                }
                frame->selecting = false;
            }
        }

        bool begin_chart(builder_t builder, chart_t *chart, const chart_options_t &options, source_t source)
        {
            if (!chart)
            {
                return false;
            }
            *&chart->_frame = {};
            chart->picked = {};
            chart->event = {};
            _chart_frame_t *frame = &chart->_frame;
            frame->options = options;
            box_t box = options.box;
            if (!box.id)
            {
                box.id = "chart";
            }
            if (box.width.kind == extent_kind_t::fit && box.height.kind == extent_kind_t::fit)
            {
                box.width = grow();
                box.height = grow();
            }
            box.overflow = overflow_t::clip; // an element clips its own render buffer, which is the exact clip
            const _chart_tokens_t tokens = _chart_tokens(builder);
            // The frame's style **merged** over the ground, field by field, as the option says: it was
            // taken whole and only when it set a fill, so a border alone was dropped.
            style_t ground = {};
            ground.fill = solid(tokens.plot_background);
            box.style = merge_style(merge_style(ground, box.style), options.style);
            item_options_t item_options = {};
            item_options.buttons = POINTER_BUTTON_LEFT | POINTER_BUTTON_RIGHT;
            item_options.drag = (options.interactions & (CHART_PAN | CHART_BOX_ZOOM | CHART_BRUSH_X | CHART_BRUSH_XY)) != 0;
            item_options.wheel = (options.interactions & (CHART_ZOOM | CHART_WHEEL_ZOOM)) != 0;
            // gated always, and a mouse's notch let through where the chart owns its space: see CHART_WHEEL_ZOOM
            item_options.wheel_modifiers = application::MODIFIER_CONTROL | application::MODIFIER_SUPER;
            item_options.wheel_notched = (options.interactions & CHART_WHEEL_ZOOM) != 0;
            item_options.pinch = (options.interactions & CHART_ZOOM) != 0;
            item_options.cursor = options.crosshair ? application::cursor_t::crosshair : application::cursor_t::arrow;
            item_options.role = role_t::image;
            item_options.label = options.title;
            item_t item = begin_item(builder, box, item_options, source);
            frame->active = true;
            frame->chart_id = item.id;
            frame->element = item.element.index;
            frame->bounds = _chart_points(item.rectangle, item.scale); // last frame's, by the scale it was solved at: the first estimate, exact from the second frame on
            frame->mark_capacity = CHART_MAXIMUM_SERIES;
            frame->marks = allocate_array<_chart_mark_t>(allocator_temporary(), CHART_MAXIMUM_SERIES);
            if (!frame->marks)
            {
                frame->mark_capacity = 0;
            }
            chart->event.clicked = item.clicked;
            chart->event.context_menu = item.right_clicked;
            _chart_gestures(builder, chart, item, options);
            return true;
        }

        void chart_custom(builder_t builder, chart_t *chart, chart_draw_t draw, void *user_data, const custom_options_t &options)
        {
            _chart_mark_t *mark = _chart_record(builder, chart, _mark_kind_t::custom, {}, options.label, options.color);
            if (!mark)
            {
                return;
            }
            mark->draw = draw;
            mark->user_data = user_data;
            mark->options.custom = options;
            mark->has_extent = options.has_extent;
            mark->x_minimum = options.x_minimum;
            mark->x_maximum = options.x_maximum;
            mark->y_minimum = options.y_minimum;
            mark->y_maximum = options.y_maximum;
        }

        void chart_reset_view(chart_t *chart)
        {
            if (chart)
            {
                chart->view_set = false;
            }
        }

        // The nearest sample. Two cases, and they are genuinely different: a series the caller has
        // said is ordered on x needs no index at all - invert the pointer and binary-search the
        // channel, O(log n) and no memory - while an unordered scatter is a linear walk in *screen*
        // space, which is what "nearest" means for a cloud with no x ordering.
        static void _chart_pick(chart_t *chart, _chart_mark_t *marks, uint32_t count, chart_pick_t pick)
        {
            float64_t best = 1.0e30;
            chart_point_t found = {};
            for (uint32_t mark_index = 0; mark_index < count; mark_index++)
            {
                _chart_mark_t *mark = &marks[mark_index];
                if (mark->hidden || mark->series.count == 0 || mark->kind == _mark_kind_t::custom)
                {
                    continue;
                }
                const series_t &series = mark->series;
                // A mark that draws an area answers by containment, which is exact and is what a
                // reader means by hovering a bar. Only the marks made of points fall through to the
                // distance walk below.
                uint32_t inside = mark->kind == _mark_kind_t::pie ? _chart_pie_at(*chart, *mark, chart->_frame.pointer)
                                                                  : _chart_mark_at(*chart, *mark, chart->_frame.pointer);
                bool has_area = mark->kind != _mark_kind_t::line && mark->kind != _mark_kind_t::area && mark->kind != _mark_kind_t::scatter &&
                                mark->kind != _mark_kind_t::error_bars;
                if (has_area)
                {
                    if (inside >= (mark->kind == _mark_kind_t::histogram ? mark->derived_count : series.count))
                    {
                        continue; // the pointer is in none of this mark's areas
                    }
                    chart_sample_t sample = {};
                    if (mark->kind != _mark_kind_t::histogram && !_series_sample(series, inside, &sample))
                    {
                        continue;
                    }
                    // an area is hit or not, so there is nothing to be nearer than: the first mark
                    // whose area contains the pointer is the answer, and a later one only wins by
                    // being drawn over it - which is the order they are walked in
                    best = 0.0;
                    float64_t x = mark->kind == _mark_kind_t::histogram
                                      ? mark->derived_low + (mark->derived_high - mark->derived_low) * ((float64_t)inside + 0.5) / (float64_t)mark->derived_count
                                      : (chart->x.kind == scale_kind_t::time ? (float64_t)sample.nanoseconds : sample.x);
                    float64_t y = mark->kind == _mark_kind_t::histogram ? mark->derived[inside] : sample.y;
                    found = {true, mark_index, inside, x, y, sample.nanoseconds, {chart->_frame.pointer.x, chart->_frame.pointer.y}};
                    continue;
                }
                // An error bar is a point where it stands - over the bar it decorates, so at a band's
                // centre on a band axis, and its value along x when it is horizontal - which only the
                // drawing's own function knows: projecting the sample put the pick half a band from the
                // whisker, and a horizontal one on the wrong axis altogether.
                if (mark->kind == _mark_kind_t::error_bars)
                {
                    bool horizontal = mark->options.error_bars.horizontal;
                    uint32_t stride = series.count > 4096 ? series.count / 4096 : 1;
                    for (uint32_t index = 0; index < series.count; index += stride)
                    {
                        // what the drawing and the fit skip, the pick skips: a sample with no ends
                        // has no whisker for a tooltip to answer for
                        chart_sample_t sample = {};
                        float64_t low = 0.0;
                        float64_t high = 0.0;
                        if (!_series_sample(series, index, &sample) || !isfinite(sample.y) || !_error_bar_ends(mark->options.error_bars, sample, &low, &high))
                        {
                            continue;
                        }
                        vector2_t at = _error_bar_point(*chart, *mark, index, sample);
                        float64_t dx = (float64_t)at.x - (float64_t)chart->_frame.pointer.x;
                        float64_t dy = (float64_t)at.y - (float64_t)chart->_frame.pointer.y;
                        float64_t along = horizontal ? dy : dx; // across the axis the bars stand on
                        float64_t distance = pick == chart_pick_t::nearest_x ? fabs(along) : dx * dx + dy * dy;
                        if (distance < best)
                        {
                            best = distance;
                            found = {true, mark_index, index, sample.x, sample.y, sample.nanoseconds, at};
                        }
                    }
                    continue;
                }
                uint32_t candidate = 0;
                if (pick == chart_pick_t::nearest_x && series.ordered && series.x.data && !series.sample)
                {
                    float64_t target = chart->x.kind == scale_kind_t::time ? (float64_t)scale_invert_time(chart->x, chart->_frame.pointer.x)
                                                                           : scale_invert(chart->x, chart->_frame.pointer.x);
                    uint32_t low = 0;
                    uint32_t high = series.count - 1;
                    while (low < high)
                    {
                        uint32_t middle = low + (high - low) / 2;
                        if (series_value(series.x, middle) < target)
                        {
                            low = middle + 1;
                        }
                        else
                        {
                            high = middle;
                        }
                    }
                    candidate = low;
                    // the binary search lands on the first sample at or past the target; its
                    // neighbour may be nearer, and a pick that is one sample out is a tooltip
                    // naming the wrong point
                    if (candidate && fabs(series_value(series.x, candidate - 1) - target) < fabs(series_value(series.x, candidate) - target))
                    {
                        candidate--;
                    }
                    chart_sample_t sample = {};
                    vector2_t at = {};
                    if (!_chart_point_at(*chart, *mark, candidate, &sample, &at))
                    {
                        continue;
                    }
                    float64_t distance = fabs((float64_t)at.x - (float64_t)chart->_frame.pointer.x);
                    if (distance < best)
                    {
                        best = distance;
                        found = {true, mark_index, candidate, sample.x, sample.y, sample.nanoseconds, at};
                    }
                    continue;
                }
                // Unordered, or picking in two dimensions: the nearest in **pixels**, which is the
                // space the question was asked in. With a grid the candidates are the cells within
                // the pointer's tolerance - mapped from pixels into data space, since the grid is
                // built there and so survives every zoom - and without one it is a strided walk,
                // which is bounded but can name a neighbour of the true nearest.
                // The grid is built over the samples' own values, so it serves only a mark drawn at
                // them; a stacked layer and a range band stand elsewhere and take the walk below.
                bool at_values = !(mark->kind == _mark_kind_t::area &&
                                   (mark->options.area.range || ((mark->options.area.stacked || mark->options.area.normalized) && mark->derived)));
                if (mark->grid && at_values)
                {
                    float64_t at_x = scale_invert(chart->x, chart->_frame.pointer.x);
                    float64_t at_y = scale_invert(_chart_y(*chart, *mark), chart->_frame.pointer.y);
                    float64_t radius_x = fabs(scale_invert(chart->x, chart->_frame.pointer.x + CHART_PICK_RADIUS) - at_x);
                    float64_t radius_y = fabs(scale_invert(_chart_y(*chart, *mark), chart->_frame.pointer.y + CHART_PICK_RADIUS) - at_y);
                    const uint32_t *cell_indices = nullptr;
                    uint32_t cell_first = 0;
                    uint32_t cell_last = 0;
                    uint32_t cursor = 0;
                    while (_chart_grid_near(mark->grid, at_x, at_y, radius_x, radius_y, &cell_indices, &cell_first, &cell_last, &cursor))
                    {
                        for (uint32_t slot = cell_first; slot < cell_last; slot++)
                        {
                            uint32_t index = cell_indices[slot];
                            chart_sample_t sample = {};
                            vector2_t at = {};
                            if (!_chart_point_at(*chart, *mark, index, &sample, &at))
                            {
                                continue;
                            }
                            float64_t dx = (float64_t)at.x - (float64_t)chart->_frame.pointer.x;
                            float64_t dy = (float64_t)at.y - (float64_t)chart->_frame.pointer.y;
                            float64_t distance = pick == chart_pick_t::nearest_x ? fabs(dx) : dx * dx + dy * dy;
                            if (distance < best)
                            {
                                best = distance;
                                found = {true, mark_index, index, sample.x, sample.y, sample.nanoseconds, at};
                            }
                        }
                    }
                    continue;
                }
                uint32_t stride = series.count > 4096 ? series.count / 4096 : 1;
                for (uint32_t index = 0; index < series.count; index += stride)
                {
                    chart_sample_t sample = {};
                    vector2_t at = {};
                    if (!_chart_point_at(*chart, *mark, index, &sample, &at))
                    {
                        continue;
                    }
                    float64_t dx = (float64_t)at.x - (float64_t)chart->_frame.pointer.x;
                    float64_t dy = (float64_t)at.y - (float64_t)chart->_frame.pointer.y;
                    float64_t distance = pick == chart_pick_t::nearest_x ? fabs(dx) : dx * dx + dy * dy;
                    if (distance < best)
                    {
                        best = distance;
                        found = {true, mark_index, index, sample.x, sample.y, sample.nanoseconds, at};
                    }
                }
            }
            chart->picked = found;
        }

        // ---- drawing the axes ----------------------------------------------------------------

        struct _axis_draw_t
        {
            const scale_t *scale;
            const axis_options_t *options;
            tick_t *ticks;
            uint32_t count;
            float32_t widest_label;
            float32_t label_height;
        };

        uint32_t _chart_axis_ticks(builder_t builder, const scale_t &axis_scale, const axis_options_t &options, bool vertical, tick_t *out, uint32_t capacity, allocator_t *scratch)
        {
            tick_options_t tick_options = options.ticks;
            if (axis_scale.kind == scale_kind_t::band && tick_options.minimum_spacing <= 0.0f && options.names && options.name_count)
            {
                const _chart_tokens_t tokens = _chart_tokens(builder);
                float32_t need = 0.0f;
                for (uint32_t index = 0; index < options.name_count; index++)
                {
                    if (!options.names[index])
                    {
                        continue;
                    }
                    // a line's height already holds its leading, so names stacked down y need no gap
                    // of their own; names side by side across x do
                    vector2_t size = pyco::text::measure(tokens.text, tokens.style, string(options.names[index]));
                    float32_t along = vertical ? size.y / scale(builder) : size.x / scale(builder) + CHART_BAND_LABEL_GAP;
                    need = along > need ? along : need;
                }
                tick_options.minimum_spacing = need > 0.0f ? need : tick_options.minimum_spacing;
            }
            uint32_t count = scale_ticks(axis_scale, out, capacity, tick_options, scratch);
            bool numbers = axis_scale.kind == scale_kind_t::linear || axis_scale.kind == scale_kind_t::logarithmic;
            if (!numbers || (!options.decimals && !options.unit))
            {
                return count;
            }
            for (uint32_t index = 0; index < count; index++)
            {
                if (!out[index].label)
                {
                    continue; // a minor tick says nothing
                }
                char text[64];
                const char *number = out[index].label;
                if (options.decimals)
                {
                    scale_format_value(text, sizeof(text), out[index].value, options.decimals, tick_options.si);
                    number = text;
                }
                out[index].label = options.unit ? format(builder, "%s %s", number, options.unit) : format(builder, "%s", number);
            }
            return count;
        }

        // In the buffer's own points: text::measure answers in pixels, and everything a chart
        // places is in points.
        static float32_t _measure_widest(const _chart_tokens_t &tokens, float32_t scale, const tick_t *ticks, uint32_t count, float32_t *height)
        {
            float32_t widest = 0.0f;
            for (uint32_t index = 0; index < count; index++)
            {
                if (!ticks[index].label)
                {
                    continue;
                }
                vector2_t size = pyco::text::measure(tokens.text, tokens.style, string(ticks[index].label));
                widest = size.x > widest ? size.x : widest;
                if (height)
                {
                    *height = size.y > *height ? size.y : *height;
                }
            }
            return widest / scale;
        }

        // ---- the legend ----------------------------------------------------------------------
        // A legend is a **scroll container** of real entries, in the plane and in space alike. It
        // was drawn into the chart's own buffer and cut wherever its room ended - the tenth of ten
        // series was not there - though `maximum_extent` said a legend past it scrolls. Beside the
        // plot it is as wide as its widest entry, at most `maximum_extent`, and scrolls down when it
        // is longer than the plot is tall; above or below it, its entries wrap into rows up to
        // `maximum_extent` - a third of the chart's height unsaid - and scroll past that. The wheel
        // over it and its bar are the core's own, since it is the core's own container. Each entry
        // is an element of its own drawn into its own buffer, an item where a click does something.

        constexpr float32_t LEGEND_SPACING = 2.0f;  // between two lines of entries
        constexpr float32_t LEGEND_BETWEEN = 12.0f; // between two entries on one line
        constexpr float32_t LEGEND_SWATCH_GAP = 5.0f;

        float32_t _legend_entry_width(builder_t builder, const char *label)
        {
            const _chart_tokens_t tokens = _chart_tokens(builder);
            vector2_t size = pyco::text::measure(tokens.text, tokens.style, string(label ? label : ""));
            return CHART_LEGEND_SWATCH + LEGEND_SWATCH_GAP + size.x / scale(builder);
        }

        // Each entry's place in the legend's own box, its width, and the content's height: a line each
        // beside the plot, and wrapped into rows across it, each row aligned along its side. `places`
        // and `widths` hold `count`.
        static float32_t _legend_layout(builder_t builder, const legend_options_t &options, const _legend_entry_t *entries, uint32_t count, float32_t width,
                                        float32_t line, vector2_t *places, float32_t *widths)
        {
            bool beside = options.side == side_t::right || options.side == side_t::left;
            float32_t y = 0.0f;
            uint32_t row_first = 0;
            float32_t x = 0.0f;
            for (uint32_t index = 0; index <= count; index++)
            {
                float32_t entry = index < count ? _legend_entry_width(builder, entries[index].label) : 0.0f;
                entry = entry > width ? width : entry; // one wider than the box is cut with an ellipsis
                bool breaks = index == count || beside || (index > row_first && x + entry > width);
                if (breaks && index > row_first)
                {
                    // the row just finished, aligned along the side as the legend asks
                    float32_t run = x - LEGEND_BETWEEN;
                    float32_t slack = width - run > 0.0f ? width - run : 0.0f;
                    float32_t shift = beside ? 0.0f : (options.alignment == alignment_t::center ? slack * 0.5f : (options.alignment == alignment_t::end ? slack : 0.0f));
                    for (uint32_t member = row_first; member < index; member++)
                    {
                        places[member].x += shift;
                    }
                    y += line + LEGEND_SPACING;
                    row_first = index;
                    x = 0.0f;
                }
                if (index == count)
                {
                    break;
                }
                places[index] = {x, y};
                widths[index] = entry;
                x += entry + LEGEND_BETWEEN;
            }
            return count ? y - LEGEND_SPACING : 0.0f;
        }

        float32_t _legend_room(builder_t builder, const legend_options_t &options, const _legend_entry_t *entries, uint32_t count, rectangle_t bounds, float32_t line,
                               float32_t run_room)
        {
            if (!count || options.hidden)
            {
                return 0.0f;
            }
            bool beside = options.side == side_t::right || options.side == side_t::left;
            if (beside)
            {
                float32_t widest = 0.0f;
                for (uint32_t index = 0; index < count; index++)
                {
                    float32_t width = _legend_entry_width(builder, entries[index].label);
                    widest = width > widest ? width : widest;
                }
                // A legend that will scroll keeps its names clear of its own bar, which the core
                // draws over a container's content rather than beside it.
                float32_t run = (float32_t)count * (line + LEGEND_SPACING) - LEGEND_SPACING;
                float32_t bar = run > run_room ? scrollbar_width(builder) : 0.0f;
                if (options.maximum_extent > 0.0f && widest + bar > options.maximum_extent)
                {
                    widest = options.maximum_extent - bar;
                }
                return widest + bar + CHART_LEGEND_GAP;
            }
            allocator_t *scratch = allocator_temporary();
            vector2_t *places = allocate_array<vector2_t>(scratch, count);
            float32_t *widths = allocate_array<float32_t>(scratch, count);
            if (!places || !widths)
            {
                return 0.0f;
            }
            float32_t height = _legend_layout(builder, options, entries, count, bounds.width, line, places, widths);
            float32_t cap = options.maximum_extent > 0.0f ? options.maximum_extent : bounds.height / 3.0f;
            cap = cap < line ? line : cap; // a legend is at least one line, or it is not there to scroll
            return (height < cap ? height : cap) + CHART_LEGEND_GAP;
        }

        rectangle_t _legend_area(const legend_options_t &options, float32_t room, rectangle_t bounds, rectangle_t plot, float32_t above_top)
        {
            float32_t across = room - CHART_LEGEND_GAP;
            switch (options.side)
            {
            case side_t::left:
                return {bounds.x, plot.y, across, plot.height};
            case side_t::above:
                return {bounds.x, above_top, bounds.width, across};
            case side_t::below:
                return {bounds.x, bounds.y + bounds.height - across, bounds.width, across};
            case side_t::right:
            default:
                return {bounds.x + bounds.width - across, plot.y, across, plot.height};
            }
        }

        void _legend_declare(builder_t builder, const legend_options_t &options, const _legend_entry_t *entries, uint32_t count, rectangle_t room,
                             vector2_t content_origin, float32_t line, uint32_t series_count, uint64_t *hidden_series, chart_event_t *event)
        {
            if (!count || room.width <= 0.0f || room.height <= 0.0f)
            {
                return;
            }
            const _chart_tokens_t tokens = _chart_tokens(builder);
            allocator_t *scratch = allocator_temporary();
            vector2_t *places = allocate_array<vector2_t>(scratch, count);
            float32_t *widths = allocate_array<float32_t>(scratch, count);
            if (!places || !widths)
            {
                return;
            }
            bool beside = options.side == side_t::right || options.side == side_t::left;
            float32_t content = _legend_layout(builder, options, entries, count, room.width, line, places, widths);
            if (content > room.height)
            {
                // it scrolls: laid out again clear of its bar, which is drawn over the content
                content = _legend_layout(builder, options, entries, count, room.width - scrollbar_width(builder), line, places, widths);
            }
            // a legend shorter than its room is aligned down its side; one longer fills it and scrolls
            if (beside && content < room.height)
            {
                float32_t slack = room.height - content;
                room.y += options.alignment == alignment_t::center ? slack * 0.5f : (options.alignment == alignment_t::end ? slack : 0.0f);
                room.height = content;
            }
            begin_box(builder, {.id = "legend",
                                .width = fixed(room.width),
                                .height = fixed(room.height),
                                .position = position_t::absolute,
                                .offset = {room.x - content_origin.x, room.y - content_origin.y},
                                .overflow = overflow_t::scroll_y,
                                .scrollbars = true});
            bool interactive = !options.no_interaction;
            for (uint32_t index = 0; index < count; index++)
            {
                const _legend_entry_t &entry = entries[index];
                box_t box = {.id = "entry", .key = index, .width = fixed(widths[index]), .height = fixed(line), .position = position_t::absolute, .offset = places[index]};
                element_t element = {};
                if (interactive && entry.series != LEGEND_NONE && hidden_series)
                {
                    // A **real item**, so it gets the hand, the inspector sees it, and a click is
                    // the core's `clicked` with its own click run.
                    item_t item_result = item(builder, box, {.cursor = application::cursor_t::pointer});
                    element = item_result.element;
                    if (item_result.clicked)
                    {
                        uint64_t bit = 1ull << (entry.series & 63);
                        if (modifiers(builder) & application::MODIFIER_SHIFT)
                        {
                            // isolate: this one alone, or everything back when it already is
                            uint64_t others = 0;
                            for (uint32_t other = 0; other < series_count; other++)
                            {
                                others |= other == entry.series ? 0ull : 1ull << (other & 63);
                            }
                            *hidden_series = *hidden_series == others ? 0 : others;
                        }
                        else
                        {
                            *hidden_series ^= bit;
                        }
                        if (event)
                        {
                            event->series_toggled = true;
                            event->toggled_series = entry.series;
                        }
                    }
                }
                else
                {
                    element = ui::box(builder, box);
                }
                render_buffer_t buffer = element_render(builder, element);
                color_t swatch = entry.hidden ? _fade(entry.color, 0.35f) : entry.color;
                add_rect(buffer, {0.0f, (line - CHART_LEGEND_SWATCH) * 0.5f, CHART_LEGEND_SWATCH, CHART_LEGEND_SWATCH}, {.fill = solid(swatch), .corner_radius = corners(2.0f)});
                float32_t text_width = widths[index] - CHART_LEGEND_SWATCH - LEGEND_SWATCH_GAP;
                pyco::text::paragraph_t paragraph = pyco::text::layout(tokens.text, tokens.style, string(entry.label),
                                                                       {.truncate = pyco::text::truncate_t::end, .width = maximum(text_width, 0.0f) * scale(builder), .constrained = true}, scratch);
                add_text(buffer, paragraph, {CHART_LEGEND_SWATCH + LEGEND_SWATCH_GAP, 0.0f}, solid(entry.hidden ? tokens.axis_label : tokens.axis_title));
            }
            end_box(builder);
        }

        void end_chart(builder_t builder, chart_t *chart)
        {
            if (!chart || !chart->_frame.active)
            {
                return;
            }
            _chart_frame_t *frame = &chart->_frame;
            const chart_options_t &options = frame->options;
            const _chart_tokens_t tokens = _chart_tokens(builder);
            _chart_mark_t *marks = (_chart_mark_t *)frame->marks;
            allocator_t *scratch = allocator_temporary();

            // the element's own rectangle: last frame's solve, which is exact from the second frame
            // on and is the box's declared extent before that
            // **The element's own space, not the page's.** element_render hands back a buffer
            // whose coordinates are the element's own, so everything a chart places - the plot,
            // the scales' ranges, `chart_t::plot` and therefore every mark and every custom draw
            // callback - is measured from the element's top-left corner and not from the window's.
            // Reading the solved rectangle and drawing at its page coordinates puts a chart at
            // twice its own offset, which is invisible for any chart that is not at the origin -
            // the first one on a page looks almost right and every other one is off the edge.
            // It also makes the whole thing independent of where the solve puts the element.
            element_result_t result = element_result(builder, frame->chart_id);
            rectangle_t solved = result.rectangle.width > 0.0f ? _chart_points(result.rectangle, result.scale) : frame->bounds; // by the scale it was solved at
            rectangle_t bounds = _chart_content(solved, options.box.padding, scale(builder));
            if (bounds.width < CHART_MINIMUM_PLOT || bounds.height < CHART_MINIMUM_PLOT)
            {
                end_box(builder); // begin_item is closed by end_box
                frame->active = false;
                return;
            }

            // 0. the pyramids: one entry under this chart's own element, written once, with a slot
            //    per mark. It has to be here rather than at record time for two reasons that are
            //    both documented traps - a while_declared entry outlives only an id that was
            //    declared as an element, and one writer per entry per frame - and here is also
            //    where it belongs, since the fit reads their roots and the fit is part of the draw.
            if (frame->mark_count)
            {
                series_t *all = allocate_array<series_t>(scratch, frame->mark_count);
                const void **resolved = allocate_array<const void *>(scratch, frame->mark_count);
                if (all && resolved)
                {
                    for (uint32_t index = 0; index < frame->mark_count; index++)
                    {
                        all[index] = marks[index].deferred_extent ? marks[index].series : series_t{};
                    }
                    void *set = _chart_pyramids(builder, frame->chart_id, all, frame->mark_count, resolved);
                    for (uint32_t index = 0; index < frame->mark_count; index++)
                    {
                        marks[index].pyramid = resolved[index];
                        marks[index].grid = _chart_grid_for(set, index, marks[index].series);
                        _chart_refit(&marks[index]);
                    }
                }
            }

            // 1. the fit, from every visible mark
            _extent_t x_extent = {};
            _extent_t y_extent = {};
            _extent_t y2_extent = {};
            bool zero_x = false;
            bool zero_y = false;
            bool zero_y2 = false;
            for (uint32_t index = 0; index < frame->mark_count; index++)
            {
                _chart_mark_t *mark = &marks[index];
                if (mark->hidden)
                {
                    continue;
                }
                // a normalized stack's shares, now that every mark is in and the totals are final
                _chart_normalized_extent(*chart, mark);
                // A mark whose length is its value holds **its own** value axis at zero: x under a
                // horizontal bar, y2 under a secondary mark. A floating bar's length is its span and a
                // range band's is its spread, so neither forces anything - zero forced under either
                // squashed it against the top of the plot - and it was y that was forced, whichever
                // axis the value was on.
                bool length_is_value = (mark->kind == _mark_kind_t::bar && !mark->options.bar.floating) || mark->kind == _mark_kind_t::histogram ||
                                       (mark->kind == _mark_kind_t::area && !mark->options.area.range);
                if (length_is_value)
                {
                    bool horizontal = mark->kind == _mark_kind_t::bar && mark->options.bar.horizontal;
                    zero_x = zero_x || horizontal;
                    zero_y = zero_y || (!horizontal && !mark->secondary);
                    zero_y2 = zero_y2 || (!horizontal && mark->secondary);
                }
                if (!mark->has_extent)
                {
                    continue;
                }
                _widen(&x_extent, mark->x_minimum, mark->x_maximum);
                _widen(mark->secondary ? &y2_extent : &y_extent, mark->y_minimum, mark->y_maximum);
                frame->wants_y2 = frame->wants_y2 || mark->secondary;
            }

            // 2. the gutters, in two passes. An axis's labels decide its gutter, the gutter decides
            //    the plot, the plot is the scale's range and the range decides the ticks - a cycle,
            //    settled by iterating twice. The second pass's range is never larger than the
            //    first's, so its ladder is never finer and its labels never wider: the fixed point
            //    is reached or overshot in one step and never oscillates. A third pass changes
            //    nothing and is not run.
            tick_t x_ticks[CHART_MAXIMUM_TICKS];
            tick_t y_ticks[CHART_MAXIMUM_TICKS];
            tick_t y2_ticks[CHART_MAXIMUM_TICKS];
            uint32_t x_count = 0;
            uint32_t y_count = 0;
            uint32_t y2_count = 0;
            float32_t gutter_left = 0.0f;
            float32_t gutter_right = 0.0f;
            float32_t gutter_top = 0.0f;
            float32_t gutter_bottom = 0.0f;
            float32_t label_height = tokens.font_size * 1.3f;

            if (options.title)
            {
                gutter_top += tokens.font_size * 1.4f + CHART_TITLE_GAP;
            }
            if (options.subtitle)
            {
                gutter_top += tokens.font_size * 1.2f + CHART_TITLE_GAP;
            }
            // The legend's entries: one per labelled mark, which a click toggles - and a pie's slices
            // in place of the pie, since what a slice's color means is its name. A pie's `names`
            // were "for the legend and the labels", and the legend listed the pie as one entry.
            uint32_t entry_capacity = 0;
            for (uint32_t index = 0; index < frame->mark_count; index++)
            {
                entry_capacity += marks[index].kind == _mark_kind_t::pie ? marks[index].series.count + 1 : 1;
            }
            _legend_entry_t *entries = allocate_array<_legend_entry_t>(scratch, entry_capacity ? entry_capacity : 1);
            uint32_t entry_count = 0;
            for (uint32_t index = 0; entries && index < frame->mark_count; index++)
            {
                const _chart_mark_t &mark = marks[index];
                if (mark.kind == _mark_kind_t::pie)
                {
                    const pie_options_t &pie = mark.options.pie;
                    _pie_slices_t slices = {};
                    if (!pie.names || !_pie_slices(mark, scratch, &slices))
                    {
                        continue;
                    }
                    uint32_t slice_count = slices.drawn + (slices.other > 0.0 ? 1 : 0);
                    for (uint32_t slice = 0; slice < slice_count; slice++)
                    {
                        bool is_other = slice == slices.drawn;
                        const char *name = is_other ? (pie.other_label ? pie.other_label : "Other") : (slices.order[slice] < pie.name_count ? pie.names[slices.order[slice]] : nullptr);
                        if (name)
                        {
                            entries[entry_count++] = {name, _pie_slice_color(builder, mark, slice, slice_count, is_other), false, LEGEND_NONE};
                        }
                    }
                    continue;
                }
                if (mark.label)
                {
                    entries[entry_count++] = {mark.label, mark.color, mark.hidden, index};
                }
            }
            float32_t legend_line = tokens.font_size * 1.3f;
            float32_t legend_extent = 0.0f;
            // A heatmap's legend is a **ramp**, not a list of names: what it has to say is what a
            // color means, and no list of entries can say that. It takes the legend's place rather
            // than sitting beside it, because a chart with both would be telling a reader to look
            // in two places for one key.
            _chart_mark_t *colorbar = nullptr;
            for (uint32_t index = 0; index < frame->mark_count; index++)
            {
                if (marks[index].kind == _mark_kind_t::heatmap && marks[index].options.heatmap.colorbar && !marks[index].hidden)
                {
                    colorbar = &marks[index];
                }
            }
            float32_t legend_origin_y = 0.0f; // where an `above` legend starts: after the title, before the gutter grew past it
            if (colorbar)
            {
                // measured, not guessed: the same rule the axis gutter follows, and for the same
                // reason - a number half outside the element reads as a different number
                const heatmap_options_t &heat = colorbar->options.heatmap;
                float64_t low = heat.minimum;
                float64_t high = heat.maximum;
                if (low == high)
                {
                    series_extent(colorbar->series, colorbar->series.y, &low, &high);
                }
                // The ends are the **true** extent, because that is what the cells are drawn
                // against - a key that rounded them would describe a mapping the heatmap does not
                // use. Only the label's *precision* comes from a ladder, which is what
                // scale_label_decimals is about and what it must be handed: given an arbitrary span
                // over four it walks to its cap, since 26.6478... is never a whole number.
                char text[64];
                uint32_t decimals = _channel_decimals(low, high);
                float32_t widest = 0.0f;
                for (uint32_t end = 0; end < 2; end++)
                {
                    scale_format_value(text, sizeof(text), end ? low : high, decimals, false);
                    vector2_t size = pyco::text::measure(tokens.text, tokens.style, string(text));
                    widest = size.x / scale(builder) > widest ? size.x / scale(builder) : widest;
                }
                legend_extent = CHART_COLORBAR_WIDTH + CHART_LEGEND_GAP + widest + 8.0f;
                gutter_right += legend_extent;
                frame->legend_count = 0;
            }
            else if (entry_count && !options.legend.hidden)
            {
                frame->legend_count = entry_count;
                // the room a legend beside the plot has to run down: the plot's height, as far as it
                // is known before the gutters are - what is above it so far and an axis's labels below
                float32_t below = (options.x.hidden ? 0.0f : legend_line + CHART_AXIS_GAP + CHART_TICK_LENGTH) + (options.x.label ? legend_line + CHART_NAME_GAP : 0.0f);
                legend_extent = _legend_room(builder, options.legend, entries, entry_count, bounds, legend_line, bounds.height - gutter_top - below);
                if (legend_extent > 0.0f)
                {
                    switch (options.legend.side)
                    {
                    case side_t::right:
                        gutter_right += legend_extent;
                        break;
                    case side_t::left:
                        gutter_left += legend_extent;
                        break;
                    case side_t::above:
                        legend_origin_y = gutter_top; // before it grew, or the legend sits on the plot it made room above
                        gutter_top += legend_extent;
                        break;
                    case side_t::below:
                        gutter_bottom += legend_extent;
                        break;
                    }
                }
            }

            // The axes' names. There is no rotation in the renderer, so a y axis cannot carry its name
            // up its side: y's is written above it and y2's above its own, on a line of their own
            // between whatever is above the plot and the plot - where the gutter reserved a column at
            // the side for a rotated name nothing ever drew. x's is under its labels, at the plot's end.
            bool y_named = options.y.label && !options.y.hidden;
            bool y2_named = options.y2.label && frame->wants_y2 && !options.y2.hidden;
            float32_t name_height = tokens.font_size * 1.3f;
            if (y_named || y2_named)
            {
                gutter_top += name_height + CHART_NAME_GAP;
            }
            float32_t base_left = gutter_left;
            float32_t base_right = gutter_right;
            float32_t base_top = gutter_top;
            float32_t base_bottom = gutter_bottom;
            float32_t widest_y = 0.0f;
            float32_t widest_y2 = 0.0f;
            float32_t x_height = 0.0f;
            rectangle_t plot = {};
            for (uint32_t pass = 0; pass < 2; pass++)
            {
                plot.x = bounds.x + gutter_left;
                plot.y = bounds.y + gutter_top;
                plot.width = bounds.width - gutter_left - gutter_right;
                plot.height = bounds.height - gutter_top - gutter_bottom;
                if (plot.width < CHART_MINIMUM_PLOT)
                {
                    plot.width = CHART_MINIMUM_PLOT;
                }
                if (plot.height < CHART_MINIMUM_PLOT)
                {
                    plot.height = CHART_MINIMUM_PLOT;
                }
                chart->x = _resolve_axis(options.x, x_extent, zero_x, plot.x, plot.x + plot.width, options.x.reversed);
                // y grows *down* in points, so the range is reversed by default and `reversed`
                // flips it back - the one axis whose default is not the obvious one
                chart->y = _resolve_axis(options.y, y_extent, zero_y, plot.y + plot.height, plot.y, options.y.reversed);
                chart->y2 = frame->wants_y2 ? _resolve_axis(options.y2, y2_extent, zero_y2, plot.y + plot.height, plot.y, options.y2.reversed) : scale_t{};
                _apply_view(chart);

                x_count = options.x.hidden ? 0 : _chart_axis_ticks(builder, chart->x, options.x, false, x_ticks, PYCO_COUNT_OF(x_ticks), scratch);
                y_count = options.y.hidden ? 0 : _chart_axis_ticks(builder, chart->y, options.y, true, y_ticks, PYCO_COUNT_OF(y_ticks), scratch);
                y2_count = frame->wants_y2 && !options.y2.hidden ? _chart_axis_ticks(builder, chart->y2, options.y2, true, y2_ticks, PYCO_COUNT_OF(y2_ticks), scratch) : 0;

                float32_t height = label_height * scale(builder);
                widest_y = _measure_widest(tokens, scale(builder), y_ticks, y_count, &height);
                widest_y2 = _measure_widest(tokens, scale(builder), y2_ticks, y2_count, &height);
                const scale_t *verticals[2] = {&chart->y, &chart->y2};
                const axis_options_t *vertical_options[2] = {&options.y, &options.y2};
                float32_t *widest[2] = {&widest_y, &widest_y2};
                for (uint32_t side = 0; side < 2; side++)
                {
                    // a band axis's names are its labels, on either side
                    if (verticals[side]->kind != scale_kind_t::band || !vertical_options[side]->names || (side == 1 && !y2_count))
                    {
                        continue;
                    }
                    for (uint32_t index = 0; index < vertical_options[side]->name_count; index++)
                    {
                        vector2_t size = pyco::text::measure(tokens.text, tokens.style, string(vertical_options[side]->names[index]));
                        *widest[side] = size.x / scale(builder) > *widest[side] ? size.x / scale(builder) : *widest[side];
                    }
                }
                label_height = height / scale(builder);
                x_height = x_count ? label_height : 0.0f; // the caller's names are one line, like every other tick label

                gutter_left = base_left + (y_count ? widest_y + CHART_AXIS_GAP + CHART_TICK_LENGTH : 0.0f);
                gutter_right = base_right + (y2_count ? widest_y2 + CHART_AXIS_GAP + CHART_TICK_LENGTH : 0.0f);
                gutter_bottom = base_bottom + (x_count ? x_height + CHART_AXIS_GAP + CHART_TICK_LENGTH : 0.0f);
                gutter_top = base_top;
                if (options.x.label && !options.x.hidden)
                {
                    gutter_bottom += name_height + CHART_NAME_GAP;
                }
                // whole points, so a chart resized by one pixel does not jitter its plot edge
                gutter_left = ceilf(gutter_left);
                gutter_right = ceilf(gutter_right);
                gutter_bottom = ceilf(gutter_bottom);
                gutter_top = ceilf(gutter_top);
            }
            plot.x = bounds.x + gutter_left;
            plot.y = bounds.y + gutter_top;
            plot.width = bounds.width - gutter_left - gutter_right;
            plot.height = bounds.height - gutter_top - gutter_bottom;
            if (options.aspect > 0.0f && plot.width > 0.0f && plot.height > 0.0f)
            {
                // Held in both directions and centred in the room: a plot too wide is narrowed as one
                // too tall is shortened, where only the second happened and a wide panel kept its width.
                float32_t held_height = plot.width * options.aspect;
                if (held_height < plot.height)
                {
                    plot.y += (plot.height - held_height) * 0.5f;
                    plot.height = held_height;
                }
                else
                {
                    float32_t held_width = plot.height / options.aspect;
                    plot.x += (plot.width - held_width) * 0.5f;
                    plot.width = held_width;
                }
            }
            if (plot.width < CHART_MINIMUM_PLOT || plot.height < CHART_MINIMUM_PLOT)
            {
                end_box(builder); // begin_item is closed by end_box
                frame->active = false;
                return;
            }
            chart->plot = plot;
            chart->x = _resolve_axis(options.x, x_extent, zero_x, plot.x, plot.x + plot.width, options.x.reversed);
            chart->y = _resolve_axis(options.y, y_extent, zero_y, plot.y + plot.height, plot.y, options.y.reversed);
            chart->y2 = frame->wants_y2 ? _resolve_axis(options.y2, y2_extent, zero_y2, plot.y + plot.height, plot.y, options.y2.reversed) : scale_t{};
            _apply_view(chart);
            x_count = options.x.hidden ? 0 : _chart_axis_ticks(builder, chart->x, options.x, false, x_ticks, PYCO_COUNT_OF(x_ticks), scratch);
            y_count = options.y.hidden ? 0 : _chart_axis_ticks(builder, chart->y, options.y, true, y_ticks, PYCO_COUNT_OF(y_ticks), scratch);
            y2_count = frame->wants_y2 && !options.y2.hidden ? _chart_axis_ticks(builder, chart->y2, options.y2, true, y2_ticks, PYCO_COUNT_OF(y2_ticks), scratch) : 0;
            frame->gutter_left = gutter_left;
            frame->gutter_right = gutter_right;
            frame->gutter_top = gutter_top;
            frame->gutter_bottom = gutter_bottom;

            // 3. draw: the grid under everything, then the marks, then the axes over them
            render_buffer_t buffer = element_render(builder, element_t{frame->element});

            for (uint32_t side = 0; side < 2; side++)
            {
                const tick_t *ticks = side ? y2_ticks : y_ticks;
                const axis_options_t &axis = side ? options.y2 : options.y;
                for (uint32_t index = 0; index < (side ? y2_count : y_count); index++)
                {
                    bool major = ticks[index].major;
                    if (!(major ? axis.grid : axis.minor_grid))
                    {
                        continue;
                    }
                    vector2_t line[2] = {{plot.x, ticks[index].position}, {plot.x + plot.width, ticks[index].position}};
                    add_stroke(buffer, line, 2, {.width = pixels(1), .paint = solid(major ? tokens.grid : tokens.grid_minor)});
                }
            }
            for (uint32_t index = 0; index < x_count; index++)
            {
                bool major = x_ticks[index].major;
                if (!(major ? options.x.grid : options.x.minor_grid))
                {
                    continue;
                }
                vector2_t line[2] = {{x_ticks[index].position, plot.y}, {x_ticks[index].position, plot.y + plot.height}};
                add_stroke(buffer, line, 2, {.width = pixels(1), .paint = solid(major ? tokens.grid : tokens.grid_minor)});
            }

            // the marks, in the order they were called, clipped to the plot
            clip_push(buffer, plot);
            for (uint32_t index = 0; index < frame->mark_count; index++)
            {
                if (marks[index].hidden)
                {
                    continue;
                }
                if (marks[index].kind == _mark_kind_t::custom)
                {
                    if (marks[index].options.custom.label || marks[index].draw)
                    {
                        if (marks[index].draw)
                        {
                            marks[index].draw(marks[index].user_data, builder, chart, buffer);
                        }
                    }
                    continue;
                }
                _chart_draw_mark(builder, chart, &marks[index], buffer);
            }
            // The pick, resolved against the **decimated** picture the person is looking at and
            // then refined to the true sample inside the column it landed in - picking against
            // the decimated series alone snaps to whichever extreme survived, which is wrong
            // precisely when a person has zoomed in to inspect a spike.
            // A probe stands in for the pointer: the pick, the crosshair and the read-outs all ask
            // where it is, so saying it once here is the whole of the mechanism.
            if (options.probe.set && scale_valid(chart->x))
            {
                // On a band axis the probe names a band, and stands where the band's tick and every
                // mark on it stand - its centre. Projected, it stood on the band's start: the boundary
                // between two bars, where nothing is picked.
                float32_t band = 0.0f;
                float32_t at = chart->x.kind == scale_kind_t::time
                                   ? scale_project_time(chart->x, options.probe.nanoseconds)
                                   : (chart->x.kind == scale_kind_t::band ? scale_band_position(chart->x, (uint32_t)(options.probe.x < 0.0 ? 0.0 : options.probe.x + 0.5), &band) + band * 0.5f
                                                                          : scale_project(chart->x, options.probe.x));
                frame->pointer.x = at;
                if (!frame->pointer_inside)
                {
                    // a probe with no pointer of its own sits on the plot's middle vertically, so
                    // the crosshair's horizontal guide has somewhere to be
                    frame->pointer.y = plot.y + plot.height * 0.5f;
                }
                frame->pointer_inside = true;
            }

            chart_pick_t pick = options.pick;
            if (pick == chart_pick_t::automatic)
            {
                // **Every chart picks.** This resolved to `none` for every mark but a line, an
                // area and a scatter, so a bar chart, a histogram, a candlestick, a box plot, a
                // heatmap, a gantt and a pie had no tooltip at all - the only charts that answered
                // were the ones made of points. `nearest_x` where something is a line over x, since
                // a shared read-out along x is what those are read with; `nearest` otherwise, which
                // the marks that draw an *area* answer geometrically rather than by distance.
                pick = chart_pick_t::nearest;
                for (uint32_t index = 0; index < frame->mark_count; index++)
                {
                    if (marks[index].kind == _mark_kind_t::line || marks[index].kind == _mark_kind_t::area)
                    {
                        pick = chart_pick_t::nearest_x;
                    }
                }
            }
            if (pick != chart_pick_t::none && frame->pointer_inside && frame->pointer.x >= plot.x && frame->pointer.x <= plot.x + plot.width)
            {
                _chart_pick(chart, marks, frame->mark_count, pick);
            }

            // the brush's span or the box zoom's rectangle, over the marks and under the axes
            if (frame->selecting)
            {
                vector2_t from = frame->selection_from;
                vector2_t to = frame->selection_to;
                rectangle_t rectangle = frame->selection_is_box
                                            ? rectangle_t{from.x < to.x ? from.x : to.x, from.y < to.y ? from.y : to.y, fabsf(to.x - from.x), fabsf(to.y - from.y)}
                                            : rectangle_t{from.x < to.x ? from.x : to.x, plot.y, fabsf(to.x - from.x), plot.height};
                add_rect(buffer, rectangle, {.fill = solid(tokens.brush), .border = solid(tokens.crosshair), .border_width = pixels(1)});
            }

            // the crosshair: the pointer's guides, and never gated on `hovered` - a gesture in
            // flight belongs to this item, and a crosshair that vanished the moment a pan began
            // would be the one thing a person wants while panning
            if (options.crosshair && frame->pointer_inside && frame->pointer.x >= plot.x && frame->pointer.x <= plot.x + plot.width &&
                frame->pointer.y >= plot.y && frame->pointer.y <= plot.y + plot.height)
            {
                float32_t at_x = chart->picked.valid && pick == chart_pick_t::nearest_x ? chart->picked.position.x : frame->pointer.x;
                vector2_t vertical[2] = {{at_x, plot.y}, {at_x, plot.y + plot.height}};
                vector2_t horizontal[2] = {{plot.x, frame->pointer.y}, {plot.x + plot.width, frame->pointer.y}};
                add_stroke(buffer, vertical, 2, {.width = pixels(1), .paint = solid(_fade(tokens.crosshair, 0.7f))});
                add_stroke(buffer, horizontal, 2, {.width = pixels(1), .paint = solid(_fade(tokens.crosshair, 0.45f))});
            }
            if (chart->picked.valid)
            {
                _draw_marker(buffer, marker_shape_t::ring, chart->picked.position, 9.0f, marks[chart->picked.series].color, 0.0f, {});
            }
            clip_pop(buffer);

            // The axis read-outs, **outside** the plot's clip: they sit in the gutter, which is
            // where an axis's numbers are, and clipping them to the plot would cut them in half.
            bool pointer_in_plot = frame->pointer_inside && frame->pointer.x >= plot.x && frame->pointer.x <= plot.x + plot.width &&
                                   frame->pointer.y >= plot.y && frame->pointer.y <= plot.y + plot.height;
            if (options.readout && pointer_in_plot)
            {
                if (x_count)
                {
                    // Where the pick snapped, the read-out says the **sample's** own value rather
                    // than re-inverting the pixel it was drawn at: a position is a float32 and a
                    // round trip through it lands a rounding away, which on a calendar axis is a
                    // whole day - the read-out and the tooltip's heading then disagreed about the
                    // date, which is worse than either being slightly off.
                    bool snapped = chart->picked.valid && pick == chart_pick_t::nearest_x;
                    float32_t at_x = snapped ? chart->picked.position.x : frame->pointer.x;
                    float64_t value = snapped ? chart->picked.x : scale_invert(chart->x, at_x);
                    int64_t nanoseconds = snapped ? chart->picked.nanoseconds : scale_invert_time(chart->x, at_x);
                    _draw_readout(builder, buffer, tokens, theme(builder), scratch, _axis_text(builder, chart->x, options.x, value, nanoseconds),
                                  {at_x, plot.y + plot.height + CHART_AXIS_GAP - READOUT_PADDING_Y}, side_t::below, bounds);
                }
                if (y_count)
                {
                    float64_t value = scale_invert(chart->y, frame->pointer.y);
                    _draw_readout(builder, buffer, tokens, theme(builder), scratch, _axis_text(builder, chart->y, options.y, value, 0),
                                  {plot.x - CHART_AXIS_GAP, frame->pointer.y}, side_t::left, bounds);
                }
                if (y2_count)
                {
                    float64_t value = scale_invert(chart->y2, frame->pointer.y);
                    _draw_readout(builder, buffer, tokens, theme(builder), scratch, _axis_text(builder, chart->y2, options.y2, value, 0),
                                  {plot.x + plot.width + CHART_AXIS_GAP, frame->pointer.y}, side_t::right, bounds);
                }
            }

            // the axis lines and their labels, over the marks
            if (x_count)
            {
                vector2_t line[2] = {{plot.x, plot.y + plot.height}, {plot.x + plot.width, plot.y + plot.height}};
                add_stroke(buffer, line, 2, {.width = pixels(1), .paint = solid(tokens.axis)});
                for (uint32_t index = 0; index < x_count; index++)
                {
                    const char *label = x_ticks[index].label;
                    if (!label && chart->x.kind == scale_kind_t::band && x_ticks[index].band < options.x.name_count)
                    {
                        label = options.x.names ? options.x.names[x_ticks[index].band] : nullptr;
                    }
                    if (!label)
                    {
                        continue;
                    }
                    pyco::text::paragraph_t paragraph = pyco::text::layout(tokens.text, tokens.style, string(label), {}, scratch);
                    float32_t width = paragraph.size.x / scale(builder);
                    // the end labels are held inside the chart rather than hanging off it: a label
                    // half outside the element is clipped by the element's own overflow, and half a
                    // number reads as a different number
                    float32_t at = x_ticks[index].position - width * 0.5f;
                    at = at < bounds.x ? bounds.x : at;
                    at = at + width > bounds.x + bounds.width ? bounds.x + bounds.width - width : at;
                    add_text(buffer, paragraph, {at, plot.y + plot.height + CHART_AXIS_GAP}, solid(tokens.axis_label));
                }
            }
            for (uint32_t side = 0; side < 2; side++)
            {
                // y on the left and the second axis on the right, which had its ticks made and its
                // room reserved and was then drawn by nothing
                uint32_t count = side ? y2_count : y_count;
                if (!count)
                {
                    continue;
                }
                const tick_t *ticks = side ? y2_ticks : y_ticks;
                const scale_t &axis_scale = side ? chart->y2 : chart->y;
                const axis_options_t &axis = side ? options.y2 : options.y;
                float32_t edge = side ? plot.x + plot.width : plot.x;
                vector2_t line[2] = {{edge, plot.y}, {edge, plot.y + plot.height}};
                add_stroke(buffer, line, 2, {.width = pixels(1), .paint = solid(tokens.axis)});
                for (uint32_t index = 0; index < count; index++)
                {
                    const char *label = ticks[index].label;
                    if (!label && axis_scale.kind == scale_kind_t::band && ticks[index].band < axis.name_count)
                    {
                        // a band axis's labels are the caller's on **either** axis: a horizontal bar
                        // chart puts its categories here, and leaving the substitution to x alone
                        // drew one with no labels at all
                        label = axis.names ? axis.names[ticks[index].band] : nullptr;
                    }
                    if (!label)
                    {
                        continue;
                    }
                    pyco::text::paragraph_t paragraph = pyco::text::layout(tokens.text, tokens.style, string(label), {}, scratch);
                    float32_t width = paragraph.size.x / scale(builder);
                    float32_t at_x = side ? edge + CHART_AXIS_GAP : edge - CHART_AXIS_GAP - width;
                    // Centred on its tick, and held flush with the plot's edge at either end, as the
                    // x labels are held inside the chart: one at the top hung half a line above the
                    // plot - into the subtitle and the axes' names, or off the element where nothing
                    // was above - and one at the foot half a line under it. Insetting the plot by that
                    // half line instead cost a small chart one of its ticks.
                    float32_t at_y = ticks[index].position - label_height * 0.5f;
                    at_y = at_y + label_height > plot.y + plot.height ? plot.y + plot.height - label_height : at_y;
                    at_y = at_y < plot.y ? plot.y : at_y;
                    add_text(buffer, paragraph, {at_x, at_y}, solid(tokens.axis_label));
                }
            }

            // The axes' names, said in the axis-title paint: y's above its own labels and y2's above
            // its own, right-aligned, on the line the gutter kept for them; x's under its labels at
            // the plot's end, where the eye leaves the axis.
            {
                const char *names[3] = {y_named ? options.y.label : nullptr, y2_named ? options.y2.label : nullptr, options.x.label && !options.x.hidden ? options.x.label : nullptr};
                for (uint32_t which = 0; which < 3; which++)
                {
                    if (!names[which])
                    {
                        continue;
                    }
                    float32_t room = which == 2 ? plot.width : (which == 0 ? plot.x - bounds.x + plot.width * 0.5f : bounds.x + bounds.width - plot.x - plot.width * 0.5f);
                    pyco::text::paragraph_t paragraph = pyco::text::layout(tokens.text, tokens.style, string(names[which]),
                                                                           {.truncate = pyco::text::truncate_t::end, .width = room * scale(builder)}, scratch);
                    float32_t width = paragraph.size.x / scale(builder);
                    vector2_t at = {};
                    if (which == 0)
                    {
                        at = {plot.x - (y_count ? widest_y + CHART_AXIS_GAP : 0.0f), plot.y - name_height - CHART_NAME_GAP};
                    }
                    else if (which == 1)
                    {
                        at = {plot.x + plot.width + (y2_count ? widest_y2 + CHART_AXIS_GAP : 0.0f) - width, plot.y - name_height - CHART_NAME_GAP};
                    }
                    else
                    {
                        at = {plot.x + plot.width - width, plot.y + plot.height + CHART_AXIS_GAP + x_height + CHART_TICK_LENGTH + CHART_NAME_GAP};
                    }
                    at.x = at.x < bounds.x ? bounds.x : at.x;
                    at.x = at.x + width > bounds.x + bounds.width ? bounds.x + bounds.width - width : at.x;
                    add_text(buffer, paragraph, at, solid(tokens.axis_title));
                }
            }

            // The title, and the subtitle under it on the line the gutter kept for it - which nothing
            // drew. Both are cut with an ellipsis at the chart's width, where a long title ran off
            // the element's edge and was clipped mid-word; the whole of it is the item's label.
            float32_t text_top = bounds.y;
            if (options.title)
            {
                pyco::text::text_style_t title_style = tokens.style;
                title_style.pixel_size = tokens.font_size * 1.15f * scale(builder);
                pyco::text::paragraph_t paragraph = pyco::text::layout(tokens.text, title_style, string(options.title),
                                                                       {.truncate = pyco::text::truncate_t::end, .width = bounds.width * scale(builder)}, scratch);
                add_text(buffer, paragraph, {bounds.x, text_top}, solid(tokens.axis_title));
                text_top += tokens.font_size * 1.4f + CHART_TITLE_GAP;
            }
            if (options.subtitle)
            {
                pyco::text::paragraph_t paragraph = pyco::text::layout(tokens.text, tokens.style, string(options.subtitle),
                                                                       {.truncate = pyco::text::truncate_t::end, .width = bounds.width * scale(builder)}, scratch);
                add_text(buffer, paragraph, {bounds.x, text_top}, solid(tokens.axis_label));
            }

            // the colorbar, in the room the legend's would have taken
            if (colorbar && legend_extent > 0.0f)
            {
                const heatmap_options_t &heat = colorbar->options.heatmap;
                float64_t low = heat.minimum;
                float64_t high = heat.maximum;
                if (low == high)
                {
                    series_extent(colorbar->series, colorbar->series.y, &low, &high);
                }
                float32_t bar_x = bounds.x + bounds.width - legend_extent + CHART_LEGEND_GAP;
                float32_t bar_top = plot.y;
                float32_t bar_height = plot.height;
                // one band per device row would be exact and is not worth it: the ramp is read for
                // its direction, so a few dozen steps is indistinguishable and bounded
                uint32_t steps = (uint32_t)(bar_height < 64.0f ? bar_height : 64.0f);
                steps = steps < 2 ? 2 : steps;
                for (uint32_t step = 0; step < steps; step++)
                {
                    float64_t t = 1.0 - (float64_t)step / (float64_t)(steps - 1); // high at the top
                    color_t color = _chart_channel_color(context(builder), heat.diverging, low + t * (high - low), low, high);
                    float32_t y = bar_top + bar_height * (float32_t)step / (float32_t)steps;
                    add_rect(buffer, {bar_x, y, CHART_COLORBAR_WIDTH, bar_height / (float32_t)steps + 1.0f}, {.fill = solid(color)});
                }
                add_rect(buffer, {bar_x, bar_top, CHART_COLORBAR_WIDTH, bar_height}, {.border = solid(tokens.axis), .border_width = pixels(1)});
                char text[64];
                uint32_t decimals = _channel_decimals(low, high);
                for (uint32_t end = 0; end < 2; end++)
                {
                    scale_format_value(text, sizeof(text), end ? low : high, decimals, false);
                    pyco::text::paragraph_t paragraph = pyco::text::layout(tokens.text, tokens.style, string(text), {}, scratch);
                    float32_t at_y = end ? bar_top + bar_height - label_height : bar_top;
                    add_text(buffer, paragraph, {bar_x + CHART_COLORBAR_WIDTH + 4.0f, at_y}, solid(tokens.axis_label));
                }
            }

            // the legend, whose entries could only be known once the marks were called, in the room
            // the gutter kept for it on its side
            if (frame->legend_count && legend_extent > 0.0f)
            {
                rectangle_t room = _legend_area(options.legend, legend_extent, bounds, plot, bounds.y + legend_origin_y);
                _legend_declare(builder, options.legend, entries, entry_count, room, {bounds.x, bounds.y}, legend_line, frame->mark_count, &chart->hidden_series, &chart->event);
            }

            // The tooltip, last of all so it is over every other thing the chart drew.
            if (chart->picked.valid && pointer_in_plot)
            {
                chart_tooltip_t kind = options.tooltip;
                if (kind == chart_tooltip_t::automatic)
                {
                    uint32_t visible = 0;
                    for (uint32_t index = 0; index < frame->mark_count; index++)
                    {
                        visible += marks[index].hidden || marks[index].kind == _mark_kind_t::reference ? 0 : 1;
                    }
                    kind = pick == chart_pick_t::nearest_x && visible > 1 ? chart_tooltip_t::shared : chart_tooltip_t::point;
                }
                if (kind != chart_tooltip_t::none)
                {
                    _draw_tooltip(builder, chart, buffer, tokens, scratch, kind, plot, bounds);
                }
            }

            end_box(builder); // begin_item is closed by end_box
            frame->active = false;
        }
    } // namespace ui
} // namespace pyco
