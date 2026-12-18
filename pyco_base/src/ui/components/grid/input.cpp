// pyco_base/src/ui/components/grid/input.cpp - a pointer into a cell, a drag into
// one of six gestures, and the line between what the grid owns and what it reports.
//
// The rule the whole file is written to:
//
// > **The grid reports the gesture and offers the default policy as a callable function. It never
// > silently applies a policy the app might disagree with.**
//
// It *owns* selection, geometry and the caret, because those are its own state and nobody else can
// answer them. It *reports* anything whose meaning is the data's - a fill, a move, a clear, a
// paste, an autofit over more rows than are on screen - and ships the obvious answer as a function
// the app may call, replace or ignore. That is what keeps this component usable by a consumer
// whose cells are immutable log lines, and it is what makes an Excel alternative able to disagree
// with Excel.
//
// **What is an item and what is not**, which is the decision the rest follows from. The shell is
// one item and it takes the cell presses and the selection drag, so a drag that leaves the body
// and crosses into the frozen column is still one gesture. The header cells and the resize strips
// are items of their own, because each has its own cursor and its own drag and because
// `item_t::pointer` is written **only while the item is hot** - so a part that is hot has to report
// itself rather than be asked for by geometry. Everything the shell answers for itself gets its
// cursor from `ui::set_cursor`, which overrides by being called: one item cannot carry a cursor per
// zone, and the shell is one item over the whole sheet.
//
// The resize strips live on the **header** borders and nowhere else, which is where every
// spreadsheet puts them: a drag on a border between two body cells is a selection, not a resize.

#include "internal.h"

namespace pyco
{
    namespace ui
    {
        // ---- the hit ---------------------------------------------------------------------

        // The selection's bounding box in screen points, inside one pane - what the fill handle and
        // the selection edge are placed and tested against. False when the selection has nothing in
        // this pane.
        // The selection's bounding box in the shell's own points: the shared arithmetic plus this
        // pane's own corner, so the hit test and the drawing cannot disagree about where the
        // border - and the fill handle on it - actually is.
        static bool _selection_box(grid_t *grid, const _grid_geometry_t &geometry, const _grid_layout_t &layout,
                                   uint32_t pane, rectangle_t *out)
        {
            const _grid_pane_t &current = geometry.panes.panes[pane];
            const _grid_band_t &down = geometry.rows.bands[current.row_band];
            const _grid_band_t &across = geometry.columns.bands[current.column_band];
            if (!_grid_selection_box(grid, down, across, geometry.zoom, layout.row_offsets[(uint32_t)down.slot],
                                     layout.column_offsets[(uint32_t)across.slot], out))
            {
                return false;
            }
            out->x += current.area.x;
            out->y += current.area.y;
            return true;
        }

        // Which entry a point on one axis falls in, and how close it is to the border after it.
        // The band's own origin and offset are folded in here so that a frozen band and a
        // scrolling one are the same arithmetic.
        static bool _entry_at(grid_axis_t *axis, const _grid_band_t &band, float64_t offset, float32_t zoom, float32_t at,
                              uint32_t *index, float32_t *into, bool *past_end)
        {
            float64_t origin = band.end > band.begin ? grid_axis_position(axis, band.begin) : 0.0;
            float64_t sheet = origin + ((float64_t)at + offset) / (float64_t)zoom;
            if (sheet < 0.0)
            {
                sheet = 0.0;
            }
            uint32_t found = grid_axis_at(axis, sheet);
            *past_end = found >= axis->count;
            if (*past_end)
            {
                // A drag still extends to the last entry, so the answer is that entry and the
                // flag says the pointer is beyond it - a sentinel index would make "past the end"
                // and "the last row" the same thing, and a drag off the bottom would select
                // nothing instead of everything down to it.
                *index = axis->count ? axis->count - 1 : 0;
                *into = 0.0f;
                return axis->count != 0;
            }
            if (found < band.begin || found >= band.end)
            {
                return false;
            }
            *index = found;
            *into = (float32_t)((sheet - grid_axis_position(axis, found)) * (float64_t)zoom);
            return true;
        }

        // The shell's pointer in the shell's own points (internal.h). The wheel the panes declined
        // once compared the pixels as they came:
        // at a scale of 1 the two units are one number, which was every case that rolled a wheel
        // past a grid's bar, and at 2 it looked for its pane at twice the pointer's distance from
        // the shell's corner - in the far half of the sheet it found none, and the wheel did
        // nothing at all. The charts' lesson, in a line nobody had a picture of: a unit mistake
        // is caught only by a check at a scale that is not 1. **By the scale the shell was solved
        // at**: the pointer is last frame's pixels, and this frame's scale is
        // another number while a zoom moves.
        vector2_t _grid_shell_point(const item_t &shell) { return {shell.pointer.x / shell.scale, shell.pointer.y / shell.scale}; }

        // The geometric core, shared by the public `grid_hit` - which rebuilds the layout and the
        // geometry for a caller who has only the grid - and by the frame's own pointer handling,
        // which already holds both. One arithmetic, so the two can never disagree about what is
        // under a point.
        grid_hit_t _grid_hit_at(grid_t *grid, const _grid_geometry_t &geometry, const _grid_layout_t &layout,
                                const _grid_merges_t &merges, vector2_t point)
        {
            grid_hit_t hit = {};
            if (!grid)
            {
                return hit;
            }
            for (uint32_t pane = 0; pane < geometry.panes.count; pane++)
            {
                const _grid_pane_t &current = geometry.panes.panes[pane];
                if (point.x < current.area.x || point.x >= current.area.x + current.area.width || point.y < current.area.y ||
                    point.y >= current.area.y + current.area.height)
                {
                    continue;
                }
                const _grid_band_t &down = geometry.rows.bands[current.row_band];
                const _grid_band_t &across = geometry.columns.bands[current.column_band];
                bool column_header = down.kind == _grid_band_kind_t::header;
                bool row_header = across.kind == _grid_band_kind_t::header;
                hit.pane = pane;

                vector2_t local = {point.x - current.area.x, point.y - current.area.y};
                if (column_header && row_header)
                {
                    hit.part = grid_part_t::corner;
                    hit.local = local;
                    return hit;
                }

                float32_t into_row = 0.0f, into_column = 0.0f;
                bool row_past = false, column_past = false;
                bool have_row = column_header ? false
                                              : _entry_at(&grid->rows, down, layout.row_offsets[(uint32_t)down.slot],
                                                          geometry.zoom, local.y, &hit.row, &into_row, &row_past);
                bool have_column = row_header ? false
                                              : _entry_at(&grid->columns, across,
                                                          layout.column_offsets[(uint32_t)across.slot], geometry.zoom,
                                                          local.x, &hit.column, &into_column, &column_past);
                hit.past_end = row_past || column_past;
                hit.local = {into_column, into_row};

                if (column_header)
                {
                    if (!have_column)
                    {
                        hit.part = grid_part_t::outside;
                        return hit;
                    }
                    // The border **after** an entry, and the one before it: a person aims at the
                    // line, not at the column to one side of it, so both sides of it resize.
                    float32_t width = grid_axis_size(grid->columns, hit.column) * geometry.zoom;
                    hit.part = grid_part_t::column_header;
                    if (width - into_column <= GRID_BORDER_GRAB)
                    {
                        hit.part = grid_part_t::column_border;
                    }
                    else if (into_column <= GRID_BORDER_GRAB && hit.column > across.begin)
                    {
                        // The border before it belongs to the entry before it - the **visible**
                        // one, since a hidden entry has no border to grab. `grid_axis_next_visible`
                        // answers `count` when every entry before this one is hidden, which is not
                        // an entry at all: taken as one it made a resize write an override past the
                        // end of the axis. With nothing before it
                        // this is the leading edge of the band and there is no border here.
                        uint32_t before = grid_axis_next_visible(grid->columns, hit.column, -1);
                        if (before < grid->columns.count && before >= across.begin)
                        {
                            hit.part = grid_part_t::column_border;
                            hit.column = before;
                        }
                    }
                    return hit;
                }
                if (row_header)
                {
                    if (!have_row)
                    {
                        hit.part = grid_part_t::outside;
                        return hit;
                    }
                    float32_t height = grid_axis_size(grid->rows, hit.row) * geometry.zoom;
                    hit.part = grid_part_t::row_header;
                    if (height - into_row <= GRID_BORDER_GRAB)
                    {
                        hit.part = grid_part_t::row_border;
                    }
                    else if (into_row <= GRID_BORDER_GRAB && hit.row > down.begin)
                    {
                        uint32_t before = grid_axis_next_visible(grid->rows, hit.row, -1);
                        if (before < grid->rows.count && before >= down.begin)
                        {
                            hit.part = grid_part_t::row_border;
                            hit.row = before;
                        }
                    }
                    return hit;
                }
                if (!have_row || !have_column)
                {
                    hit.part = grid_part_t::outside;
                    return hit;
                }

                // **The handle first, then the edge, then the cell.** The fill handle sits on the
                // selection's own bottom-right corner, which is also part of `selection_edge`, and
                // a press there fills rather than moves - the handle is seven points square and
                // the edge is the whole border, so the smaller wins and the rule is tested at the
                // exact corner.
                rectangle_t selection = {};
                if (_selection_box(grid, geometry, layout, pane, &selection))
                {
                    // The same square the drawing puts there, from the one function that says
                    // where it is - a target the eye can see and the pointer cannot hit is worse
                    // than no target.
                    rectangle_t corner = _grid_fill_handle_box(selection);
                    if (point.x >= corner.x && point.x < corner.x + corner.width && point.y >= corner.y &&
                        point.y < corner.y + corner.height)
                    {
                        hit.part = grid_part_t::fill_handle;
                        return hit;
                    }
                    bool inside = point.x >= selection.x - GRID_EDGE_GRAB &&
                                  point.x < selection.x + selection.width + GRID_EDGE_GRAB &&
                                  point.y >= selection.y - GRID_EDGE_GRAB &&
                                  point.y < selection.y + selection.height + GRID_EDGE_GRAB;
                    bool interior = point.x >= selection.x + GRID_EDGE_GRAB &&
                                    point.x < selection.x + selection.width - GRID_EDGE_GRAB &&
                                    point.y >= selection.y + GRID_EDGE_GRAB &&
                                    point.y < selection.y + selection.height - GRID_EDGE_GRAB;
                    if (inside && !interior)
                    {
                        hit.part = grid_part_t::selection_edge;
                        return hit;
                    }
                }
                hit.part = grid_part_t::cell;
                // A cell inside a merge answers with the merge's **anchor**, so that every gesture
                // gets the same answer about what a merge is without asking a second question.
                _grid_merge_resolve(merges, &hit.row, &hit.column);
                return hit;
            }
            return hit;
        }

