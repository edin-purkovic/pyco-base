#pragma once
// pyco_base/src/ui/components/grid/internal.h - what the grid files share, and nothing else.
// Built on the *public* core exactly as every other component is: if the grid needs
// something pyco_base.h does not expose, the core is given it as public API - never a
// private back door, and never a reach into the code
// editor, whose construction this borrows and whose internals it does not.

#include "../internal.h"

namespace pyco
{
    namespace ui
    {
        // ---- axis.cpp ------------------------------------------------------------------------
        // The prefix sum is over the *overrides*. Everything in this file is O(log k) or O(k) in
        // the number of entries an app has resized or hidden, and nothing anywhere is O(count).

        float32_t _axis_default(const grid_axis_t &axis);                    // the resolved default: never 0
        float32_t _axis_minimum(const grid_axis_t &axis);                    // the resolved floor
        uint32_t _axis_lower_bound(const grid_axis_t &axis, uint32_t index); // overrides with .index < index
        float64_t _axis_prefix(grid_axis_t *axis, uint32_t overrides_below); // the deltas of the first N overrides
        bool _axis_ensure_tree(grid_axis_t *axis);                           // rebuilds it when an insert or a removal left it stale; false, left stale, when its room was refused - said once until it is built
        // The first **visible** entry at or after `index`, and `count` when there is none. Every
        // loop over a window in this component steps with this rather than with `index + 1`: a
        // window is a range of *indices*, and hiding a run - which is what a filter is - puts the
        // whole of that run inside it. Walking it entry by entry made a frame a function of the
        // filter's length instead of the viewport's, measured at 0.12 ms against 33.8 ms over a
        // quarter of a million hidden rows. A hidden run occupies no position at all, so one
        // `grid_axis_at` steps over the whole of it.
        uint32_t _axis_visible_from(grid_axis_t *axis, uint32_t index);

        // ---- panes.cpp -----------------------------------------------------------------------
        // An axis is divided into **bands**, each a contiguous run of entries with one scroll
        // behaviour, and the panes are the outer product of the two axes' band lists. One
        // construction, from which a header strip, a frozen pane, a column pinned to the trailing
        // edge and a split all fall out rather than being four special cases.
        //
        //     [ header ] [ frozen leading ] [ scrolling ] [ scrolling (a split) ] [ frozen trailing ]
        //
        // Five slots, four bands: a freeze and a split are mutually exclusive on the same axis,
        // which is the rule Excel has and what keeps the list at four and the pane grid at sixteen.
        enum class _grid_band_kind_t : uint32_t
        {
            scrolling = 0, // an offset of its own: the wheel, the scrollbars and the keyboard move it
            frozen,        // pinned: always showing its own entries, and it clips rather than scrolls
            header,        // a fixed strip outside the entry space: the column letters, the row numbers
        };

        // Which of the five places a band is in, which is **not** its index in the list: adding a
        // split or losing a freeze moves every index after it, and the panes' ids are derived from
        // this. An id is how a scroll offset finds its way back to the same pane next frame, so an
        // id that moved when a split appeared would hand the body pane the header's offset.
        enum class _grid_band_slot_t : uint32_t
        {
            header = 0,
            frozen_leading,
            scrolling,
            scrolling_split, // the second half of a split, which excludes a freeze on this axis
            frozen_trailing,
            _count,
        };

        struct _grid_band_t
        {
            _grid_band_kind_t kind;
            _grid_band_slot_t slot;
            uint32_t begin, end; // the entries it shows, end exclusive; empty for a header. A
                                 // frozen band's range is capped to what fits, so this is what it
                                 // *shows* and not what was asked for - the entries a cap took are
                                 // in the scrolling band, which is what keeps them reachable
            float32_t offset;    // points from the axis's leading edge, on screen
            float32_t extent;    // points it takes on screen
            float64_t content;   // what scrolls under it: a scrolling band's whole range, and its own
                                 // extent for a header or a frozen band, which clip instead
            bool scrolls;
        };

