#pragma once
// pyco_base/src/ui/components/authoring/internal.h - what the authoring controls share with each
// other, and nothing else. Built on the *public* core exactly as every other component
// family is: this file includes pyco_base.h and the components' own shared header, never the ui
// core's internal.h. If one of these needs something pyco_base.h does not expose, the core is given
// it as public API - never a private back door, or the check that an app can write the same
// control means nothing.
//
// What is shared, and where it is defined. The handle, the snapshot a cancelled drag is put back
// from and the report a field gives of its editor's layer are editors.cpp's, which every editor in
// the family is built on. The colors a curve editor and a gradient editor draw in are defined beside
// the editor that owns them (curves.cpp, gradients.cpp) and declared here so a headless case can
// measure them per preset. The histogram's area, its scale and its read-out are histogram.cpp's,
// shared with the levels control. The checkerboard is the color picker's (`_checkerboard`, in the
// components' own internal.h), which a gradient's ramp and its stops are read against too. A helper
// nothing calls is the same defect as an option nothing reads, so each is added by the control that
// first draws with it.

#include "../internal.h"

namespace pyco
{
    namespace ui
    {
        // ---- a handle ------------------------------------------------------------------------
        // The square a person drags, in the plot's own points. **One function answers where it is
        // drawn and where it is hit**, which is the `_grid_fill_handle_box` rule and the reason
        // this is here rather than inside curves.cpp: a target the eye can see and the pointer
        // cannot hit is worse than no target at all, and two expressions for one rectangle drift
        // the first time either is nudged. Centred on the point, so half of it is already past
        // every edge - which is also why a gesture on one measures travel from the press rather
        // than reading the pointer absolutely.
        rectangle_t _authoring_handle_box(vector2_t at, float32_t size);

        // ---- what a curve editor draws in ------------------------------------------------------
        // Here rather than inside curves.cpp so that a headless case can measure the fallbacks per
        // preset - which is what `table_stripe` taught: a token with a value can still be the same
        // value as the thing it has to be told apart from, and only a number says so.
        struct _curve_tokens_t
        {
            color_t plot_background, grid, grid_minor, line, selected, muted, box;
            pyco::text::context_t text;
            pyco::text::text_style_t style;
        };

        // The colors alone, off a theme and nothing else - so the fallbacks are **measured** per
        // preset by a headless case rather than looked at. `table_stripe` is why that is a number:
        // a token that has a value can still be the same value as the thing it has to be told from.
        _curve_tokens_t _curve_theme(const theme_t &tokens, color_t color); // `color` = the active curve's; {} -> accent

        // ---- what a gradient editor draws in ---------------------------------------------------
        // Its colors off a theme and nothing else, for the curve's reason: a selected mark against
        // the track it stands on and against the checkerboard in its body is a number a headless
        // case measures per preset, not a look.
        struct _gradient_tokens_t
        {
            color_t ground;   // the track, and a mark's walls
            color_t outline;  // an unselected mark and a diamond
            color_t selected; // a selected mark's roof
            color_t ring;     // a selected mark's outline, which reads on the track whatever the roof does
            color_t error;    // a stop pulled off the track, which the release will take
            color_t border;   // the ramp's and the preview's edge
        };
        _gradient_tokens_t _gradient_theme(const theme_t &tokens);

        // ---- a histogram's area ----------------------------------------------------------------
        // One ribbon per channel: the bins' tops over the baseline. **One function**, because a
        // histogram view and a curve editor's backdrop draw the same shape and two copies of it
        // would drift the first time either was nudged - the `_authoring_handle_box` rule one level
        // up. A ribbon and **never add_path**: a path is cached in the atlas under its geometry,
        // and a histogram being re-binned under a drag is a new shape every frame - two page-wide
        // tiles a channel a frame, which filled all eight pages in under a second and left every
        // glyph after it without a slot. A ribbon is quad records with its shared sides hard, so a
        // translucent overlay has no seam at any bin either.
        //
        // `area` is in the buffer's own points, y growing down, and the shape is scaled against
        // `tallest` - which the caller computes over the channels it is drawing, so an overlay's
        // channels share one y scale and can be compared.
        void _histogram_ribbon(render_buffer_t buffer, const histogram_t &histogram, uint32_t channel, rectangle_t area, uint32_t tallest,
                               bool logarithmic, const paint_t &paint, allocator_t *scratch);