        grid_hit_t grid_hit(builder_t builder, grid_t *grid, vector2_t point)
        {
            _grid_layout_t layout = {};
            _grid_geometry_t geometry = {};
            if (!grid || !_grid_reader_state(builder, grid, &layout, &geometry))
            {
                return {};
            }
            return _grid_hit_at(grid, geometry, layout, _grid_last_merges(builder, grid), point);
        }

        // One band's offset moved by `delta` screen points, clamped and written to every pane over
        // it - the same write the reconcile and the reveal make, so auto-scroll, a wheel notch and
        // a zoom all reach the band by one road. Answers whether it moved: at its end it does not.
        bool _grid_scroll_band(builder_t builder, const _grid_geometry_t &geometry, _grid_layout_t *layout, bool rows_axis,
                               _grid_band_slot_t slot, float64_t delta)
        {
            if (delta == 0.0)
            {
                return false;
            }
            const _grid_bands_t &bands = rows_axis ? geometry.rows : geometry.columns;
            float64_t *stored = rows_axis ? layout->row_offsets : layout->column_offsets;
            for (uint32_t band = 0; band < bands.count; band++)
            {
                if (bands.bands[band].slot != slot || !bands.bands[band].scrolls)
                {
                    continue;
                }
                float64_t limit = bands.bands[band].content * (float64_t)geometry.zoom - (float64_t)bands.bands[band].extent;
                if (limit < 0.0)
                {
                    limit = 0.0;
                }
                float64_t value = stored[(uint32_t)slot] + delta;
                value = value < 0.0 ? 0.0 : (value > limit ? limit : value);
                if (value == stored[(uint32_t)slot])
                {
                    return false;
                }
                stored[(uint32_t)slot] = value;
                for (uint32_t pane = 0; pane < geometry.panes.count; pane++)
                {
                    uint32_t on_axis = rows_axis ? geometry.panes.panes[pane].row_band : geometry.panes.panes[pane].column_band;
                    if (on_axis != band)
                    {
                        continue;
                    }
                    scroll_offset_t offset = scroll_offset(builder, geometry.pane_ids[pane]);
                    if (rows_axis)
                    {
                        offset.y = value;
                    }
                    else
                    {
                        offset.x = value;
                    }
                    set_scroll_offset(builder, geometry.pane_ids[pane], offset);
                }
                return true;
            }
            return false;
        }

        // **The point under the pointer does not move**, which is the only honest specification of
        // a zoom and the one the charts already state for theirs. The sheet position under the
        // pointer is read off the geometry the person is looking at - `before`, at the old zoom -
        // and the band's offset is then set so that the same sheet position lands under the same
        // screen point in `after`, the geometry the frame will draw.
        //
        // **Two geometries and not one**, because the pane's own rectangle is not the same at both
        // zooms: the header bands scale, the frozen bands scale, so the corner the local point is
        // measured from has moved and a shift worked out entirely against the old rectangle is
        // wrong by exactly that travel. It is the header that makes it visible - a sheet with a
        // tall column header slid by that much per notch, in the one direction the arithmetic
        // claimed nothing would move.
        //
        // The pane is found by **slot** in the new list rather than by index: a zoom can move a
        // frozen band's cap, so the two lists need not have the same bands in them at all.
        void _grid_zoom_about(builder_t builder, grid_t *grid, const _grid_geometry_t &before, const _grid_geometry_t &after,
                              _grid_layout_t *layout, vector2_t point, float32_t from, float32_t to)
        {
            PYCO_UNUSED(grid);
            if (from <= 0.0f || to <= 0.0f || from == to)
            {
                return;
            }
            for (uint32_t pane = 0; pane < before.panes.count; pane++)
            {
                const _grid_pane_t &current = before.panes.panes[pane];
                if (point.x < current.area.x || point.x >= current.area.x + current.area.width || point.y < current.area.y ||
                    point.y >= current.area.y + current.area.height)
                {
                    continue;
                }
                const _grid_band_t &down = before.rows.bands[current.row_band];
                const _grid_band_t &across = before.columns.bands[current.column_band];
                vector2_t local = {point.x - current.area.x, point.y - current.area.y};
                // Where that screen point stands in the sheet, in sheet points: the one quantity
                // the two zooms agree about, and the whole of what is carried across the rebuild.
                float64_t sheet_x = (layout->column_offsets[(uint32_t)across.slot] + (float64_t)local.x) / (float64_t)from;
                float64_t sheet_y = (layout->row_offsets[(uint32_t)down.slot] + (float64_t)local.y) / (float64_t)from;

                // ...and where the same screen point stands in the pane that now carries those
                // bands. A pane that is gone - a freeze the new zoom had no room for - leaves its
                // axis alone rather than guessing at a rectangle.
                for (uint32_t index = 0; index < after.panes.count; index++)
                {
                    const _grid_pane_t &placed = after.panes.panes[index];
                    const _grid_band_t &row_band = after.rows.bands[placed.row_band];
                    const _grid_band_t &column_band = after.columns.bands[placed.column_band];
                    if (row_band.slot != down.slot || column_band.slot != across.slot)
                    {
                        continue;
                    }
                    vector2_t moved = {point.x - placed.area.x, point.y - placed.area.y};
                    if (row_band.scrolls)
                    {
                        float64_t wanted = sheet_y * (float64_t)to - (float64_t)moved.y;
                        _grid_scroll_band(builder, after, layout, true, row_band.slot,
                                          wanted - layout->row_offsets[(uint32_t)row_band.slot]);
                    }
                    if (column_band.scrolls)
                    {
                        float64_t wanted = sheet_x * (float64_t)to - (float64_t)moved.x;
                        _grid_scroll_band(builder, after, layout, false, column_band.slot,
                                          wanted - layout->column_offsets[(uint32_t)column_band.slot]);
                    }
                    break;
                }
                return;
            }
        }