        struct _grid_bands_t
        {
            _grid_band_t bands[GRID_MAXIMUM_BANDS];
            uint32_t count;
            bool conflict; // a freeze and a split were both asked for; the freeze won
        };

        // Everything here is in **screen points** - the shell's own, which is sheet points times
        // the zoom - because that is what a band list is: how the room on screen is divided. Only
        // `_grid_band_t::content` is in sheet points, being a length of the axis rather than of
        // the region. The zoom is passed rather than folded into the numbers, since the frozen
        // bands are measured off the axis map and have to be brought across it.
        struct _grid_band_request_t
        {
            uint32_t frozen_leading, frozen_trailing;
            float32_t split;  // the divider, points from the scrolling region's leading edge; 0 = none
            float32_t header; // points; 0 = no header band
            float32_t region; // points the axis has on screen
            float32_t zoom;   // 0 reads as 1
        };

        struct _grid_pane_t
        {
            uint32_t row_band, column_band;
            rectangle_t area; // the shell's own points
        };

        struct _grid_panes_t
        {
            _grid_pane_t panes[GRID_MAXIMUM_BANDS * GRID_MAXIMUM_BANDS];
            uint32_t count;
        };

        // ---- selection.cpp -------------------------------------------------------------------
        // A range is clamped when it is *read* and never stored clamped, so that GRID_ALL goes on
        // meaning "to the end of the axis" when rows are appended. This is the other half: a range
        // whose start no longer exists is dropped, and the caret is moved to an entry that does.
        // Called by grid_view once a frame, since only it knows when the counts changed.
        void _grid_clamp_selection(grid_t *grid);

        void _grid_bands(grid_axis_t *axis, const _grid_band_request_t &request, _grid_bands_t *out);
        void _grid_panes(const _grid_bands_t &rows, const _grid_bands_t &columns, _grid_panes_t *out);

        // ---- view.cpp ------------------------------------------------------------------------
        // What one `grid_view` last laid out with, kept in the state store under the shell's id.
        // Four numbers and a window, and deliberately not the band list or the pane rectangles:
        // **the geometry is recomputed rather than remembered**. Everything it is derived from is
        // reachable by anyone holding the builder - the axes and the frozen counts from `grid_t`,
        // the band offsets live from `scroll_offset` - so a reader recomputes the same answer
        // instead of reading a copy that has to be kept in step with what made it. The four that
        // *are* kept are the ones nothing else can answer: the region is the shell's own solved
        // size, which is last frame's wherever it is read, and the header extents are the
        // options', which a reader has not been given.
        struct _grid_layout_t
        {
            // Where each band is scrolled to, by **slot**: two panes over one band share an
            // offset, so the band's value is the truth and a pane's is a copy of it that the wheel
            // or a thumb may have moved. Kept by slot rather than by index because a split
            // appearing moves every index after it.
            float64_t row_offsets[(uint32_t)_grid_band_slot_t::_count];
            float64_t column_offsets[(uint32_t)_grid_band_slot_t::_count];
            float32_t region_width, region_height; // the shell's content box, points
            float32_t column_header, row_header;   // the header bands' extents in **sheet** points, so a rebuild picks up the zoom for itself; 0 = none
            float32_t zoom;                        // resolved: never 0
            // How far along each axis the **scrollbars** reach, in sheet points from the axis's
            // own start. It is the used extent while the view is inside it and the stretch past
            // it while the view is not - see `_grid_reach`, which is the one place it is decided.
            // Remembered rather than re-derived every frame because a bar whose range is a
            // function of where the view is *now* runs away from the hand that is dragging its
            // thumb: the content shrinks as the offset comes back, which moves the thumb further
            // than the pointer went, once a frame, all the way home.
            float64_t row_reach, column_reach;
            grid_window_t window; // what the row pass last covered, over every pane
            bool laid_out;        // a grid_view has run at all
        };

