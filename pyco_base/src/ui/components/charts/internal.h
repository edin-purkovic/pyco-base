#pragma once
// pyco_base/src/ui/components/charts/internal.h - what the chart files share, and nothing else.
// Built on the *public* core exactly as every other component is: if a chart needs
// something pyco_base.h does not expose, the core is given it as public API - never a
// private back door, or the check that an app can write the same chart means nothing.

#include "../internal.h"

namespace pyco
{
    namespace ui
    {
        // ---- the min/max pyramid (shared) ---------------
        // A mip chain of extremes over a run of values: level 0 holds the extremes of each block of
        // 2^`base` values, level 1 of each pair of those, and so on. A query for a range - the
        // values under one pixel column - descends to the coarsest blocks that lie wholly inside it
        // and reads the few values at its two ragged ends, so a column costs O(2^base + log n) and
        // a frame O(columns * that), **independent of how long the run is** in the term that
        // matters. One pyramid serves the chart's line mark and the waveform, which is why it is
        // here rather than private to either.
        //
        // A block holds the **indices** of its extremes, not their values: that keeps the values
        // exact (a float32 copy of a float64 sample would round) and keeps the *order* the two
        // occurred in, which the line mark needs - a minimum emitted before its maximum
        // unconditionally makes a peak read as a notch. The waveform asks for one more array, the
        // **sum of squares** per block, so a column's RMS is a sum over the same blocks its
        // extremes came from.
        //
        // `base` is the owner's trade between memory and a column's cost. The line mark's is 1 -
        // pairs, as it always was - since it decimates series of a few hundred thousand points. A
        // sound is tens of millions of samples, and at pairs the pyramid would hold four times the
        // sound's own memory beside it; at 64 frames a block it holds an eighth, and a column's two
        // ragged ends are at most 126 values read directly.
        //
        // What the values are is a source: a channel read in place - a pointer, a stride and a type,
        // the chart's model - or, with `average` above 1, the mean of that many consecutive values
        // of the channel's type from each entry's first, which is a mixed lane of interleaved audio
        // with no copy of the mix anywhere.
        struct _minmax_source_t
        {
            channel_t channel; // each entry's first value
            uint32_t count;    // entries
            uint32_t average;  // values averaged into one entry: 0 or 1 is the value itself
        };
        struct _minmax_level_t
        {
            uint32_t *minimum, *maximum; // indices of the extremes of each block
            float64_t *squares;          // the sum of the squares of each block's finite values; null when not asked for
            uint32_t length;
        };
        struct _minmax_pyramid_t
        {
            allocator_t *allocator;
            uint64_t version; // what the owner built it at: the pyramid never decides its own freshness
            uint32_t count;
            uint32_t base;
            uint32_t level_count;
            _minmax_level_t levels[CHART_PYRAMID_LEVELS];
            uint32_t root_minimum, root_maximum; // the whole run's extremes, O(1)
            bool root_valid;
        };
        float64_t _minmax_value(const _minmax_source_t &source, uint32_t index);
        // False when a level could not be allocated. What was built is still right - a query
        // descends only as far as the levels there are - but a caller that promises a whole
        // pyramid, as a waveform summary does, has to know it is not one.
        bool _minmax_pyramid_build(_minmax_pyramid_t *pyramid, const _minmax_source_t &source, uint64_t version, uint32_t base, bool squares, allocator_t *allocator);
        void _minmax_pyramid_free(_minmax_pyramid_t *pyramid);
        // The extremes of [first, last) as indices, and - when `squares` is not null - the sum of the
        // squares of its finite values, which needs a pyramid built with them. False for an empty
        // range or one with no finite value in it.
        bool _minmax_pyramid_query(const _minmax_pyramid_t *pyramid, const _minmax_source_t &source, uint32_t first, uint32_t last, uint32_t *minimum, uint32_t *maximum,
                                   float64_t *squares);
        size_t _minmax_pyramid_bytes(const _minmax_pyramid_t &pyramid); // what it holds beside the values

        // Which mark a recorded entry is. `custom` is the app's own, through chart_custom, and it
        // is deliberately one of the same list rather than a second mechanism.
        enum class _mark_kind_t : uint32_t
        {
            custom = 0,
            line,
            area,
            bar,
            scatter,
            histogram,
            candlestick,
            box,
            heatmap,
            gantt,
            error_bars,
            reference,
            pie,
            // in space
            surface3,
            scatter3,
            bar3,
            line3,
            mesh3,
        };