        // **What the grid declares a chord for**, which is exactly what it will act on: a
        // declared chord is *consumed*, so binding one the grid does nothing with takes it from
        // whatever is outside - a dialog, a panel, the app's own Command+S. The editor's
        // `_code_acts` is the same shape and exists for the same reason.
        bool _grid_acts(grid_command_t command, const grid_options_t &options, const grid_t &grid)
        {
            switch (command)
            {
            case grid_command_t::none:
                return false;
            case grid_command_t::begin_edit:
            case grid_command_t::replace_edit:
                return !options.read_only;
            case grid_command_t::cancel:
                // **Only while there is something to cancel**, which is the rule a field's Escape
                // already follows: a grid inside a dialog must let Escape through to close it, and
                // a declared chord is a consumed one. One frame behind like every other item
                // option, which is why a test feeds a settling frame between the two.
                return grid._editing;
            case grid_command_t::clear:
                return !options.read_only;
            case grid_command_t::cut:
            case grid_command_t::paste:
                return !options.read_only;
            default:
                return true; // every move, the selections, the clipboard's read half, the menu
            }
        }

        // ---- the gesture in flight -----------------------------------------------------------

        static state_kind_t _grid_gesture_kind(context_t context)
        {
            return register_state(context, "ui.grid.gesture", sizeof(_grid_gesture_t), alignof(_grid_gesture_t),
                                  state_lifetime_t::while_declared);
        }

        // The selection's range, resolved, for a gesture that acts on "what is selected".
        static grid_range_t _selection_or_active(const grid_t &grid)
        {
            if (!grid.selection.length)
            {
                return {grid.active_row, grid.active_row + 1, grid.active_column, grid.active_column + 1};
            }
            return grid_selection_bounds(grid);
        }

        // One axis of a fill. The handle sits on the range's **far** corner, so that corner is what
        // follows the pointer: past the end it grows and inside the range it **shrinks**, which are
        // the same expression and not two cases. A shrink can never empty the range, which is what
        // makes "drag it back onto itself" a way to clear a run rather than a way to lose the
        // selection.
        //
        // **Measured as travel from where the press landed, never from the pointer's cell alone**,
        // which is the move's rule and is load-bearing here for a reason of the handle's own: the
        // square is *centred* on the corner, so half of it is already in the next entry - and read
        // absolutely, a press that has not moved a pixel would grow the range by one on both axes
        // before the drag began. The travel form cancels it: wherever inside the handle the press
        // landed, no movement is no change, and the same gesture gives the same answer.
        static void _fill_axis(uint32_t begin, uint32_t end, uint32_t at, uint32_t anchor, uint32_t *out_begin,
                               uint32_t *out_end)
        {
            int64_t far_edge = (int64_t)end + ((int64_t)at - (int64_t)anchor);
            if (far_edge > (int64_t)begin)
            {
                *out_begin = begin;
                *out_end = (uint32_t)far_edge;
                return;
            }
            // Dragged back past the near edge, so the far edge has collapsed through it and the
            // *near* edge is what moves instead: the range keeps its first entry and grows the
            // other way, which is how one handle fills upwards and leftwards as well.
            *out_begin = far_edge < 0 ? 0 : (uint32_t)far_edge;
            *out_end = begin + 1;
        }

        bool _grid_fill_target(const _grid_gesture_t &gesture, grid_range_t *out)
        {
            if (!out)
            {
                return false;
            }
            // **Both axes, independently.** It was constrained to the dominant one - a drag down
            // and a little to the right filled down and not into an L - and that guard was right
            // while the target was invisible until the button came up. It is not any more: the
            // preview draws the rectangle live, so a drag that has wandered a column is a thing a
            // person can see and correct before letting go, and the guard costs the gesture every
            // diagonal fill it could have done. The selection drag beside it has never constrained
            // anything and nobody has ever wanted it to.
            grid_range_t target = {};
            _fill_axis(gesture.source.row_begin, gesture.source.row_end, gesture.at_row, gesture.anchor_row,
                       &target.row_begin, &target.row_end);
            _fill_axis(gesture.source.column_begin, gesture.source.column_end, gesture.at_column, gesture.anchor_column,
                       &target.column_begin, &target.column_end);
            if (target.row_begin == gesture.source.row_begin && target.row_end == gesture.source.row_end &&
                target.column_begin == gesture.source.column_begin && target.column_end == gesture.source.column_end)
            {
                return false; // still exactly what it started from: there is nothing to do
            }
            *out = target;
            return true;
        }

        bool _grid_move_target(const _grid_gesture_t &gesture, grid_range_t *out)
        {
            if (!out || (gesture.at_row == gesture.anchor_row && gesture.at_column == gesture.anchor_column))
            {
                return false;
            }
            int32_t row_delta = (int32_t)gesture.at_row - (int32_t)gesture.anchor_row;
            int32_t column_delta = (int32_t)gesture.at_column - (int32_t)gesture.anchor_column;
            int64_t to_row = (int64_t)gesture.source.row_begin + row_delta;
            int64_t to_column = (int64_t)gesture.source.column_begin + column_delta;
            uint32_t row = (uint32_t)(to_row > 0 ? to_row : 0);
            uint32_t column = (uint32_t)(to_column > 0 ? to_column : 0);
            *out = {row, row + (gesture.source.row_end - gesture.source.row_begin), column,
                    column + (gesture.source.column_end - gesture.source.column_begin)};
            return true;
        }

        // Is this entry inside a run the selection covers whole? **A resize over a selected run
        // resizes the run**: dragging the border of one of five selected columns sets all five,
        // which is what every spreadsheet does and what makes "make these the same width" a
        // gesture rather than a menu item.
        void _grid_resize_run(const grid_t &grid, grid_axis_kind_t axis, uint32_t index, uint32_t *begin, uint32_t *end)
        {
            *begin = index;
            *end = index + 1;
            uint32_t whole_begin = 0, whole_end = 0;
            bool whole = axis == grid_axis_kind_t::columns ? grid_selection_is_columns(grid, &whole_begin, &whole_end)
                                                           : grid_selection_is_rows(grid, &whole_begin, &whole_end);
            if (whole && index >= whole_begin && index < whole_end)
            {
                *begin = whole_begin;
                *end = whole_end;
            }
        }

        // What a press on a cell does to the selection, which is the selection's table reached from the
        // pointer: plain replaces, Ctrl adds a range, Shift extends the current one from the
        // anchor - and the anchor does not move on a Shift press, which is the rule that makes a
        // run of shift-clicks grow and shrink one selection rather than make several.
        static void _press_cell(grid_t *grid, uint32_t row, uint32_t column, uint32_t held)
        {
            if (held & application::MODIFIER_SHIFT)
            {
                grid_extend(grid, row, column);
                return;
            }
            if (held & (application::MODIFIER_CONTROL | application::MODIFIER_SUPER))
            {
                grid_set_active(grid, row, column);
                grid_add_range(grid, {row, row + 1, column, column + 1});
                return;
            }
            grid_set_active(grid, row, column);
            grid_select(grid, {row, row + 1, column, column + 1});
        }

        void _grid_press_header(grid_t *grid, grid_axis_kind_t axis, uint32_t index, uint32_t held)
        {
            grid_range_t range = axis == grid_axis_kind_t::columns ? grid_range_t{0, GRID_ALL, index, index + 1}
                                                                   : grid_range_t{index, index + 1, 0, GRID_ALL};
            if (held & application::MODIFIER_SHIFT)
            {
                // **Along the axis, and whole**: shift-pressing a third column header selects the
                // three columns and not the three cells of the row the caret is in, which is what
                // `grid_extend` answers here and is what this once did.
                _grid_extend_axis(grid, axis, index);
                return;
            }
            if (axis == grid_axis_kind_t::columns)
            {
                grid_set_active(grid, 0, index);
            }
            else
            {
                grid_set_active(grid, index, 0);
            }
            if (held & (application::MODIFIER_CONTROL | application::MODIFIER_SUPER))
            {
                grid_add_range(grid, range);
                return;
            }
            grid_select(grid, range);
        }