        // The band lists, the panes and the ids, rebuilt from the grid and one layout record.
        struct _grid_geometry_t
        {
            _grid_bands_t rows, columns;
            _grid_panes_t panes;
            uint64_t pane_ids[GRID_MAXIMUM_BANDS * GRID_MAXIMUM_BANDS];
            float32_t zoom;
        };

        uint64_t _grid_pane_id(uint64_t grid_id, _grid_band_slot_t row_slot, _grid_band_slot_t column_slot);
        void _grid_geometry(grid_t *grid, uint64_t grid_id, const _grid_layout_t &layout, _grid_geometry_t *out);
        // The selected column spans of one row, inside [first, last] - merged and in order, so the
        // wash is drawn per span and a cell never asks the range list about itself. Per cell it
        // would be O(cells x ranges), which at a screenful and a hundred ranges is 384 000 tests a
        // frame for a question whose answer is a handful of rectangles.
        uint32_t _grid_row_spans(const grid_t &grid, uint32_t row, uint32_t first, uint32_t last,
                                 grid_range_t *out, uint32_t capacity);
        // Everything the panes' declare callbacks need, in the frame arena. One per grid_view, and
        // one `_grid_pane_context_t` per pane pointing back at it.
        constexpr float32_t _GRID_CELL_PADDING = 4.0f; // points either side of a cell's text, both files
        // The active cell's own border - and the open editor's, which wears the caret's color
        // because that is what an in-cell editor is. Shared rather than a constant in each file,
        // so the box that replaces the outline cannot be drawn a different width from it.
        constexpr float32_t GRID_ACTIVE_OUTLINE = 2.0f; // points

        // ---- draw.cpp ------------------------------------------------------------------------
        // The tokens the whole grid draws with, resolved **once a frame** into one struct rather
        // than read at each draw site. Two reasons, and the second is the one that will matter
        // later: a fallback chain evaluated per cell is a fallback chain evaluated fifteen hundred
        // times, and when the named-style hook lands wiring a skin into the
        // grid's chrome is this one function and not a sweep through every place a color is used.
        struct _grid_tokens_t
        {
            color_t surface, stripe, gridline, header, header_text, header_active, header_touched;
            color_t band_seam, band_shadow, selection, selection_idle, active_outline, fill_handle, pending;
        };
        _grid_tokens_t _grid_theme(const theme_t &theme);
        // Which of two neighbours draws the edge between them: the heavier border, and on a tie
        // the leading cell's. Decided once per edge so two cells cannot draw a double-width line
        // between them by accident.
        grid_border_t _edge_border(const grid_border_t &leading, const grid_border_t &trailing);
        // The style a cell's index names, or null for the theme's default - and one edge of one
        // cell drawn. Shared with the merges, which draw the anchor's fill and its four borders
        // against the *merged* rectangle: a merge is a cell with a bigger rectangle, so it has to
        // be drawn by the same two functions or a merged title block is the one cell in the sheet
        // whose fill and border are quietly dropped.
        const grid_style_t *_grid_style_at(const grid_options_t &options, uint32_t index);
        void _grid_draw_border(render_buffer_t buffer, const grid_border_t &border, const _grid_tokens_t &tokens, float32_t x,
                               float32_t y, float32_t length, bool vertical, float32_t hairline);

        // One laid-out cell paragraph. The key needs **no invalidation at all**: changed text is a
        // changed hash, a changed style is a changed index, a resized column is a changed width,
        // and a moved window is a changed scale. There is no version to forget to bump - the rule
        // the highlighter's watermark and the fold index already follow, in the one form where it
        // costs nothing.
        struct _grid_kept_entry_t
        {
            uint64_t key;
            uint64_t touched; // the frame it was last asked for, which is what eviction reads
            pyco::text::paragraph_t paragraph;
            bool live;
        };