        // The options of every mark, in one union. A union rather than a copy of variable size
        // because the set is closed and bounded, which keeps a recorded mark a plain value with no
        // allocation and no type erasure behind it.
        union _mark_options_t
        {
            line_options_t line;
            area_options_t area;
            bar_options_t bar;
            scatter_options_t scatter;
            histogram_options_t histogram;
            candlestick_options_t candlestick;
            box_options_t box;
            heatmap_options_t heatmap;
            gantt_options_t gantt;
            error_bars_options_t error_bars;
            reference_options_t reference;
            pie_options_t pie;
            custom_options_t custom;
            surface3_options_t surface3;
            scatter3_options_t scatter3;
            bar3_options_t bar3;
            line3_options_t line3;
            mesh3_options_t mesh3;
        };

        struct _chart_mark_t // one recorded mark: what a call copied in, to be drawn by end_chart
        {
            _mark_kind_t kind;
            series_t series;
            _mark_options_t options;
            chart_draw_t draw; // `custom` only
            void *user_data;
            const char *label;
            color_t color;
            bool dashed;    // the palette repeated, so this series is told apart by its dash
            bool secondary; // on the y2 axis
            bool hidden;    // toggled off in the legend
            uint32_t index; // its own series index, which is what the legend and the pick report
            // what it contributed to the fit, computed once at record time
            bool has_extent;
            float64_t x_minimum, x_maximum, y_minimum, y_maximum;
            // Derived numbers a mark computes at **record** time because the fit needs them: a
            // histogram's bin counts and a box plot's quartiles are what the y axis is fitted to,
            // so computing them in the draw would be a frame late. They live in the frame's
            // temporary arena, like the mark array itself.
            float64_t *derived;
            uint32_t derived_count;
            float64_t derived_low, derived_high; // a histogram's bin range
            const void *pyramid;                 // the series' min/max summary, when it has one
            const void *grid;                    // and its nearest-sample grid, for an unordered cloud's pick
            bool deferred_extent;                // its y extent is taken from the pyramid's root in end_chart
            uint32_t group_size, group_slot;     // a grouped bar's place in its run, resolved at the draw and read by the hit
        };