        // Is this point inside any pane at all? What tells "the drag crossed a band seam" - an
        // ordinary thing, and the reason the shell owns the gesture rather than the pane - from
        // "the drag has left the sheet", which is the one the arithmetic below is for.
        static bool _in_any_pane(const _grid_geometry_t &geometry, vector2_t point)
        {
            for (uint32_t pane = 0; pane < geometry.panes.count; pane++)
            {
                const rectangle_t &area = geometry.panes.panes[pane].area;
                if (point.x >= area.x && point.x < area.x + area.width && point.y >= area.y &&
                    point.y < area.y + area.height)
                {
                    return true;
                }
            }
            return false;
        }

        // **A drag that has left every pane still acts on the pane it began in**, at the nearest
        // point inside it. Dragging off the bottom edge is how a person asks for the rows below,
        // and the hit test answers about a *point*: outside every pane there is no cell under it,
        // so an empty `grid_hit_t` came back and the selection was extended to row 0 and column 0
        // - the rectangle between the press and the sheet's corner, which is the opposite of the
        // direction the drag went. Clamped, the drag goes on covering the
        // last entry it can reach while the auto-scroll brings the next one under it, which is
        // what the two of them together are.
        //
        // Only when the point is outside **every** pane: a drag that crosses from the body into a
        // frozen band is one gesture over two panes and must be answered by the pane it is over,
        // which is the whole reason the shell holds the gesture rather than a pane.
        static vector2_t _drag_point(const _grid_geometry_t &geometry, uint32_t pane, vector2_t point)
        {
            if (pane >= geometry.panes.count || _in_any_pane(geometry, point))
            {
                return point;
            }
            const rectangle_t &area = geometry.panes.panes[pane].area;
            // Half a point inside the far edge, which is inside the last entry the pane shows
            // whatever that entry's size is - the axis maps' smallest is GRID_MINIMUM_SIZE. A pane
            // narrower than that is degenerate and answers with its own corner rather than with a
            // clamp whose ends have crossed over.
            float32_t inside = 0.5f;
            float32_t right = area.width > inside ? area.x + area.width - inside : area.x;
            float32_t bottom = area.height > inside ? area.y + area.height - inside : area.y;
            vector2_t clamped = point;
            clamped.x = clamp(point.x, area.x, right);
            clamped.y = clamp(point.y, area.y, bottom);
            return clamped;
        }

        // One axis of the auto-scroll: the screen points to move this frame for a pointer at `at`,
        // against a pane running from `origin` for `extent` points, where one entry of that axis is
        // `entry` points at the current zoom. Signed - negative towards the sheet's start. `armed`
        // is which edge this drag has reached, carried on the gesture and decided here.
        //
        // Three things are decided here and each is the whole of one complaint about an earlier cut.
        //
        // **The rate is in entries a second, ramped by distance.** It was the pointer's travel past
        // the edge applied once a *frame*, which is two mistakes at once: a drag held a hundred
        // points out moved six thousand points a second, far past anything a person can stop on,
        // and the same gesture went twice as fast on a 120 Hz display as on a 60 Hz one. Entries
        // rather than points because a person watching a selection grow is counting rows, so a
        // sheet of tall rows and one of short rows have to run at the same speed; and the ramps are
        // *squared*, so most of the travel is fine control - "start slowly" is a statement about how
        // much of the travel is slow, not only about where it begins.
        //
        // **Reaching the pane's edge is what arms it, and nothing else is.** A maximized window has
        // nowhere past its own edge for a pointer to go, so the band inside that edge has to stand
        // in for the room outside - but a band that is live from the start is a band that scrolls a
        // drag which only wanted the cell standing at the edge, and "take the column one to the
        // left" becomes a sideways scroll nobody asked for. So the band is the **steering** and the
        // edge is the **trigger**: until the drag has reached the edge - within a tolerance, since a
        // hand cannot hold a pointer on a window's last row of pixels - the band does nothing at
        // all. It lets go again at its own inner boundary, which is the slowest point, so stopping
        // is continuous and not a cliff.
        //
        // **Once armed the band is the room outside, folded in**, and that decides which way round
        // it runs: its inner boundary stands for the pane's edge, the pane's edge for the outside,
        // and the real outside carries on from there. So the speed rises the whole way from that
        // boundary out - `GRID_AUTO_SCROLL_SLOWEST` at it, `GRID_AUTO_SCROLL_EDGE` at the pane's
        // own edge, `GRID_AUTO_SCROLL_FASTEST` at `GRID_AUTO_SCROLL_REACH` beyond - which is one
        // rising curve over one coordinate, with the two segments sharing their rate where they
        // meet. A drag that cannot leave the window reaches the edge rate and steers below it; one
        // that can carries straight on past.
        //
        // **At the edge and past it, the time held there is a second way of asking for more** - a
        // drag against the far end of a long sheet is a person who wants a thousand rows and has
        // run out of room to say so with, and holding still is all they have left. Each of the two
        // gives a rate and the larger wins, so distance is simply how to get there at once where
        // there is room for it. They part company at the top, and for a reason: **the room outside
        // a window is finite and a sheet's rows are not.** Distance can ask for no more than
        // `GRID_AUTO_SCROLL_FASTEST`, because `GRID_AUTO_SCROLL_REACH` points is all there is to
        // say it with; the clock has no such ceiling, so past `GRID_AUTO_SCROLL_DWELL` it climbs a
        // second stage of its own to `GRID_AUTO_SCROLL_SPRINT` - a million-row sheet crossed by
        // holding still, which is the only gesture that could ever have asked for it.
        //
        // **The band never accelerates**, and being in it resets the clock. That is the whole of
        // why the two are separate: the band is *steering*, and a speed that climbed while a person
        // was holding a rate deliberately would be the same runaway the travel-per-frame form was,
        // with a slower fuse - and it is also the brake, since pulling back into the band is what
        // puts a sprint away.
        static float64_t _auto_scroll_travel(float32_t at, float32_t origin, float32_t extent, float32_t entry,
                                             float32_t seconds, _grid_edge_t *armed, float32_t *dwell)
        {
            if (extent <= 0.0f || entry <= 0.0f)
            {
                *armed = _grid_edge_t::none;
                *dwell = 0.0f;
                return 0.0;
            }
            float32_t band = extent * GRID_AUTO_SCROLL_MARGIN;
            float32_t cells = entry * GRID_AUTO_SCROLL_CELLS;
            if (cells < band)
            {
                band = cells;
            }
            float32_t leading = origin;
            float32_t trailing = origin + extent;
            _grid_edge_t was = *armed;

            // The trigger, then the release. Reaching an edge arms that side however the pointer
            // got there; coming back inside the band's own inner boundary lets go.
            if (at <= leading + GRID_AUTO_SCROLL_TOLERANCE)
            {
                *armed = _grid_edge_t::leading;
            }
            else if (at >= trailing - GRID_AUTO_SCROLL_TOLERANCE)
            {
                *armed = _grid_edge_t::trailing;
            }
            else if ((*armed == _grid_edge_t::leading && at > leading + band) ||
                     (*armed == _grid_edge_t::trailing && at < trailing - band))
            {
                *armed = _grid_edge_t::none;
            }
            if (*armed == _grid_edge_t::none || band <= 0.0f)
            {
                *dwell = 0.0f;
                return 0.0;
            }
            // **The frame an edge arms in travels nothing, and counts no seconds held**:
            // `seconds` is the time that passed *before* this frame, when nothing was
            // armed - a clock that begins in a frame begins at nothing, the core's rule for its
            // own edge scroll, met here by a component's clock of the same shape. It took the whole
            // of that frame's delta, which after a rest is the clamp: a tenth of a second of travel
            // in the frame the pointer only arrived.
            if (was != *armed)
            {
                *dwell = 0.0f;
                return 0.0;
            }

            // How far the pointer stands from the band's inner boundary, measured outward: the one
            // coordinate the whole curve is a function of, and the only one in which "further out"
            // means the same thing on both sides of the pane's edge.
            bool leading_side = *armed == _grid_edge_t::leading;
            float32_t out = leading_side ? (leading + band) - at : at - (trailing - band);
            if (out <= 0.0f)
            {
                *dwell = 0.0f;
                return 0.0;
            }
            float32_t rate = GRID_AUTO_SCROLL_EDGE;
            if (out < band)
            {
                // Inside the pane: the band is being steered, so the clock does not run.
                *dwell = 0.0f;
                float32_t fraction = out / band;
                rate = GRID_AUTO_SCROLL_SLOWEST + (GRID_AUTO_SCROLL_EDGE - GRID_AUTO_SCROLL_SLOWEST) * fraction * fraction;
            }
            else
            {
                *dwell += seconds;
                // What the distance is asking for, which tops out at FASTEST: REACH points is the
                // whole of what a pointer outside a window has to say it with.
                float32_t beyond = out - band;
                float32_t by_distance = beyond < GRID_AUTO_SCROLL_REACH ? beyond / GRID_AUTO_SCROLL_REACH : 1.0f;
                float32_t from_distance =
                    GRID_AUTO_SCROLL_EDGE + (GRID_AUTO_SCROLL_FASTEST - GRID_AUTO_SCROLL_EDGE) * by_distance * by_distance;
                // ...and what the clock is, which does not top out there: the second stage is the
                // one a sheet of a million rows needs and that no distance could have asked for.
                float32_t from_dwell = GRID_AUTO_SCROLL_FASTEST;
                if (*dwell < GRID_AUTO_SCROLL_DWELL)
                {
                    float32_t fraction = *dwell / GRID_AUTO_SCROLL_DWELL;
                    from_dwell =
                        GRID_AUTO_SCROLL_EDGE + (GRID_AUTO_SCROLL_FASTEST - GRID_AUTO_SCROLL_EDGE) * fraction * fraction;
                }
                else if (GRID_AUTO_SCROLL_SPRINT_DWELL > GRID_AUTO_SCROLL_DWELL)
                {
                    float32_t span = GRID_AUTO_SCROLL_SPRINT_DWELL - GRID_AUTO_SCROLL_DWELL;
                    float32_t held = *dwell - GRID_AUTO_SCROLL_DWELL;
                    float32_t fraction = held < span ? held / span : 1.0f;
                    from_dwell =
                        GRID_AUTO_SCROLL_FASTEST + (GRID_AUTO_SCROLL_SPRINT - GRID_AUTO_SCROLL_FASTEST) * fraction * fraction;
                }
                rate = from_distance > from_dwell ? from_distance : from_dwell;
            }
            float64_t points = (float64_t)(rate * entry * seconds);
            return leading_side ? -points : points;
        }