        // **What outlives a frame**, heap-owned and reached through one pointer in the store -
        // because the store copies an entry's bytes and this owns arrays it cannot see. The
        // release hook frees every paragraph and then this block.
        //
        // Two things are in it and they are here for the same reason. The paragraph cache is the
        // bulk of it. The **merges** are the rest: `grid_hit` has to answer with a merge's anchor
        // and is public, so it is asked outside the frame that pulled them - and re-pulling would
        // call an app's callback again to answer a question about the frame that has already been
        // drawn. They are copied here once a frame instead, bounded by GRID_MAXIMUM_MERGES.
        struct _grid_kept_t
        {
            allocator_t *allocator;
            _grid_kept_entry_t *entries; // GRID_CACHE_ENTRIES, direct-mapped with a short probe
            uint64_t frame;
            uint32_t live;
            grid_merge_t *merges; // GRID_MAXIMUM_MERGES; what the last grid_view drew with
            uint32_t merge_count;
        };
        struct _grid_kept_handle_t // what actually lives in the state store
        {
            _grid_kept_t *block;
        };

        // The shell's own id: **the id the core gives the shell's element**, or every door that
        // takes one names nothing.
        uint64_t _grid_id_of(builder_t builder, const grid_t *grid);
        // Made once, by `grid_view` and nowhere else, on the grid's own allocator; every other
        // caller **finds** it or answers from nothing. Two creations in one frame is two blocks,
        // of which the store keeps the last and leaks the first.
        _grid_kept_t *_grid_kept_open(builder_t builder, uint64_t grid_id, allocator_t *allocator);
        _grid_kept_t *_grid_kept_find(builder_t builder, uint64_t grid_id);
        // The stored layout and the geometry rebuilt from it, with the panes' **live** offsets
        // folded in: what every public reader here answers from.
        bool _grid_reader_state(builder_t builder, grid_t *grid, _grid_layout_t *layout, _grid_geometry_t *geometry);
        // The paragraph for one cell, laid out on a miss into the cache's own allocator and never
        // into the frame arena - an entry made there would die with the frame that made it.
        const pyco::text::paragraph_t *_grid_cached_text(_grid_kept_t *cache, pyco::text::context_t text,
                                                         const pyco::text::text_style_t &style, string_t content,
                                                         const pyco::text::layout_options_t &layout,
                                                         uint32_t style_index);

        // ---- merges.cpp ----------------------------------------------------------------------
        // Pulled once per pane per frame for that pane's window, sorted by (row, column) so the
        // row pass walks them with a cursor rather than searching per cell - the editor's mark
        // rule, said again.
        struct _grid_merges_t
        {
            grid_merge_t *items;
            uint32_t count;
        };
        void _grid_pull_merges(builder_t builder, const grid_options_t &options, const grid_window_t &window, _grid_merges_t *out);
        // The merges the last `grid_view` drew with, for a door asked outside that frame.
        _grid_merges_t _grid_last_merges(builder_t builder, grid_t *grid);
        // The merge covering a cell, or null. `cursor` is carried across a row's columns so the
        // walk is linear in the merges rather than a search per cell.
        const grid_merge_t *_grid_merge_at(const _grid_merges_t &merges, uint32_t row, uint32_t column, uint32_t *cursor);
        // Every gesture's one answer about what a merge is: a cell inside one resolves to its
        // anchor, so pressing any part of a merge activates the same cell, a range extended over
        // part of one grows to cover it whole, and the arrows step it in a single move. Three
        // rules in one function, reached by all of them, so no two gestures can disagree.
        void _grid_merge_resolve(const _grid_merges_t &merges, uint32_t *row, uint32_t *column);
        // The same, for a caret that **moved**: a move that stayed inside a merge steps past it in
        // the direction it went, or resolving to the anchor would put the caret back where it
        // started and the arrow would silently do nothing.
        void _grid_merge_advance(const grid_t &grid, const _grid_merges_t &merges, uint32_t from_row, uint32_t from_column,
                                 uint32_t *row, uint32_t *column);