        // Drawing helpers shared by the marks, so that a projection bug is one bug.
        // A solved rectangle in the chart's own unit. `element_result` and `item_t::rectangle`
        // answer in **pixels**, while everything a chart places - its bounds, the plot, the
        // scales' ranges and so every mark and every custom draw - is measured in the element's
        // own points, as the pointer already is. Read as points, a chart at a scale of 2 was laid
        // out at twice its size and clipped to its top-left quarter: no x axis, half the domain,
        // a quarter of a donut. Every golden page runs at 1, where the two units agree.
        rectangle_t _chart_points(rectangle_t pixels, float32_t points_scale);
        // ... and the room inside the box's padding, in the element's own points: where a chart
        // draws. A chart in a frame of its own drew its title over the frame's border.
        rectangle_t _chart_content(rectangle_t solved, const edges_t &padding, float32_t points_scale);
        // The ground a chart is drawn on: its frame's fill where that is one color, else the theme's
        // plot ground. A marker's outline is drawn in it, as a pie's pad shows it between two slices:
        // the palette is measured against it on every preset, where an outline in the marker's own
        // color vanished into the fill. (A wireframe over faces in space is not: it is drawn in a
        // tone of each face, since a ground-colored mesh over a dense surface is the ground.)
        color_t _chart_ground(builder_t builder, const style_t &frame_style);
        // A channel's color: a value of a domain through the sequential ramp, or the diverging one
        // in **two slopes meeting at zero**, each running to its own end of the domain - the neutral
        // color is zero's, which is what "diverging" means. One function for a scatter's channel, a
        // heatmap and its colorbar and the three marks in space: each mapped the domain linearly
        // onto the ramp, so a fitted domain from -10 to 50 drew 20 as neutral and 0 as blue.
        color_t _chart_channel_color(context_t context, bool diverging, float64_t value, float64_t low, float64_t high);
        // An axis's ticks with the axis's own words on them. A value axis's labels are the ladder's,
        // said again with its `decimals` where it states them and its `unit` after each - the tick
        // labels are the first thing that option's comment names, and they had neither, the unit
        // reaching the read-out and the tooltip alone. A band axis is thinned only where its names
        // would collide, measured along the axis - the widest across x, a line down y: a band is
        // data, and the value ladder's forty points, which say how dense *numbers* should be,
        // dropped weekdays down y that fitted and let long names across x run into each other.
        uint32_t _chart_axis_ticks(builder_t builder, const scale_t &axis_scale, const axis_options_t &options, bool vertical, tick_t *out, uint32_t capacity, allocator_t *scratch);
        // A logarithmic scale's ladder, `scale_ticks`'s for that kind - of a scale `scale_valid` passed - and, when `steps`
        // is not null, the multipliers its walk took: each writes a tick or ends its power, so a case reads
        // that the walk is bounded by what it writes, whatever the base and the domain.
        uint32_t _chart_log_ticks(const scale_t &scale, tick_t *out, uint32_t capacity, const tick_options_t &options, allocator_t *scratch, uint64_t *steps);
        // Where a sample of a mark made of points is drawn - what a pick measures to and where its ring
        // stands: at its value, at a stacked layer's top, and at the middle of a range band's span.
        // False for a sample drawn as nothing. The pick projected every one at its own `y`, so a
        // stacked layer was picked at its own value, under the layer it is stacked on, and a band
        // with no `y` at the foot of its axis.
        bool _chart_point_at(const chart_t &chart, const _chart_mark_t &mark, uint32_t index, chart_sample_t *sample, vector2_t *at);
        // For tests/core: what a chart in space says on its axes, before any of it is placed - each
        // word's text, its axis (0 x, 1 y, 2 z) and whether it is the axis's name. How many there are.
        uint32_t _chart3_axis_words(builder_t builder, const chart3_options_t &options, const chart3_t &chart, const char **texts, uint32_t *axes, bool *names, uint32_t capacity);
        // A value folded by `si` without rounding it: `decimals` is the unfolded number's places, the
        // point is moved three places a fold and the zeros the move brought in are dropped - 12 500 at
        // no places is 12.5k, 12 000 is 12k. What a read-out and a tooltip say: the axis's own places,
        // a step's in the folded unit, round 12 500 on a 3 000 step to "12k", a different number.
        uint32_t _scale_format_exact(char *buffer, size_t size, float64_t value, uint32_t decimals, bool si);
        // How far an axis's words stand from what they label, in the plane and in space alike.
        constexpr float32_t CHART_AXIS_GAP = 6.0f; // between an axis's labels and the plot - or, in space, the edge they are up
        constexpr float32_t CHART_NAME_GAP = 3.0f; // between an axis's name and what it names
        vector2_t _chart_project(const chart_t &chart, const _chart_mark_t &mark, float64_t x, float64_t y);
        const scale_t &_chart_y(const chart_t &chart, const _chart_mark_t &mark);
        int64_t _series_time(const channel_t &channel, uint32_t index);
        bool _series_sample(const series_t &series, uint32_t index, chart_sample_t *out);
        // Whether a series carries a channel: one it points at, or - for a callback series - any of
        // its own seven, since a sample has a field for each and is read whole, a field the callback
        // leaves being {}. One question, asked wherever a mark reads a channel only some series
        // have: asking the channel's memory alone said no to every channel of a callback series,
        // whose channels are all empty. A channel that is not one of the series' own - a mesh's
        // `z_channel` - is carried by its memory alone, callback or not.
        bool _series_carries(const series_t &series, const channel_t &channel);
        // One channel at one sample, wherever the series keeps it: a callback series' own channels from
        // its sample - the callback asked once a read, which is what "slower by the call" means - and
        // any other from its memory. Every mark reads a channel through this or `_series_sample`:
        // fifteen of them read y with `series_value`, which asks the memory alone, so a pie, a stack,
        // a histogram, a box, a heatmap, a sparkline and three marks in space drew a callback series
        // as zeros. `series_value` itself is for a path that has already asked `!series.sample` - the
        // decimation, the pyramid, a binary search over the memory.
        float64_t _series_read(const series_t &series, const channel_t &channel, uint32_t index);
        // ... and x at one sample: the callback's, the channel's, or the index where there is neither.
        float64_t _series_x(const series_t &series, uint32_t index);
        // Where an error bar ends: its two values on the axis its error is on - y, or x for a
        // `horizontal` one - read as absolute values, or as offsets from the sample's y when
        // `relative`. **One answer for the drawing, the fit and the pick**, the `_bar_geometry`
        // rule: the fit read `low` and `high` as absolute values while the drawing read them as
        // offsets, and fitted a domain the whiskers ran out of. False for a sample with no finite
        // ends, which is drawn and fitted as nothing.
        bool _error_bar_ends(const error_bars_options_t &options, const chart_sample_t &sample, float64_t *low, float64_t *high);
        // ... and where it stands: across its value axis, the place it decorates - a band's centre on a
        // band axis, since a whisker belongs over the bar drawn there - and the point a pick measures
        // to, its value at that place. The drawing and the pick ask these and nothing else.
        float32_t _error_bar_place(const chart_t &chart, const _chart_mark_t &mark, uint32_t index, const chart_sample_t &sample);
        vector2_t _error_bar_point(const chart_t &chart, const _chart_mark_t &mark, uint32_t index, const chart_sample_t &sample);
        // A gantt sample's row: its `y` where the series carries one - several tasks may share a row,
        // as a resource's do, and a callback series' row is always its sample's `y` - else its index.
        float64_t _gantt_row(const series_t &series, uint32_t index, const chart_sample_t &sample);
        // ... and its bar: from its low to its high along x, on its row - on a band y axis a band,
        // named by the axis's names, and on a value axis a unit of it, the extent padded by half a row
        // either side. **One function for the drawing and the pick**, the `_bar_geometry` rule: the
        // pick counted rows from the plot's top while the drawing put row 0 at the bottom, so the top
        // bar answered for the bottom one.
        struct _gantt_geometry_t
        {
            bool valid;
            float32_t from, to;       // along x
            float32_t centre, height; // across y
            chart_sample_t sample;
        };
        _gantt_geometry_t _gantt_geometry(const chart_t &chart, const _chart_mark_t &mark, uint32_t index);
        // Where a reference's label goes (series.cpp, which says why): sitting on a horizontal line and
        // right of a vertical one, flipped to the other side when its own would leave the plot, and kept
        // inside a plot too small for either. `line` is the line's place across its axis, `size` the
        // label's box and `em` the size it was laid out at, all in the chart's points.
        vector2_t _reference_label_at(const rectangle_t &plot, bool horizontal, float32_t line, vector2_t size, float32_t em);
        // What the tooltip says at the picked sample, row by row: the heading first, then a row per
        // number with its swatch - `{}` for none - and how many there are. The drawing places these and
        // nothing else, and a case reads them, since what a reader reads is the rows and the sheet only
        // puts them somewhere. Answered from the marks `end_chart` drew with, so asked after it and
        // inside the same frame; 0 with no pick.
        constexpr uint32_t CHART_TOOLTIP_MAXIMUM_ROWS = CHART_MAXIMUM_SERIES + 1;
        uint32_t _chart_tooltip_rows(builder_t builder, chart_t *chart, chart_tooltip_t kind, const char **rows, color_t *swatches, uint32_t capacity);