        // **Auto-scroll while a drag is held at or past a pane's edge**, in entries a second - see
        // `_auto_scroll_travel`, which is where all of it is decided.
        //
        // The pane is the **gesture's** and not the one under the pointer, which is nothing at all
        // once the drag has left the sheet - and that is precisely when there is scrolling to do.
        // A frozen band needs no test of its own: `_grid_scroll_band` skips a band that does not
        // scroll, so a drag against the corner pane's edge asks and is answered with nothing.
        static void _auto_scroll(builder_t builder, grid_t *grid, const _grid_geometry_t &geometry, _grid_layout_t *layout,
                                 _grid_gesture_t *gesture, vector2_t point)
        {
            if (!gesture || gesture->pane >= geometry.panes.count || !grid)
            {
                return;
            }
            // A rate a second needs a second to be measured against, and `delta` is the clamped
            // one the frame's motion was advanced with - so a hitch does not teleport the sheet
            // and a held clock (a golden page, a headless case that drives no time) scrolls
            // nothing at all, which is the same rule the rest of the library's motion follows.
            float32_t seconds = delta(builder);
            if (seconds <= 0.0f)
            {
                return;
            }
            const _grid_pane_t &current = geometry.panes.panes[gesture->pane];
            float32_t zoom = geometry.zoom > 0.0f ? geometry.zoom : 1.0f;
            _grid_edge_t armed_x = gesture->armed_x;
            _grid_edge_t armed_y = gesture->armed_y;
            float32_t dwell_x = gesture->dwell_x;
            float32_t dwell_y = gesture->dwell_y;
            float64_t across_points = _auto_scroll_travel(point.x, current.area.x, current.area.width,
                                                          _axis_default(grid->columns) * zoom, seconds, &gesture->armed_x, &gesture->dwell_x);
            float64_t down_points = _auto_scroll_travel(point.y, current.area.y, current.area.height,
                                                        _axis_default(grid->rows) * zoom, seconds, &gesture->armed_y, &gesture->dwell_y);
            const _grid_band_t &down = geometry.rows.bands[current.row_band];
            const _grid_band_t &across = geometry.columns.bands[current.column_band];
            bool moved_x = _grid_scroll_band(builder, geometry, layout, false, across.slot, across_points);
            bool moved_y = _grid_scroll_band(builder, geometry, layout, true, down.slot, down_points);
            // **A held edge counts its seconds while it travels.** At the band's end nothing moves,
            // and a clock that went on there would be a gesture's state changing every frame -
            // which the store answers with the next frame, for ever, while a drag rests against
            // the foot of a sheet. It stands where it was, and goes on if the end moves.
            if (!moved_x && gesture->armed_x == armed_x)
            {
                gesture->dwell_x = dwell_x;
            }
            if (!moved_y && gesture->armed_y == armed_y)
            {
                gesture->dwell_y = dwell_y;
            }
            // **It asks for the frame after the one it armed in, and for each after one it
            // travelled in**: a pointer at rest at an edge sends nothing, and the
            // travel is the next frame's. One that did not move - at its end - asks for none.
            bool armed_now = (gesture->armed_x != _grid_edge_t::none && armed_x == _grid_edge_t::none) || (gesture->armed_y != _grid_edge_t::none && armed_y == _grid_edge_t::none);
            if (armed_now || moved_x || moved_y)
            {
                request_frame(builder);
            }
        }

        // ---- the headers and their strips ------------------------------------------------------
        //
        // Both are declared **inside the solve** - only the solve knows which headers and which
        // borders are on screen - so their results are read back here, at the top of the next
        // frame, through `interaction`, which answers from the resolve that already ran at `begin`
        // for an id whose element does not exist yet. Declared in one place, read in another, one
        // frame saved: the press that opens a header's context menu opens it now.

        // Everything one header entry's read-back needs, gathered once per axis rather than passed
        // through a dozen parameters. The entry itself is the only thing that varies - which is
        // what lets the window's entries and the one a gesture is holding be two ordinary calls
        // rather than a loop with an index appended to its bound.
        struct _grid_axis_input_t
        {
            builder_t builder;
            _grid_frame_t *frame;
            const item_t *shell;
            _grid_layout_t *layout;
            grid_axis_kind_t axis;
            grid_axis_t *map;
            bool columns;
            float32_t scale;
            uint32_t held; // the modifiers this frame's resolve saw
            _grid_gesture_t *gesture;
            grid_event_t *event;
            bool *owner_held;
        };