        struct _grid_frame_t
        {
            grid_t *grid;
            // **By value, and this is not a copy made for tidiness.** The pane callbacks run inside
            // the solve, which is `end`, long after `grid_view` has returned - so a caller writing
            // `grid_view(frame, &grid, {.rows = n, .cell = pull})` passes a temporary that dies at
            // the end of that statement, and a pointer to it would be read from freed stack on
            // every row of every pane. The editor's frame holds its options the same way.
            grid_options_t options;
            uint64_t id;
            float32_t scale;
            float32_t zoom;
            _grid_geometry_t geometry;
            bool gridlines, striped;
            _grid_tokens_t tokens;
            color_t text_color; // theme_t::text: what a style with no text paint falls back to
            // What a cell whose style index is 0 is drawn with. Null in the body - index 0 *is*
            // the theme's default there - and the header band's own treatment while the headers
            // are being drawn, which is the whole of why a header's label is centred and a cell's
            // is not. Set beside `text_color`, and for the same reason: a header is a cell drawn
            // with the band's defaults rather than a second kind of thing.
            const grid_style_t *default_style;
            pyco::text::face_t face; // the grid's own, which a style may replace per cell
            float32_t font_size;
            pyco::text::context_t text;
            _grid_kept_t *kept;
            float32_t padding;
            bool focused;
            grid_window_t window; // the union over the panes, seeded at the top and refined by the row pass
            bool window_known;
            _grid_merges_t merges; // this frame's, pulled once for that window
            // A press landed on a cell this frame. Only the edit session reads it, and only to
            // tell "the person pressed another cell" from "the keyboard wandered off elsewhere" -
            // which are the same commit as far as the caret is concerned and a different thing
            // for an app to be told.
            bool pressed_cell;
            // The header entry a gesture is holding, which the header pass declares wherever it
            // has scrolled to. An auto-scrolling drag along the headers moves the band under the
            // very item driving it, and the core sweeps `active` when an element stops being
            // declared - so without this the drag stops a second in, with the button still down.
            bool header_gesture;
            grid_axis_kind_t header_axis;
            uint32_t header_index;
            // The **pointer** changed the selection this frame, which is what says the reveal
            // below is not wanted: a pointer's own answer to "the selection has reached the edge"
            // is the auto-scroll, and it has already given it.
            bool pointer_selection;
            // **Where a fill or a move in flight would land**, drawn as an outline over the panes.
            // A gesture that changes a range and shows nothing until it is let go asks a person to
            // hold a rectangle in their head while they drag it, which is what a preview is for -
            // and it comes from the same function the release reports with, or the outline
            // promises a range the release does not take.
            bool preview;
            grid_range_t preview_range;
        };

        struct _grid_pane_context_t
        {
            _grid_frame_t *frame;
            uint32_t pane;
        };

        // The selection's bounding box in one pane's own points, given where that pane's bands are
        // scrolled to; false when it has no part of it. **One definition**, because the hit test
        // and the drawing both need it and a target the eye can see but the pointer cannot hit is
        // worse than no target at all - the rule `_bar_geometry` and `_code_fold_mark` already
        // follow. The arithmetic is float64 for the reason the border's is: a range may be a whole
        // column of a million-row sheet.
        bool _grid_selection_box(grid_t *grid, const _grid_band_t &row_band, const _grid_band_t &column_band, float32_t zoom,
                                 float64_t row_offset, float64_t column_offset, rectangle_t *out);
        // The fill handle's square, centred on the selection's bottom-right corner, in whatever
        // space that box was given in. The other half of the one definition above.
        rectangle_t _grid_fill_handle_box(const rectangle_t &selection);

        // One row of cells into that row's own buffer: the whole of the order this component draws
        // in, and the only place the gridlines can belong.
        void _grid_declare_row(_grid_frame_t *frame, builder_t builder, const viewport_t &viewport, uint32_t row,
                               uint32_t column_first, uint32_t column_last, float64_t row_origin, float64_t column_origin,
                               const _grid_merges_t &merges);