        // Every mark's drawing half lives in series.cpp and is called by end_chart, never by the
        // app: the recording half is what the app calls.
        void _chart_draw_mark(builder_t builder, chart_t *chart, _chart_mark_t *mark, render_buffer_t buffer);
        void _chart_refit(_chart_mark_t *mark);
        // A normalized stack's extent in shares of 100, along its value axis - y, or x under a
        // horizontal bar. Known only once every mark is in, since a share is of the final total, so
        // end_chart asks it in the fit; it was recorded in raw totals while the drawing divided, and
        // every normalized mark was drawn flat against the foot of an axis reaching the totals.
        void _chart_normalized_extent(const chart_t &chart, _chart_mark_t *mark);
        // Which sample the pointer is **inside**, for the marks that draw an area rather than a
        // point; `series.count` when it is inside none, and for a histogram the *bin* rather than a
        // sample. The marks made of points return count and are picked by distance instead.
        uint32_t _chart_mark_at(const chart_t &chart, const _chart_mark_t &mark, vector2_t pointer);
        uint32_t _chart_pie_at(const chart_t &chart, const _chart_mark_t &mark, vector2_t pointer); // polar.cpp // the extent from the pyramid's root, once it exists
        _chart_mark_t *_chart_record(builder_t builder, chart_t *chart, _mark_kind_t kind, const series_t &series, const char *label, color_t color);
        void _draw_pie(builder_t builder, chart_t *chart, _chart_mark_t *mark, render_buffer_t buffer); // polar.cpp
        // The legend (frame.cpp), the plane's and space's alike: a scroll container of real entries,
        // which beside the plot is as wide as its widest entry - at most `maximum_extent` - and
        // scrolls down when longer than the plot is tall, and above or below it wraps into rows up to
        // `maximum_extent`, a third of the chart's height unsaid, and scrolls past that. An entry
        // names a series, which a click toggles and Shift+click isolates, or a pie's slice, which
        // toggles nothing (`LEGEND_NONE`).
        constexpr uint32_t LEGEND_NONE = 0xffffffffu;
        struct _legend_entry_t
        {
            const char *label;
            color_t color;
            bool hidden;     // its series switched off: drawn faded
            uint32_t series; // the bit a click toggles, or LEGEND_NONE
        };
        // The room the legend takes across its side, the gap to the plot included; 0 when there is none.
        // `run_room` is how long a legend beside the plot may run before it scrolls.
        float32_t _legend_room(builder_t builder, const legend_options_t &options, const _legend_entry_t *entries, uint32_t count, rectangle_t bounds, float32_t line,
                               float32_t run_room);
        // Where the legend stands on its side: its room less the gap to the plot, beside the plot and
        // as tall as it, or above or below it and as wide as the chart. `above_top` is where a legend
        // above starts, under whatever is above it.
        rectangle_t _legend_area(const legend_options_t &options, float32_t room, rectangle_t bounds, rectangle_t plot, float32_t above_top);
        // ... and the legend itself in `room`, in the element's own points; `content_origin` is the
        // padded corner its absolute children are placed from, and `series_count` how many series a
        // Shift+click on one hides.
        void _legend_declare(builder_t builder, const legend_options_t &options, const _legend_entry_t *entries, uint32_t count, rectangle_t room,
                             vector2_t content_origin, float32_t line, uint32_t series_count, uint64_t *hidden_series, chart_event_t *event);
        // A pie's slices in the order they are drawn: sorted by share unless `no_sort`, the tail past
        // `maximum_slices` folded into one `other`. One answer for the drawing, the pick and the legend.
        struct _pie_slices_t
        {
            float64_t *values;
            uint32_t *order; // each drawn slice's sample
            uint32_t drawn;  // the slices before the `other` bucket
            float64_t total;
            float64_t other; // the folded tail; 0 when nothing was folded
        };
        bool _pie_slices(const _chart_mark_t &mark, allocator_t *scratch, _pie_slices_t *out);
        // ... and a drawn slice's color, the `other` bucket's included: the drawing's and the legend's.
        color_t _pie_slice_color(builder_t builder, const _chart_mark_t &mark, uint32_t index, uint32_t slice_count, bool is_other);
        // Whether a slice's label fits it (polar.cpp): the label's box, its corners and the middles of
        // its sides, inside the annular wedge from `from` to `to` between `inner` and `outer`.
        bool _pie_label_inside(vector2_t centre, float32_t inner, float32_t outer, float32_t from, float32_t to, rectangle_t label);
        void _draw_marker(render_buffer_t buffer, marker_shape_t shape, vector2_t at, float32_t size, color_t color, float32_t outline, color_t outline_color);
        // in space: the basis is space3.cpp's own, passed opaquely so that the camera's
        // shape stays private to the file that owns it
        void _chart3_draw_mark(builder_t builder, chart3_t *chart, _chart_mark_t *mark, render_buffer_t buffer, const void *basis);
        // The decimation pyramid, opaque outside data.cpp: a min/max mip chain in the
        // state store under the chart's id, keyed on the series' version and count together.
        void *_chart_pyramids(builder_t builder, uint64_t chart_id, const series_t *series, uint32_t count, const void **out);
        bool _chart_pyramid_extent(const void *pyramid, const series_t &series, float64_t *minimum, float64_t *maximum);
        bool _chart_pyramid_column(const void *pyramid, const series_t &series, uint32_t first, uint32_t last, uint32_t *minimum_index, uint32_t *maximum_index);
        // For tests/core: one throwaway pyramid over a series, one range queried through it.
        const void *_chart_grid_for(void *set, uint32_t index, const series_t &series);
        bool _chart_grid_near(const void *grid, float64_t x, float64_t y, float64_t radius_x, float64_t radius_y, const uint32_t **indices, uint32_t *first,
                              uint32_t *last, uint32_t *cell_cursor);
        bool _chart_pyramid_probe(const series_t &series, uint32_t first, uint32_t last, uint32_t *minimum_index, uint32_t *maximum_index, allocator_t *allocator);
        // The lattice's traversal order, which is the exactness claim of the charts in space and therefore a
        // property to assert rather than a picture to look at: the camera's octant decides which
        // corner the walk starts from, and every cell is then drawn after everything behind it.
        // Declared here rather than in the core's internal.h - a component never reaches into
        // that - and tests/core includes this header directly, exactly as it does the editor's.
        struct _lattice_walk_t
        {
            bool reverse_columns, reverse_rows, columns_outer;
        };
        _lattice_walk_t _chart3_lattice_walk(vector3_t eye);
    } // namespace ui
} // namespace pyco