        // One header cell and the resize strip over its border, read back from the resolve.
        static void _grid_header_entry(const _grid_axis_input_t &context, uint32_t index)
        {
            builder_t builder = context.builder;
            _grid_frame_t *frame = context.frame;
            grid_t *grid = frame->grid;
            const _grid_geometry_t &geometry = frame->geometry;
            grid_axis_kind_t axis = context.axis;
            grid_axis_t *map = context.map;
            bool columns = context.columns;
            float32_t scale = context.scale;
            uint32_t held = context.held;
            _grid_gesture_t *gesture = context.gesture;
            grid_event_t *event = context.event;
            // **The strip first**, because it is declared over the heading and the
            // topmost-item rule gives it the press: a strip sharing space with a heading
            // must resize and not select.
            item_t strip = interaction(builder, _grid_strip_id(geometry, axis, index));
            if (strip.pressed)
            {
                gesture->kind = _grid_drag_t::resize;
                gesture->axis = axis;
                gesture->index = index;
                gesture->start_size = grid_axis_size(*map, index);
                _grid_resize_run(*grid, axis, index, &gesture->run_begin, &gesture->run_end);
            }
            if (strip.dragging && gesture->kind == _grid_drag_t::resize && gesture->index == index)
            {
                // **Absolute travel from the press**, never accumulated deltas - the pane
                // divider's and the property grid's rule, and the reason a case drives the
                // same position twice and asserts the size did not move twice as far.
                float32_t travel = (columns ? strip.drag_total.x : strip.drag_total.y) / scale / geometry.zoom;
                grid_axis_set_range_size(map, gesture->run_begin, gesture->run_end, gesture->start_size + travel);
                event->resized = true;
                event->resized_axis = axis;
                event->resized_begin = gesture->run_begin;
                event->resized_end = gesture->run_end;
            }
            // A double click on a border is the autofit gesture everywhere, and the grid
            // **reports** it rather than acting: how many rows to measure is the data's
            // question, and `grid_autofit_column` is the answer on offer.
            if (strip.double_clicked)
            {
                event->autofit_requested = true;
                event->autofit_axis = axis;
                event->autofit_index = index;
            }

            item_t head = interaction(builder, _grid_header_cell_id(geometry, axis, index));
            if (head.pressed)
            {
                // **What the drag will mean is decided at the press, from whether this
                // entry's own axis was already selected.** A press on an unselected header
                // selects it and the drag runs the selection along the axis, which is the
                // gesture people use a hundred times a day; a press on a header that is
                // already selected moves it, which is the one a header drag can also mean
                // and the only way to say it without a modifier. That is Sheets' rule, and
                // it is the same shape as the right press below: **a press inside what is
                // already selected leaves the selection alone**, because what it is about
                // to do is act on the whole of it.
                bool modified = (held & (application::MODIFIER_SHIFT | application::MODIFIER_CONTROL |
                                         application::MODIFIER_SUPER)) != 0;
                bool already = !modified && _grid_axis_selected(*grid, axis, index);
                if (!already)
                {
                    _grid_press_header(grid, axis, index, held);
                    event->selection_changed = true;
                }
                gesture->kind = already ? _grid_drag_t::reorder : _grid_drag_t::select_axis;
                gesture->axis = axis;
                gesture->index = index;
                gesture->landed = index; // a drag that never moved lands where it began
                gesture->pane = _grid_header_pane(geometry, axis, index);
            }
            // A press on a selected header that never became a drag is an ordinary press
            // after all: it narrows the selection to the one entry. Reported at the
            // release, because **a drag never reports a `clicked`** - which is what lets
            // one item be both "press to select" and "press to move" with nothing else to
            // tell them apart.
            if (head.clicked && gesture->kind == _grid_drag_t::reorder && gesture->axis == axis &&
                gesture->index == index)
            {
                _grid_press_header(grid, axis, index, held);
                event->selection_changed = true;
            }
            if (head.right_clicked)
            {
                event->context_menu = true;
                event->context_part = columns ? grid_part_t::column_header : grid_part_t::row_header;
                event->context_row = columns ? 0 : index;
                event->context_column = columns ? index : 0;
            }
            bool mine = gesture->axis == axis && gesture->index == index;
            if (head.dragging && gesture->kind == _grid_drag_t::select_axis && mine)
            {
                // **The pointer in the shell's own points, taken from the header item
                // itself.** It is the item holding the gesture, so the core answers it in
                // its own space wherever the pointer has gone - past its own edges
                // included - while the shell, which is nobody's hot item for the length of
                // this drag, is still answering with where the pointer was when it last
                // was. Both rectangles are the same space, the shell being this item's
                // ancestor with no transform root between them.
                vector2_t at = {(head.rectangle.x + head.pointer.x - context.shell->rectangle.x) / context.shell->scale, // last frame's pixels, by the scale they were solved at
                                (head.rectangle.y + head.pointer.y - context.shell->rectangle.y) / context.shell->scale};
                _auto_scroll(builder, grid, geometry, context.layout, gesture, at);
                grid_hit_t under =
                    _grid_hit_at(grid, geometry, *context.layout, frame->merges, _drag_point(geometry, gesture->pane, at));
                // Read after the scroll, so the entry the scroll has just brought under
                // the pointer is the one the range reaches in this frame and not the next.
                _grid_extend_axis(grid, axis, columns ? under.column : under.row);
                event->selection_changed = true;
            }
            if (head.dragging && gesture->kind == _grid_drag_t::reorder && mine)
            {
                // **Where it would land, worked out while the drag runs** and not when it
                // ends: `drag_total` is 0 on the frame `drag_ended` is reported, because
                // the release clears the gesture before the results are filled. Read
                // there it made every reorder a travel of nothing, which lands on the
                // entry it started from and reports no reorder at all - silently, since
                // that is also what a drag that went nowhere should do.
                float32_t travel = (columns ? head.drag_total.x : head.drag_total.y) / scale / geometry.zoom;
                float64_t landed = grid_axis_position(map, gesture->index) + (float64_t)travel;
                uint32_t to = grid_axis_at(map, landed < 0.0 ? 0.0 : landed);
                gesture->landed = to < map->count ? to : (map->count ? map->count - 1 : 0);
            }
            if (head.drag_ended && gesture->kind == _grid_drag_t::reorder && gesture->axis == axis)
            {
                // **A drag never reports a `clicked`**, which is what lets a header be
                // both "press to select" and "drag to reorder" with nothing to
                // disambiguate them.
                if (gesture->landed != gesture->index)
                {
                    event->reordered = true;
                    event->reordered_axis = axis;
                    event->reordered_from = gesture->index;
                    event->reordered_to = gesture->landed;
                }
            }

            // **A header and a border's strip are parts of the grid**, `no_blur` so that their press
            // takes the keyboard from nothing: at the end of their gesture - a click, a right click,
            // the end of a drag that is their own - they give the grid the keyboard, as a tree's row
            // gives it to its tree. Never at the press, which selects. Asked of the
            // grid's whole element and not of the shell alone: an edit in progress holds the keyboard
            // in the cell's editor, inside the shell, and a header clicked beside it leaves it there.
            bool ended = head.clicked || head.right_clicked || head.drag_ended || strip.clicked || strip.drag_ended;
            if (ended && !focus_within(builder, context.shell->id))
            {
                focus(builder, context.shell->id, focus_reason_t::pointer);
            }

            // **Does the gesture's own item still have the pointer?** Asked here, after
            // the press, because the press is what makes this item the owner: asked
            // before it, the frame a gesture begins on would answer "no" and `_grid_input`
            // would end it in the frame it started. `held` is the core's own word for it
            // and needs no list of the ways a gesture can end.
            if (gesture->axis == axis && gesture->index == index)
            {
                bool is_header = gesture->kind == _grid_drag_t::select_axis || gesture->kind == _grid_drag_t::reorder;
                if ((is_header && head.held) || (gesture->kind == _grid_drag_t::resize && strip.held))
                {
                    *context.owner_held = true;
                }
            }
        }