        // One cell's content against a rectangle, shared by the row pass and by a merge - which
        // draws the anchor's content against the *merged* rectangle rather than against one of its
        // rows, so vertical centring and spill are about the merge and not about a row of it.
        void _grid_draw_content(_grid_frame_t *frame, builder_t builder, render_buffer_t buffer, const grid_cell_t &cell,
                                rectangle_t clip, rectangle_t content, uint32_t row, uint32_t column, bool selected,
                                bool active);
        // The merges of one pane, each as its own absolute element over the rows.
        void _grid_declare_merges(_grid_frame_t *frame, builder_t builder, const viewport_t &viewport,
                                  const _grid_merges_t &merges, uint32_t row_first, uint32_t row_last,
                                  uint32_t column_first, uint32_t column_last, float64_t row_origin, float64_t column_origin);
        // What a band shows of its axis, given where it is scrolled to. Shared by the row pass and
        // by the headers, so a header cell and the column under it can never disagree about which
        // entries are on screen.
        // Where a band's content coordinates begin, in **sheet points**: a scrolling band after a
        // frozen one does not start at the axis's origin and neither does a trailing pinned band.
        // Shared rather than re-derived, because the editor places a cell from the same two
        // numbers the hit test turns a point back into a cell with, and the two disagreeing is an
        // editor that opens next to the cell it is editing.
        float64_t _band_origin(grid_axis_t *axis, const _grid_band_t &band);
        bool _band_window(grid_axis_t *axis, const _grid_band_t &band, float64_t offset, float32_t viewport, float32_t zoom,
                          uint32_t *first, uint32_t *last);

        // ---- input.cpp -----------------------------------------------------------------------
        // Which of the six gestures is in flight. Kept in the store under the grid's id, because a
        // caller persisting a `grid_t` through a settings record has no business storing which
        // border is being dragged.
        enum class _grid_drag_t : uint32_t
        {
            none = 0,
            select,      // a range dragged out in the body
            select_axis, // whole rows or whole columns dragged out along a header
            fill,        // the handle on the selection's bottom-right corner
            move,        // the selection's own border dragged elsewhere
            resize,      // a header's border
            reorder,     // a header dragged along its axis
        };

        // Which edge of a pane a drag has reached, per axis. A drag that has reached none of them
        // scrolls nothing, whatever it is over: **the edge is the trigger**, and the band inside
        // it is the steering afterwards rather than a second trigger of its own.
        enum class _grid_edge_t : uint32_t
        {
            none = 0,
            leading,  // the near side of the axis - the top of a row band, the left of a column one
            trailing, // and the far side
        };

        struct _grid_gesture_t
        {
            _grid_drag_t kind;
            grid_axis_kind_t axis;              // resize, reorder and select_axis: which axis it is on
            uint32_t index;                     // the entry being resized or reordered
            uint32_t run_begin, run_end;        // the selected run a resize moves together
            float32_t start_size;               // the size at the press: a drag is absolute travel from it
            uint32_t anchor_row, anchor_column; // where the drag began
            // **The pane the gesture began in**, and it is the gesture's for its whole length. A
            // drag that leaves every pane - off the bottom of the sheet, which is how a person
            // asks for the rows below - lands on no pane at all, and a hit test that answered
            // with an empty `grid_hit_t` there reported row 0 and column 0: the selection
            // collapsed to the rectangle between the press and the sheet's top-left corner, which
            // is the opposite of what the drag said. The point is clamped
            // into this pane instead, so the drag goes on selecting the last entry it can reach
            // while the auto-scroll brings the next one under it.
            uint32_t pane;
            // **Where the drag had got to, remembered while it runs.** On the frame `drag_ended`
            // is reported the core has already let the pointer go - `active` is cleared in the
            // release, before the results are filled - so `item_t::pointer` and `drag_total` are
            // both 0 there and `hovered` is the only thing still answering, which a drag that
            // ended off the edge of the sheet is not. So the two gestures that act at the end read
            // what the last dragging frame wrote: a fill and a move take these, and a reorder
            // takes `landed`. The tree's drag learned the same rule for `pointer`;
            // this is it for `drag_total`, and the grid had all three wrong.
            uint32_t at_row, at_column; // the cell the pointer was last over
            uint32_t landed;            // reorder: the entry the travel would put it at
            grid_range_t source;        // what a fill repeats, or what a move moves
            // **Which edge of the pane this drag has reached**, per axis and `none` until it
            // reaches one. Reaching an edge is the only thing that arms the auto-scroll, and the
            // band inside that edge is live only afterwards - see `_auto_scroll_travel`.
            _grid_edge_t armed_x, armed_y;
            // **How long it has been held at that edge or past it**, seconds, per axis. Reset by
            // coming back into the band, which is steering and never accelerates on its own.
            float32_t dwell_x, dwell_y;
        };