        // The rest of what the histogram view and the levels control share. The tallest bin over a
        // set of channels is what every drawn channel is scaled against - one y scale, or an
        // overlay says three different things about one height - and the color a channel takes
        // when the caller names none is the theme's, so a preset that retunes its palette retunes
        // these with it.
        // A bin's height as a fraction of the strip, linear or logarithmic - which is what the
        // `logarithmic` option *is*, so it is measurable by a case rather than only visible in a
        // picture. The log adds HISTOGRAM_LOG_FLOOR first, so an empty bin is 0 rather than minus
        // infinity and a bin of one sample is still drawn.
        float32_t _histogram_fraction(uint32_t count, uint32_t tallest, bool logarithmic);
        // The scale every drawn channel is measured against: on a linear view the tallest
        // **interior** bin, since a clipped end bin setting it flattens the rest (the ends reach
        // the top and their clipping marks say the rest); on a log view, or where no interior bin
        // holds anything, the tallest overall. A fraction never passes 1.
        uint32_t _histogram_tallest(const histogram_t &histogram, uint32_t channels, bool logarithmic);
        color_t _histogram_channel_color(const theme_t &tokens, uint32_t channel, const color_t *colors);
        void _histogram_draw(builder_t builder, render_buffer_t buffer, const histogram_t &histogram, rectangle_t area,
                             uint32_t channels, bool logarithmic, const color_t *colors, float32_t opacity);
        // The read-out's words: the bin and the count of **every** drawn channel in it, each named by
        // its initial when there is more than one (`131  R 393  G 210  B 88`), and the bare count when
        // there is one (`131: 393`). An overlay's plate giving one unnamed number would be naming
        // whichever channel happened to be drawn first. Returns the length written, which the
        // capacity bounds.
        uint32_t _histogram_readout(const histogram_t &histogram, uint32_t channels, uint32_t bin, char *out, uint32_t capacity);

        // ---- the snapshot a cancelled drag is put back from -----------------------------------
        // Escape during a drag restores the value as it was at the press and reports `cancelled`.
        // The snapshot is a copy of the caller's array taken on the frame of the press and held in
        // the state store for the length of the gesture, so it costs nothing while nothing is being
        // dragged. It is **bytes and a count**, not a typed list: a curve's points, a gradient's
        // stops and a levels' five handles are three different structs and one rule.
        //
        // The store hands each writer a copy applied at `end`, so the block is owned by the entry
        // and given back by a release hook - and re-seeding an entry that already holds one frees
        // what it holds first, since `while_declared` sweeps only on the frame nobody declares the
        // id and a second drag on the same control never lets that happen.
        struct _authoring_snapshot_t
        {
            allocator_t *allocator;
            void *bytes;
            uint32_t length; // elements
            uint32_t stride; // bytes each
            bool taken;      // one was taken and not given back yet - of nothing, when `length` is 0. Said outright, because a zeroed snapshot is **none** and none is not a snapshot of nothing
        };
        // True when the snapshot now holds all `length` entries, and `taken` with it - a snapshot of
        // nothing is a snapshot, which an editor whose value is empty takes when its first press adds
        // to it - and false when it could not be allocated, with `taken` false. **No snapshot, no
        // gesture**: a drag is measured from the snapshot and cancelled back to it, so one begun
        // without it has neither. `restore` puts back what was taken - a snapshot of nothing as a
        // count of 0, empty - and refuses one that was never taken or has been given back.
        bool _authoring_snapshot_take(_authoring_snapshot_t *snapshot, allocator_t *allocator, const void *source, uint32_t length, uint32_t stride);
        bool _authoring_snapshot_restore(const _authoring_snapshot_t &snapshot, void *destination, uint32_t *length, uint32_t capacity);
        void _authoring_snapshot_free(_authoring_snapshot_t *snapshot);
        void _authoring_snapshot_release(void *value, void *user_data); // the store's release hook shape: (value, user_data), in that order, both void *

        // ---- a ruler --------------------------------------------------------------------------
        // A strip of marks along one edge of a view: its ground, the edge facing the view, a mark
        // per tick - a major across the whole strip and labelled, a minor a third of it - and a
        // hairline following the pointer. **One drawing**, the canvas's in image pixels and the
        // waveform's in seconds, because what differs between the two is which
        // ticks there are and what they say - and those are the caller's: it chooses the ticks, puts
        // each on the device column it belongs on, and writes its label. The strip's own points,
        // `along` from its start.
        struct _ruler_mark_t
        {
            float32_t along;   // points from the strip's start
            bool major;        // across the whole strip, and labelled when `label` is set
            const char *label; // lives as long as the drawing call
        };
        struct _ruler_t
        {
            float32_t length, thickness; // points along the strip and across it
            bool vertical;               // down the left edge, its labels reading up the strip
            float32_t scale;             // device pixels per point: a mark is one device pixel wide
            color_t ground, edge, mark, pointer_color;
            const _ruler_mark_t *marks;
            uint32_t mark_count;
            bool pointer_valid;
            float32_t pointer; // points along the strip, already on the device grid
            pyco::text::context_t text;
            pyco::text::text_style_t label_style;
        };
        void _authoring_draw_ruler(render_buffer_t buffer, const _ruler_t &ruler, allocator_t *scratch);