        static void _grid_axis_input(builder_t builder, _grid_frame_t *frame, const item_t &shell, _grid_layout_t *layout,
                                     grid_axis_kind_t axis, _grid_gesture_t *gesture, grid_event_t *event, bool *owner_held)
        {
            grid_t *grid = frame->grid;
            const _grid_geometry_t &geometry = frame->geometry;
            bool columns = axis == grid_axis_kind_t::columns;
            grid_axis_t *map = columns ? &grid->columns : &grid->rows;
            const _grid_bands_t &along = columns ? geometry.columns : geometry.rows;
            const _grid_bands_t &across = columns ? geometry.rows : geometry.columns;
            if (!across.count || across.bands[0].kind != _grid_band_kind_t::header)
            {
                return; // that axis has no header band, so nothing was declared to read back
            }
            float32_t scale = ui::scale(builder);
            uint32_t held = modifiers(builder);
            const float64_t *offsets = columns ? layout->column_offsets : layout->row_offsets;

            _grid_axis_input_t context = {builder, frame, &shell, layout, axis, map,
                                          columns, scale, held, gesture, event, owner_held};
            for (uint32_t band = 0; band < along.count; band++)
            {
                const _grid_band_t &current = along.bands[band];
                if (current.kind == _grid_band_kind_t::header)
                {
                    continue;
                }
                uint32_t first = 0, last = 0;
                if (!_band_window(map, current, offsets[(uint32_t)current.slot], current.extent, geometry.zoom, &first, &last))
                {
                    continue;
                }
                // **Stepped through the visible entries**, like the pass that declared them: a
                // filter hides a run inside the window, and asking the resolve about every hidden
                // entry in it is a frame's cost measured in the filter's length.
                for (uint32_t index = _axis_visible_from(map, first); index <= last;
                     index = _axis_visible_from(map, index + 1))
                {
                    _grid_header_entry(context, index);
                }
                // **And the entry a gesture is holding, wherever it has scrolled to.** The header
                // pass declares that one outside the window so the core does not sweep its
                // `active` - and this has to read it back for exactly as long, or an auto-scrolling
                // drag goes on scrolling with nobody listening to it: the selection stops growing
                // the moment the header it began on leaves the window, which on a wide sheet is a
                // second in. Declared in one place and read in another, so both ends say the same
                // thing about which entry that is.
                if (gesture->kind != _grid_drag_t::none && gesture->axis == axis && gesture->index >= current.begin &&
                    gesture->index < current.end && (gesture->index < first || gesture->index > last))
                {
                    _grid_header_entry(context, gesture->index);
                }
            }
        }

        void _grid_header_input(builder_t builder, _grid_frame_t *frame, const item_t &shell, _grid_layout_t *layout,
                                _grid_gesture_t *gesture, grid_event_t *event, bool *owner_held)
        {
            _grid_axis_input(builder, frame, shell, layout, grid_axis_kind_t::columns, gesture, event, owner_held);
            _grid_axis_input(builder, frame, shell, layout, grid_axis_kind_t::rows, gesture, event, owner_held);
        }

        // ---- the frame's pointer -------------------------------------------------------------