        // Where a fill drag would land: the source grown along the **dominant** axis to the entry
        // under the pointer, because a fill dragged down and a little to the right fills down
        // rather than into an L. False when the drag has not left the source. And where a move
        // would put its range: its own origin moved by what the *pointer* moved, never the cell
        // under the pointer - a range grabbed by its middle would jump its corner there.
        //
        // **One definition each**, used by the preview drawn while the drag runs and by the event
        // reported at its end: a preview that promises a different rectangle than the release takes
        // is worse than no preview at all - the rule `_bar_geometry` and `_code_fold_mark` follow.
        bool _grid_fill_target(const _grid_gesture_t &gesture, grid_range_t *out);
        bool _grid_move_target(const _grid_gesture_t &gesture, grid_range_t *out);

        // **The shell's pointer in the shell's own points** - what a pane's `area`, a band's
        // extent and every other number of the geometry is in. `item_t::pointer` is pixels in
        // the item's own space, as everything a frame answers is; said once, for the three
        // places that look for what is under the pointer: the press and the drag, the zoom, and
        // the wheel the panes declined.
        vector2_t _grid_shell_point(const item_t &shell);
        grid_hit_t _grid_hit_at(grid_t *grid, const _grid_geometry_t &geometry, const _grid_layout_t &layout,
                                const _grid_merges_t &merges, vector2_t point);
        bool _grid_scroll_band(builder_t builder, const _grid_geometry_t &geometry, _grid_layout_t *layout, bool rows_axis,
                               _grid_band_slot_t slot, float64_t delta); // whether the band moved
        void _grid_zoom_about(builder_t builder, grid_t *grid, const _grid_geometry_t &before, const _grid_geometry_t &after,
                              _grid_layout_t *layout, vector2_t point, float32_t from, float32_t to);
        bool _grid_acts(grid_command_t command, const grid_options_t &options, const grid_t &grid);
        void _grid_resize_run(const grid_t &grid, grid_axis_kind_t axis, uint32_t index, uint32_t *begin, uint32_t *end);
        void _grid_press_header(grid_t *grid, grid_axis_kind_t axis, uint32_t index, uint32_t held);
        // Is this entry's **own axis** selected whole - the question that tells a selected column
        // from a tall selection inside it. One definition, because the header draws itself from it
        // and the press decides what its drag means from it, and the two disagreeing is a header
        // that looks selected and reorders when it should extend.
        bool _grid_axis_selected(const grid_t &grid, grid_axis_kind_t axis, uint32_t index);
        // The anchor-relative extend of a **whole-axis** selection: `grid_extend`'s twin for a
        // drag along a header. It cannot be `grid_extend` itself - that builds the rectangle
        // between two cells, so extending a whole-column selection with it would cut the column
        // down to the one row the caret happens to be on, which is what a shift-press on a column
        // header once did.
        void _grid_extend_axis(grid_t *grid, grid_axis_kind_t axis, uint32_t index);
        // `owner_held` is set when the item a gesture in flight belongs to is still the active one:
        // what says the gesture is still alive, since a press that never became a drag has no
        // `drag_ended` to end it by.
        void _grid_header_input(builder_t builder, _grid_frame_t *frame, const item_t &shell, _grid_layout_t *layout,
                                _grid_gesture_t *gesture, grid_event_t *event, bool *owner_held);
        void _grid_input(builder_t builder, _grid_frame_t *frame, uint64_t grid_id, const item_t &shell,
                         _grid_layout_t *layout, grid_event_t *event);