        // ---- a field's layer, reported ---------------------------------------------------------
        // A field whose leading zone opens an editor in a layer says `activated` when the layer
        // opens and `deactivated` when it closes - **once each, however it happened**: the field's
        // own door, an Escape or an outside press the core answered, a close from inside the layer,
        // or an app's own open() and close() under the field's layer id. The one question that
        // covers every one of those is "is it open now, and was it at the last report", so that is
        // what is kept: whether the layer was open when the field last said, in a small entry under
        // the field's own id. `is_open` asks about live layers - a layer on its way out is not open
        // - so a dismissal is reported at the dismissal and not at the end of its fade.
        //
        // `opened` / `closed`: the field's own door acted this frame. open() and close() are
        // requests that land at `end`, so the layer does not show them until the next frame;
        // reporting them now keeps the report in the frame of the press, and recording them keeps
        // the next frame from reporting them a second time. Called on every frame the field is
        // declared, whatever its options - a popup switched off while open still closes.
        void _authoring_layer_report(builder_t builder, uint64_t control, uint64_t layer, bool opened, bool closed, field_event_t *event);

        // ---- the canvas ----------------------------------------------------------------------
        // The rung of the zoom ladder a step lands on from `zoom`: the next rung in `direction`,
        // clamped at the two ends, which are CANVAS_MINIMUM_ZOOM and CANVAS_MAXIMUM_ZOOM. From a
        // zoom between two rungs a step goes to the next one that way, never back to the one it
        // passed - and a zoom a hair off a rung counts as on it, or a rung reached by arithmetic
        // would be stepped to again.
        float32_t _canvas_ladder_step(float32_t zoom, int32_t direction);
        // The drawn image in the element's points: the exact view - the origin and the points per
        // image pixel - snapped onto the device grid edge by edge, the way the solver snaps an
        // element and a nearest paint snaps its edges. **One function**, because the image's box,
        // the checkerboard's, the pixel grid, the guides, the selection and every mapping the
        // canvas reports are all this rectangle, and two expressions for it would drift.
        rectangle_t _canvas_drawn(float64_t origin_x, float64_t origin_y, float64_t unit, uint32_t width, uint32_t height, float32_t scale);
        // The colors a guide and the selection's two lines are drawn in, off a theme and nothing
        // else, so a headless case measures them per preset against the ground and the picture.
        struct _canvas_tokens_t
        {
            color_t guide;           // a guide's line on its boundary: accent
            color_t guide_pair;      // ... and the line beside it: text_on_accent. A single accent line does not read on the dark presets' ground
            color_t selection_outer; // the selection's outer line: accent
            color_t selection_inner; // ... and its inner one: text_on_accent, the pair the calendar's selected day is drawn in
            color_t ruler;           // a ruler's ground
            color_t ruler_edge;      // the hairline between a ruler and the view
            color_t ruler_mark;      // its ticks and labels
            color_t ruler_pointer;   // the hairline following the pointer along it
            color_t ground;          // under everything, when the options name no background
        };
        _canvas_tokens_t _canvas_theme(const theme_t &tokens);

        // ---- the waveform --------------------------------------------------------------------
        // The colors it draws in, off a theme and the caller's envelope color and nothing else, so
        // a headless case measures the envelope's two opacities and the selection's wash against
        // every preset's ground rather than anyone looking at them.
        struct _waveform_tokens_t
        {
            color_t ground;         // the lanes: the chart's plot ground, else `background`
            color_t peak;           // the extremes: the envelope at WAVEFORM_PEAK_OPACITY
            color_t body;           // the RMS body and the samples' line: the envelope whole
            color_t selection;      // the selection's wash: the chart's brush, else `selection` at WAVEFORM_SELECTION_OPACITY
            color_t selection_edge; // its two hairlines: the envelope
            color_t baseline;       // a lane's zero: the chart's axis, else `border`
            color_t playhead;       // text
            color_t ruler, ruler_edge, ruler_mark, ruler_pointer;
        };
        _waveform_tokens_t _waveform_theme(const theme_t &tokens, color_t color); // `color` = the envelope's; {} -> the chart palette's first series
        // A tick's second as the ruler writes it, by the rung the ladder chose: `m:ss` from a second
        // up, `h:mm:ss` on a strip that reaches an hour, and `.mmm` after either below a second, more
        // digits under a millisecond. Returns the length written.
        uint32_t _waveform_time_label(float64_t seconds, float64_t step, bool hours, char *out, uint32_t capacity);
        // The ruler's marks for a window over a strip `width` points long: the clock's ladder - 1, 2, 5,
        // 10, 15 and 30 seconds and the same in minutes, 1 / 2 / 5 of a power of ten below a second - on
        // the device columns they are drawn at, the majors labelled. Into `scratch`, as many as the
        // window holds. What the drawing uses, and what a case reads the labels back from.
        uint32_t _waveform_ruler_marks(float64_t start, float64_t seconds, float32_t width, float32_t scale, _ruler_mark_t **marks, allocator_t *scratch);
        // The envelope's columns over a strip `width` points long at `scale`: one a device pixel, held to
        // WAVEFORM_COLUMNS_MAXIMUM and, past it, each widened so the window of `seconds` still spans the strip -
        // `*per_column` the seconds a column covers, `*column_width` its points. A width that is no number has none. What
        // the drawing uses, and what a case reads the bound back from.
        uint32_t _waveform_columns(float32_t width, float32_t scale, float64_t seconds, float64_t *per_column, float32_t *column_width);
    } // namespace ui
} // namespace pyco