        void _grid_input(builder_t builder, _grid_frame_t *frame, uint64_t grid_id, const item_t &shell,
                         _grid_layout_t *layout, grid_event_t *event)
        {
            // Everything but the mutable layout comes off the frame, which is what the pane
            // callbacks and the drawing already read. Four parameters that were the frame's own
            // fields said the same thing four times and left this file able to disagree with it -
            // and the edit session made that concrete, since the press has to record itself
            // somewhere the editor will read a few dozen lines later.
            grid_t *grid = frame->grid;
            const _grid_geometry_t &geometry = frame->geometry;
            const _grid_merges_t &merges = frame->merges;
            const grid_options_t &options = frame->options;
            // **The id is handed in and never recomputed here.** `ui::id` folds the scope it is
            // called in, and this runs *inside* the shell's own box - so asking for the grid's id
            // here answers with a different one, and a `while_declared` entry written under an id
            // no element carries is simply swept at the end of the frame with nothing reported.
            // The gesture in flight vanished between the press and the drag for exactly that
            // reason, which is the third time in this component that this trap has been the bug.
            context_t context = ui::context(builder);
            state_kind_t kind = _grid_gesture_kind(context);
            const _grid_gesture_t *previous = (const _grid_gesture_t *)state(builder, grid_id, kind);
            _grid_gesture_t gesture = previous ? *previous : _grid_gesture_t{};
            uint32_t held = modifiers(builder);

            // **In the shell's own points.** `item_t::pointer` is in pixels, as `item_t::rectangle`
            // and `element_result_t` are, while the axis maps are in sheet points - so it is
            // divided by the scale here and by the zoom inside the hit, which is the one place
            // each conversion happens.
            // **A gesture lives while its own item is held.** Each of the five was cleared at its
            // own `drag_ended` alone, and a press that never became a drag never sees one - so a
            // header *clicked* rather than dragged left `select_axis` in the store for ever, the
            // shell read that as "a header owns this frame" and ignored every press on a cell from
            // then on. Clicking one column killed the sheet's own pointer, and dragging a range of
            // them put it back, because a drag ends with a `drag_ended`. A
            // click on a resize strip was the same bug through `resize`.
            //
            // The core already knows the answer and says it on every item: `held` is "this is the
            // active item", set at the press and gone at the release. It is also **self-healing**,
            // which no list of endings can be - an owner whose element stops being declared has
            // its `active` swept by the core, so the gesture goes with it rather than outliving
            // the thing it was about.
            bool owner_held = false;
            _grid_header_input(builder, frame, shell, layout, &gesture, event, &owner_held);

            vector2_t point = _grid_shell_point(shell);
            // A drag that has left every pane acts on the pane it began in, at the nearest point
            // inside it - see `_drag_point`. Only while a gesture of the shell's own is running:
            // with nothing in flight there is no pane to fall back to and a point outside the
            // sheet is exactly that.
            bool body = gesture.kind == _grid_drag_t::select || gesture.kind == _grid_drag_t::fill ||
                        gesture.kind == _grid_drag_t::move;
            grid_hit_t hit = _grid_hit_at(grid, geometry, *layout, merges,
                                          body ? _drag_point(geometry, gesture.pane, point) : point);

            // **A fill and a move change data, so `read_only` refuses both** - the same sentence
            // that option already makes about the cut, the paste, the clear and the edit, and the
            // two gestures it had been left out of. Said once, here, so the
            // cursor and the press cannot disagree: the two zones simply are not there, and what
            // is under the pointer is the cell they were drawn over. The hit test itself is left
            // alone, because `grid_hit` is a question about geometry and an app asking it wants to
            // know where the selection's edge is whatever it may do about it.
            if (options.read_only && (hit.part == grid_part_t::fill_handle || hit.part == grid_part_t::selection_edge))
            {
                hit.part = grid_part_t::cell;
            }

            // **The shell declares its cursor and only insists where it has to.** `set_cursor`
            // overrides by being *called*, and the shell is `hovered` whenever the pointer is
            // anywhere in the grid - a container item is hovered while any descendant is hot - so
            // asking here on every hovered frame stomped the cursor of every item underneath:
            // a column's resize strip asks for `resize_ew` and a header cell for `arrow`, and
            // neither was ever seen, because this ran afterwards and said crosshair over the whole
            // sheet. The sheet's own crosshair is `item_options_t::cursor`
            // on the shell, which the core falls back to when nothing inner asked and nothing
            // insisted - so the ordinary case needs no call at all.
            //
            // What is left is the one thing an item option cannot say: a **zone** inside the
            // shell. The selection's border is not an element - it cannot be, a range may be a
            // whole column of a million-row sheet - so "move" has to be insisted on, and so does
            // keeping it for the length of a move that has wandered off the range it grabbed.
            if ((shell.hovered && hit.part == grid_part_t::selection_edge) || gesture.kind == _grid_drag_t::move)
            {
                set_cursor(context, application::cursor_t::move);
            }

            // A header or a strip that took this press owns the frame: the shell is their
            // ancestor and is `hovered` while they are hot, so acting on its press too would
            // select a cell behind the header being dragged.
            bool elsewhere = gesture.kind == _grid_drag_t::resize || gesture.kind == _grid_drag_t::reorder ||
                             gesture.kind == _grid_drag_t::select_axis;
            // **A right press moves the selection only when it lands outside it**, which is what
            // Excel and Sheets both do: right-clicking a cell you have not selected selects it and
            // opens the menu there, and right-clicking inside a selection leaves that selection
            // alone so the menu can act on it. Knowing which button this press is needs the core's
            // `item_t::button`, since `right_clicked` is a *release* and a press-driven gesture
            // that waited for it would already have acted on the wrong one.
            bool right = shell.button == POINTER_BUTTON_RIGHT;
            bool keeps = right && grid_selected(*grid, hit.row, hit.column);
            if (shell.pressed && !elsewhere && !keeps)
            {
                gesture = {};
                gesture.anchor_row = hit.row;
                gesture.anchor_column = hit.column;
                gesture.at_row = hit.row;
                gesture.at_column = hit.column;
                gesture.pane = hit.pane;
                if (hit.part == grid_part_t::fill_handle)
                {
                    gesture.kind = _grid_drag_t::fill;
                    gesture.source = _selection_or_active(*grid);
                }
                else if (hit.part == grid_part_t::selection_edge)
                {
                    gesture.kind = _grid_drag_t::move;
                    gesture.source = _selection_or_active(*grid);
                }
                else if (hit.part == grid_part_t::cell)
                {
                    gesture.kind = _grid_drag_t::select;
                    // **The click run is counted at the press**, not at the release: a double
                    // click on a cell activates it, and acting on the release is how a
                    // press-driven gesture ends up one event late.
                    if (shell.click_count == 2)
                    {
                        event->activated = true;
                        event->activated_row = hit.row;
                        event->activated_column = hit.column;
                        // **A double click opens the cell for editing**, with the caret where the
                        // click landed - `hit.local.x` is already the distance into the cell, in
                        // the same points the drawing insets its text by. `activated` is reported
                        // all the same: an app whose cells are not editable at all uses it to open
                        // a record, and a read-only grid refuses the session and nothing else.
                        if (!options.read_only)
                        {
                            grid_begin_edit(grid, hit.row, hit.column, grid_edit_start_t::pointer);
                            grid->_edit_point = hit.local.x;
                            // Reported like every other way in. An app watching `edit_begun` to
                            // open a formula bar or to disable a toolbar would otherwise miss the
                            // one gesture people actually use to start editing.
                            event->edit_begun = true;
                            event->edit_row = hit.row;
                            event->edit_column = hit.column;
                        }
                    }
                    // A press on a cell while a session is open on another one ends it. Nothing
                    // is done here beyond recording that a press happened: the press moves the
                    // keyboard to the shell by itself, the editor sees that as losing it, and the
                    // session commits - this flag only lets the commit be **reported** as the
                    // pointer's rather than as a focus that wandered off, which is a different
                    // thing for an app to hear.
                    frame->pressed_cell = true;
                    _press_cell(grid, hit.row, hit.column, held);
                    event->selection_changed = true;
                }
                else if (hit.part == grid_part_t::corner)
                {
                    grid_select_all(grid);
                    event->selection_changed = true;
                }
            }

            if (shell.dragging && gesture.kind != _grid_drag_t::none && !elsewhere)
            {
                // The **gesture's** pane and the **raw** pointer: the pane under the pointer is
                // nothing at all once the drag has left the sheet, which is precisely when there
                // is scrolling to do, and how far past the edge it went is what says how fast.
                _auto_scroll(builder, grid, geometry, layout, &gesture, point);
                // Read again after the scroll, so the row it has just brought under the pointer is
                // the one the range reaches in this frame rather than in the next: a drag held off
                // the bottom edge otherwise selects one row behind where the sheet has got to, for
                // as long as it is held.
                hit = _grid_hit_at(grid, geometry, *layout, merges, _drag_point(geometry, gesture.pane, point));
                // Remembered for the release, which has no pointer of its own - see the gesture's
                // own comment. A fill and a move both act there.
                gesture.at_row = hit.row;
                gesture.at_column = hit.column;
                if (gesture.kind == _grid_drag_t::select)
                {
                    // The range covers everything between the press and the pointer, across band
                    // seams and past the last row: the shell holds the gesture, so the pane the
                    // drag began in never captures the cells of the one it ends in.
                    grid_extend(grid, hit.row, hit.column);
                    event->selection_changed = true;
                }
                // **What the release would take, drawn while the drag runs.** A gesture that
                // changes a range and shows nothing until it is let go asks a person to hold a
                // rectangle in their head, which is the one thing a preview exists to spare them -
                // and it comes from the very functions the release reports with, so the outline
                // cannot promise a range the release does not take.
                else if (gesture.kind == _grid_drag_t::fill)
                {
                    frame->preview = _grid_fill_target(gesture, &frame->preview_range);
                }
                else if (gesture.kind == _grid_drag_t::move)
                {
                    frame->preview = _grid_move_target(gesture, &frame->preview_range);
                }
            }

            if (shell.drag_ended && gesture.kind != _grid_drag_t::none && !elsewhere)
            {
                if (gesture.kind == _grid_drag_t::fill)
                {
                    grid_range_t target = {};
                    if (_grid_fill_target(gesture, &target))
                    {
                        event->fill_requested = true;
                        event->fill_source = gesture.source;
                        event->fill_target = target;
                        // **The selection follows what the gesture did**, because the selection is
                        // the grid's own state exactly as the axes are - a resize applies the size
                        // and reports, and this is the same sentence for a range. Every
                        // spreadsheet leaves a fill selected over the whole of what it filled and
                        // a move selected on where it landed, and an app that refuses the report
                        // puts it back with `grid_select`, which is the one direction that can
                        // work: the grid cannot know whether the data moved.
                        grid_select(grid, target);
                        event->selection_changed = true;
                    }
                }
                else if (gesture.kind == _grid_drag_t::move)
                {
                    grid_range_t landed = {};
                    if (_grid_move_target(gesture, &landed))
                    {
                        event->move_requested = true;
                        event->move_source = gesture.source;
                        event->move_to_row = landed.row_begin;
                        event->move_to_column = landed.column_begin;
                        event->move_copy = (held & (application::MODIFIER_CONTROL | application::MODIFIER_SUPER)) != 0;
                        grid_select(grid, landed);
                        grid_set_active(grid, landed.row_begin, landed.column_begin);
                        event->selection_changed = true;
                    }
                }
                gesture = {};
            }

            // A right click reports, and never selects: what it means is a menu, and the app
            // anchors one to the cell's own zone with `grid_cell_id` and `open_popup_anchored`.
            if (shell.right_clicked && !elsewhere && hit.part != grid_part_t::outside)
            {
                event->context_menu = true;
                event->context_part = hit.part;
                event->context_row = hit.row;
                event->context_column = hit.column;
            }

            // The zoom is **not** here: it is answered in `grid_view` before the geometry is
            // built, since a zoom changes what every pane's rectangle is and one applied after
            // the geometry moves the offsets into a scale the frame is not drawn at.

            // The gesture ends with the press that made it, however that press ended: the reports
            // above have all had their frame by now - a reorder's landing, a fill's range, a
            // move's - and what is left is bookkeeping. The shell's three gestures are the shell's
            // to answer for; the headers' two and the resize are the strip's and the header cell's,
            // which said so above.
            bool shell_gesture = gesture.kind == _grid_drag_t::select || gesture.kind == _grid_drag_t::fill ||
                                 gesture.kind == _grid_drag_t::move;
            if (gesture.kind != _grid_drag_t::none && !(shell_gesture ? shell.held : owner_held))
            {
                gesture = {};
            }
            // **A header holding a gesture goes on being declared wherever it has scrolled to.**
            // An auto-scrolling drag along the headers moves the band under the very item driving
            // it, and the core sweeps `active` when an element stops being declared - so the drag
            // would simply stop a second or two in, leaving the selection wherever it had reached
            // with the button still down. The header pass declares this entry as well as the ones
            // in the window; the pane clips it, so nothing is drawn where nothing should be. Read
            // after the clear above, or the frame a gesture ends on declares a header off screen
            // for no reason.
            frame->header_gesture = gesture.kind == _grid_drag_t::select_axis || gesture.kind == _grid_drag_t::reorder;
            frame->header_axis = gesture.axis;
            frame->header_index = gesture.index;

            // **Whatever the selection change is at this point, the pointer made it.** Nothing
            // else has run yet - the keyboard and the commands are answered after this returns -
            // so this is the one place the two can be told apart, and they want opposite things
            // from the reveal: a caret the arrows walked to an edge has to be brought into view,
            // and a drag has the auto-scroll above for exactly that. Revealing on a drag reveals
            // the **anchor**, which is where the caret stays for the whole gesture: the sheet
            // scrolls back to the cell the drag began on every frame, which pins the view two rows
            // from where it started and stops a drag off the bottom edge dead.
            frame->pointer_selection = event->selection_changed;

            _grid_gesture_t *written = (_grid_gesture_t *)write_state(builder, grid_id, kind);
            if (written)
            {
                *written = gesture;
            }
        }
    } // namespace ui
} // namespace pyco