        // ---- headers.cpp ---------------------------------------------------------------------
        // A header band's pane: the labels, and one item per header cell - a header is a control
        // (press to select the axis, drag to reorder, right-click for a menu, a resize strip on
        // its border), and those all need the core's cursor, focus and drag machinery.
        // The pane one axis's header for `index` is declared in, and the ids of the two elements
        // in it. Resolved rather than assumed: a frozen band and a scrolling one declare their
        // headers in different panes, and an id is the hash of *where* an element is declared.
        constexpr uint32_t _GRID_NO_PANE = 0xffffffffu;
        uint32_t _grid_header_pane(const _grid_geometry_t &geometry, grid_axis_kind_t axis, uint32_t index);
        uint64_t _grid_header_pane_id(const _grid_geometry_t &geometry, grid_axis_kind_t axis, uint32_t index);
        uint64_t _grid_header_cell_id(const _grid_geometry_t &geometry, grid_axis_kind_t axis, uint32_t index);
        uint64_t _grid_strip_id(const _grid_geometry_t &geometry, grid_axis_kind_t axis, uint32_t index);
        // ---- editing.cpp ---------------------------------------------------------------------
        // The editor is a **child of the shell inside a clipping wrapper the size of its pane**,
        // placed absolutely at the cell's position - never a child of the pane's row element.
        // Three reasons, and the third decides it: an editor whose text is wider than its column
        // spills over the cells beside it as it does in every spreadsheet, and a child of the row
        // would be clipped by it; the row pass declares only *visible* rows, so an editor
        // declared inside one stops being declared the moment the cell scrolls out of view and
        // its `while_declared` entry - the text, the carets, the undo - is swept, so a person who
        // scrolls away to look at something and comes back finds their half-typed formula gone;
        // and being the shell's child it is simply clipped when the cell is off screen, which is
        // what a person expects to see, while still being declared, so nothing is lost.
        //
        // The wrapper is why the shell alone is not enough: an absolute child of the shell is
        // clipped by the *shell*, so an editor whose row has scrolled up would be drawn over the
        // column headers - not a subtle defect, a text field sitting on the header band. One box
        // over the editing cell's pane with `overflow = clip` costs one element and is the only
        // thing that makes "clipped like a cell, alive like a session" both true.
        uint64_t _grid_editor_id(uint64_t grid_id, uint32_t row, uint32_t column);

        // The editor's own state, under that id, `while_declared` - so moving the session to
        // another cell releases it by the ordinary rule and no bookkeeping says when to. The text
        // is heap-owned through one pointer with a release hook, which is what the store asks of
        // a value that owns something it cannot see.
        struct _grid_edit_state_t
        {
            char *text;
            uint32_t capacity;
            allocator_t *allocator;
            uint32_t caret;     // where a double click landed, bytes; 0 = the end, which is what every other way in wants
            bool seeded;        // the buffer holds this session's opening value
            bool took_keyboard; // focus has been asked for once; asking every frame would claim the keyboard back from whatever took it
        };

        // Declares the wrapper and the editor inside it, and answers with what ended the session.
        // Runs after the panes so that it is drawn over them, and before the keyboard is read so
        // that a chord the editor handed back is acted on in the frame it arrived.
        void _grid_declare_editor(_grid_frame_t *frame, builder_t builder, const item_t &shell, const _grid_layout_t &layout,
                                  const grid_navigation_t &navigation, grid_event_t *event);

        // Where the session goes when an edit commits, which is the half of the rule that is not
        // about text at all: Enter walks down and Tab walks right, and both walk **inside the
        // selection** when there is more than one cell in it - which is what makes filling a
        // selected block by typing work, and is the one thing people notice is missing.
        void _grid_after_commit(grid_t *grid, grid_commit_t how, const grid_navigation_t &navigation, const _grid_merges_t &merges);

        void _grid_declare_headers(_grid_frame_t *frame, builder_t builder, uint32_t pane, const viewport_t &viewport);
    } // namespace ui
} // namespace pyco
