// pyco_base/src/ui/components/grid/selection.cpp - a selection is a set of
// ranges, and that decides more than it looks like.
//
// Ctrl+A on a million rows by sixteen thousand columns is **one** range here. A grid that stored
// the cells a selection covers would need seventeen billion of them for that one gesture, so the
// range is not a compression of a cell set - it is the model, and every operation below is written
// against it. The consequence the header states and this file enforces: the ranges are handed to
// the app as they are and there is no cell iterator, because the one operation that would reach
// for it - "apply this to the selection" - is exactly the one that must never materialise.
//
// Two rules carried over unchanged from the tree and the table, because a grid that behaved
// differently from the list beside it would be a bug of its own: **the active cell follows every
// press**, and **the anchor does not move on a range press**.
//
// And one this file adds: a range outlives the count it was made against. Rows and columns come
// and go - a filter, a delete, a model that shrank - so a range is resolved against the counts
// where a concrete end is needed and **never stored resolved**. Storing the clamp would turn
// GRID_ALL into a number, and a whole-column selection would stop covering the rows appended
// after it, which is precisely what it means.
//
// No builder, no context, nothing drawn: all of it is checked headlessly.

#include "internal.h"

namespace pyco
{
    namespace ui
    {
        static uint32_t _resolve_end(uint32_t end, uint32_t count)
        {
            return end == GRID_ALL || end > count ? count : end;
        }

        static void _grid_lists(grid_t *grid)
        {
            if (!grid->allocator)
            {
                grid->allocator = allocator_default();
            }
            if (!grid->selection.allocator)
            {
                grid->selection.allocator = grid->allocator;
            }
        }

        // Half-open, in the caller's order, with GRID_ALL left alone.
        static grid_range_t _ordered(uint32_t row_a, uint32_t column_a, uint32_t row_b, uint32_t column_b)
        {
            grid_range_t range = {};
            range.row_begin = row_a < row_b ? row_a : row_b;
            range.row_end = (row_a > row_b ? row_a : row_b) + 1;
            range.column_begin = column_a < column_b ? column_a : column_b;
            range.column_end = (column_a > column_b ? column_a : column_b) + 1;
            return range;
        }

        static bool _covers(const grid_range_t &range, uint32_t row, uint32_t column, uint32_t rows, uint32_t columns)
        {
            return row >= range.row_begin && row < _resolve_end(range.row_end, rows) &&
                   column >= range.column_begin && column < _resolve_end(range.column_end, columns);
        }

        // Is `inner` entirely inside `outer`? Asked with GRID_ALL intact on both sides, so that an
        // open end contains an open end and a concrete one does not contain an open one.
        static bool _contains(const grid_range_t &outer, const grid_range_t &inner)
        {
            bool rows = inner.row_begin >= outer.row_begin &&
                        (outer.row_end == GRID_ALL || (inner.row_end != GRID_ALL && inner.row_end <= outer.row_end));
            bool columns = inner.column_begin >= outer.column_begin &&
                           (outer.column_end == GRID_ALL || (inner.column_end != GRID_ALL && inner.column_end <= outer.column_end));
            return rows && columns;
        }

        bool grid_selected(const grid_t &grid, uint32_t row, uint32_t column)
        {
            for (uint32_t index = 0; index < grid.selection.length; index++)
            {
                if (_covers(grid.selection.data[index], row, column, grid.rows.count, grid.columns.count))
                {
                    return true;
                }
            }
            return false;
        }

        void grid_deselect_all(grid_t *grid)
        {
            if (grid)
            {
                list_clear(&grid->selection);
            }
        }

        void grid_select(grid_t *grid, const grid_range_t &range)
        {
            if (!grid)
            {
                return;
            }
            _grid_lists(grid);
            list_clear(&grid->selection);
            list_push(&grid->selection, range);
        }

        void grid_set_active(grid_t *grid, uint32_t row, uint32_t column)
        {
            if (!grid)
            {
                return;
            }
            grid->active_row = row;
            grid->active_column = column;
            grid->anchor_row = row;
            grid->anchor_column = column;
        }

        // Two ranges that are contiguous on one axis and identical on the other are one range: a
        // ctrl-drag along a row must not leave forty of them behind, and every one of those would
        // be tested per cell for the rest of the session.
        static bool _merge_into(grid_range_t *into, const grid_range_t &range)
        {
            if (into->row_begin == range.row_begin && into->row_end == range.row_end)
            {
                if (into->column_end == range.column_begin || range.column_end == into->column_begin)
                {
                    into->column_begin = into->column_begin < range.column_begin ? into->column_begin : range.column_begin;
                    into->column_end = into->column_end > range.column_end ? into->column_end : range.column_end;
                    return true;
                }
            }
            if (into->column_begin == range.column_begin && into->column_end == range.column_end)
            {
                if (into->row_end == range.row_begin || range.row_end == into->row_begin)
                {
                    into->row_begin = into->row_begin < range.row_begin ? into->row_begin : range.row_begin;
                    into->row_end = into->row_end > range.row_end ? into->row_end : range.row_end;
                    return true;
                }
            }
            return false;
        }

        static grid_range_t _union(const grid_range_t &first, const grid_range_t &second)
        {
            grid_range_t range = {};
            range.row_begin = first.row_begin < second.row_begin ? first.row_begin : second.row_begin;
            range.column_begin = first.column_begin < second.column_begin ? first.column_begin : second.column_begin;
            range.row_end = (first.row_end == GRID_ALL || second.row_end == GRID_ALL)
                                ? GRID_ALL
                                : (first.row_end > second.row_end ? first.row_end : second.row_end);
            range.column_end = (first.column_end == GRID_ALL || second.column_end == GRID_ALL)
                                   ? GRID_ALL
                                   : (first.column_end > second.column_end ? first.column_end : second.column_end);
            return range;
        }

        void grid_add_range(grid_t *grid, const grid_range_t &range)
        {
            if (!grid)
            {
                return;
            }
            _grid_lists(grid);
            for (uint32_t index = 0; index < grid->selection.length; index++)
            {
                if (_contains(grid->selection.data[index], range))
                {
                    // Already selected whole. It still becomes the current range, or a shift-press
                    // after a ctrl-press inside an existing selection would extend the wrong one.
                    grid_range_t existing = grid->selection.data[index];
                    list_remove_ordered(&grid->selection, index);
                    list_push(&grid->selection, existing);
                    return;
                }
            }
            grid_range_t *current = list_last(&grid->selection);
            if (current && _merge_into(current, range))
            {
                return;
            }
            list_push(&grid->selection, range);

            // The cap is what stops a ctrl-click held down from growing the list without end. Past
            // it the oldest ranges become their own bounding box, which is a coarser answer and
            // never a lost one: nothing that was selected stops being selected.
            if (grid->selection.length > GRID_MAXIMUM_RANGES)
            {
                grid_range_t coalesced = grid->selection.data[0];
                for (uint32_t index = 1; index < grid->selection.length / 2; index++)
                {
                    coalesced = _union(coalesced, grid->selection.data[index]);
                }
                uint32_t removed = grid->selection.length / 2;
                for (uint32_t index = removed; index < grid->selection.length; index++)
                {
                    grid->selection.data[index - removed + 1] = grid->selection.data[index];
                }
                grid->selection.data[0] = coalesced;
                grid->selection.length -= removed - 1;
            }
        }

        void grid_extend(grid_t *grid, uint32_t row, uint32_t column)
        {
            if (!grid)
            {
                return;
            }
            _grid_lists(grid);
            grid_range_t range = _ordered(grid->anchor_row, grid->anchor_column, row, column);
            if (grid->selection.length)
            {
                grid->selection.data[grid->selection.length - 1] = range;
            }
            else
            {
                list_push(&grid->selection, range);
            }
            // **The caret does not move and neither does the anchor.** The anchor staying is what
            // lets a second shift-press shrink the range rather than start a new one; the caret
            // staying is what every spreadsheet does and is load-bearing rather than cosmetic -
            // the active cell is where typing lands, so select A1, shift-click C3 and type, and
            // the text belongs in A1. Moving it to the far corner would put the next keystroke in
            // the cell a person happened to drag to.
        }

        void _grid_extend_axis(grid_t *grid, grid_axis_kind_t axis, uint32_t index)
        {
            if (!grid)
            {
                return;
            }
            _grid_lists(grid);
            // **The whole-axis form of `grid_extend`**, and it has to be its own function rather
            // than a call to that one: `grid_extend` builds the rectangle between the anchor cell
            // and a cell, so extending a selected column with it cuts the column down to the one
            // row the anchor is on. A drag across three column headers would select three cells.
            uint32_t anchor = axis == grid_axis_kind_t::columns ? grid->anchor_column : grid->anchor_row;
            uint32_t begin = anchor < index ? anchor : index;
            uint32_t end = (anchor > index ? anchor : index) + 1;
            grid_range_t range = axis == grid_axis_kind_t::columns ? grid_range_t{0, GRID_ALL, begin, end}
                                                                   : grid_range_t{begin, end, 0, GRID_ALL};
            if (grid->selection.length)
            {
                grid->selection.data[grid->selection.length - 1] = range;
            }
            else
            {
                list_push(&grid->selection, range);
            }
            // The caret and the anchor stay where the press put them, for the two reasons
            // `grid_extend` states: a second shift-press shrinks the range rather than starting a
            // new one, and typing lands where the selection began.
        }

        void grid_select_all(grid_t *grid)
        {
            if (!grid)
            {
                return;
            }
            grid_select(grid, {0, GRID_ALL, 0, GRID_ALL});
        }

        grid_range_t grid_selection_bounds(const grid_t &grid)
        {
            grid_range_t bounds = {};
            for (uint32_t index = 0; index < grid.selection.length; index++)
            {
                const grid_range_t &range = grid.selection.data[index];
                grid_range_t resolved = {range.row_begin, _resolve_end(range.row_end, grid.rows.count),
                                         range.column_begin, _resolve_end(range.column_end, grid.columns.count)};
                bounds = index ? _union(bounds, resolved) : resolved;
            }
            return bounds;
        }

        bool grid_selection_is_rows(const grid_t &grid, uint32_t *begin, uint32_t *end)
        {
            if (!grid.selection.length)
            {
                return false;
            }
            for (uint32_t index = 0; index < grid.selection.length; index++)
            {
                const grid_range_t &range = grid.selection.data[index];
                if (range.column_begin != 0 || _resolve_end(range.column_end, grid.columns.count) != grid.columns.count)
                {
                    return false;
                }
            }
            grid_range_t bounds = grid_selection_bounds(grid);
            if (begin)
            {
                *begin = bounds.row_begin;
            }
            if (end)
            {
                *end = bounds.row_end;
            }
            return true;
        }

        bool grid_selection_is_columns(const grid_t &grid, uint32_t *begin, uint32_t *end)
        {
            if (!grid.selection.length)
            {
                return false;
            }
            for (uint32_t index = 0; index < grid.selection.length; index++)
            {
                const grid_range_t &range = grid.selection.data[index];
                if (range.row_begin != 0 || _resolve_end(range.row_end, grid.rows.count) != grid.rows.count)
                {
                    return false;
                }
            }
            grid_range_t bounds = grid_selection_bounds(grid);
            if (begin)
            {
                *begin = bounds.column_begin;
            }
            if (end)
            {
                *end = bounds.column_end;
            }
            return true;
        }

        // Clamped when it is read, never stored clamped. A range that begins past the end is gone
        // - there is nothing left of it - and the active cell is moved to an entry that exists.
        void _grid_clamp_selection(grid_t *grid)
        {
            if (!grid)
            {
                return;
            }
            uint32_t rows = grid->rows.count;
            uint32_t columns = grid->columns.count;
            uint32_t write = 0;
            for (uint32_t index = 0; index < grid->selection.length; index++)
            {
                const grid_range_t &range = grid->selection.data[index];
                if (range.row_begin < rows && range.column_begin < columns)
                {
                    grid->selection.data[write++] = range;
                }
            }
            grid->selection.length = write;
            if (grid->active_row >= rows)
            {
                grid->active_row = rows ? rows - 1 : 0;
            }
            if (grid->active_column >= columns)
            {
                grid->active_column = columns ? columns - 1 : 0;
            }
            if (grid->anchor_row >= rows)
            {
                grid->anchor_row = grid->active_row;
            }
            if (grid->anchor_column >= columns)
            {
                grid->anchor_column = grid->active_column;
            }
        }

        // ---- navigation ------------------------------------------------------------------------
        // Pure index arithmetic: no positions, no tree, nothing that needs a frame. Every move
        // steps through grid_axis_next_visible, so an arrow never lands in a hidden entry and a
        // page never stops inside a filtered-out run.

        static uint32_t _first_visible(const grid_axis_t &axis)
        {
            if (!axis.count)
            {
                return 0;
            }
            return grid_axis_visible(axis, 0) ? 0 : grid_axis_next_visible(axis, 0, +1);
        }

        static uint32_t _last_visible(const grid_axis_t &axis)
        {
            return axis.count ? grid_axis_next_visible(axis, axis.count, -1) : 0;
        }

        // The first visible entry at or after `from`, and the last at or before it. A range's own
        // edges are where Tab and Enter wrap to, and an edge that is hidden is not somewhere the
        // caret may land - the wrap has to arrive at an entry a person can see, exactly as a step
        // does.
        static uint32_t _visible_at_or_after(const grid_axis_t &axis, uint32_t from)
        {
            if (from >= axis.count)
            {
                return from;
            }
            return grid_axis_visible(axis, from) ? from : grid_axis_next_visible(axis, from, +1);
        }

        static uint32_t _visible_at_or_before(const grid_axis_t &axis, uint32_t from)
        {
            if (from >= axis.count)
            {
                return from;
            }
            return grid_axis_visible(axis, from) ? from : grid_axis_next_visible(axis, from, -1);
        }

        static uint32_t _step(const grid_axis_t &axis, uint32_t index, int32_t direction, uint32_t times)
        {
            uint32_t at = index;
            for (uint32_t step = 0; step < times; step++)
            {
                uint32_t next = grid_axis_next_visible(axis, at, direction);
                if (next >= axis.count)
                {
                    break; // the edge: a page that runs out stops at the last entry rather than wrapping
                }
                at = next;
            }
            return at;
        }

        struct _grid_target_t
        {
            uint32_t row, column;
            bool extend; // the shift half of the same move
            bool known;  // the command was a move at all
        };

        // **Where an extend grows from**, which is not the caret. The active cell is where typing
        // lands and stays at the anchor - select A1, shift-click C3 and type, and the text belongs
        // in A1, which is what every spreadsheet does - so a second shift+Down has to move
        // something else, and that something is the current range's corner *opposite the anchor*.
        //
        // Derived from the range rather than stored beside it. A third position on `grid_t` would
        // be a second thing to keep in step with the range it describes, and the one this replaces
        // was exactly that mistake in the other direction: the caret doubling as the extend cursor,
        // which made the range grow correctly and put the next keystroke in the wrong cell.
        static void _extend_cursor(const grid_t &grid, uint32_t *row, uint32_t *column)
        {
            *row = grid.active_row;
            *column = grid.active_column;
            if (!grid.selection.length)
            {
                return;
            }
            const grid_range_t *current = &grid.selection.data[grid.selection.length - 1];
            uint32_t row_end = current->row_end == GRID_ALL ? grid.rows.count : current->row_end;
            uint32_t column_end = current->column_end == GRID_ALL ? grid.columns.count : current->column_end;
            if (row_end > current->row_begin)
            {
                *row = grid.anchor_row == current->row_begin ? row_end - 1 : current->row_begin;
            }
            if (column_end > current->column_begin)
            {
                *column = grid.anchor_column == current->column_begin ? column_end - 1 : current->column_begin;
            }
        }

        static _grid_target_t _target(const grid_t &grid, grid_command_t command, const grid_navigation_t &navigation,
                                      uint32_t from_row, uint32_t from_column)
        {
            _grid_target_t target = {from_row, from_column, false, true};
            uint32_t page_rows = navigation.page_rows ? navigation.page_rows : 1;
            switch (command)
            {
            case grid_command_t::extend_left:
                target.extend = true;
                [[fallthrough]];
            case grid_command_t::move_left:
                target.column = _step(grid.columns, target.column, -1, 1);
                break;
            case grid_command_t::extend_right:
                target.extend = true;
                [[fallthrough]];
            case grid_command_t::move_right:
                target.column = _step(grid.columns, target.column, +1, 1);
                break;
            case grid_command_t::extend_up:
                target.extend = true;
                [[fallthrough]];
            case grid_command_t::move_up:
                target.row = _step(grid.rows, target.row, -1, 1);
                break;
            case grid_command_t::extend_down:
                target.extend = true;
                [[fallthrough]];
            case grid_command_t::move_down:
                target.row = _step(grid.rows, target.row, +1, 1);
                break;

            // The four edges ask the app: only it knows where its data ends. With no answer the
            // axis's own end is what an empty sheet would have said anyway.
            case grid_command_t::extend_edge_left:
            case grid_command_t::extend_edge_right:
            case grid_command_t::extend_edge_up:
            case grid_command_t::extend_edge_down:
                target.extend = true;
                [[fallthrough]];
            case grid_command_t::move_edge_left:
            case grid_command_t::move_edge_right:
            case grid_command_t::move_edge_up:
            case grid_command_t::move_edge_down:
            {
                int32_t row_step = 0;
                int32_t column_step = 0;
                if (command == grid_command_t::move_edge_left || command == grid_command_t::extend_edge_left)
                {
                    column_step = -1;
                }
                else if (command == grid_command_t::move_edge_right || command == grid_command_t::extend_edge_right)
                {
                    column_step = +1;
                }
                else if (command == grid_command_t::move_edge_up || command == grid_command_t::extend_edge_up)
                {
                    row_step = -1;
                }
                else
                {
                    row_step = +1;
                }
                if (navigation.edge)
                {
                    navigation.edge(navigation.user_data, grid.active_row, grid.active_column, row_step, column_step,
                                    &target.row, &target.column);
                }
                else
                {
                    if (column_step)
                    {
                        target.column = column_step < 0 ? _first_visible(grid.columns) : _last_visible(grid.columns);
                    }
                    if (row_step)
                    {
                        target.row = row_step < 0 ? _first_visible(grid.rows) : _last_visible(grid.rows);
                    }
                }
                break;
            }

            case grid_command_t::extend_page_up:
                target.extend = true;
                [[fallthrough]];
            case grid_command_t::page_up:
                target.row = _step(grid.rows, target.row, -1, page_rows);
                break;
            case grid_command_t::extend_page_down:
                target.extend = true;
                [[fallthrough]];
            case grid_command_t::page_down:
                target.row = _step(grid.rows, target.row, +1, page_rows);
                break;

            case grid_command_t::extend_row_start:
                target.extend = true;
                [[fallthrough]];
            case grid_command_t::row_start:
                target.column = _first_visible(grid.columns);
                break;
            case grid_command_t::extend_row_end:
                target.extend = true;
                [[fallthrough]];
            case grid_command_t::row_end:
                target.column = _last_visible(grid.columns);
                break;
            case grid_command_t::extend_sheet_start:
                target.extend = true;
                [[fallthrough]];
            case grid_command_t::sheet_start:
                target.row = _first_visible(grid.rows);
                target.column = _first_visible(grid.columns);
                break;
            case grid_command_t::extend_sheet_end:
                target.extend = true;
                [[fallthrough]];
            case grid_command_t::sheet_end:
                target.row = _last_visible(grid.rows);
                target.column = _last_visible(grid.columns);
                break;

            default:
                target.known = false;
                break;
            }
            return target;
        }

        // Tab and Enter walk **inside the current range** when it holds more than one cell, and
        // are ordinary moves when it does not. That is the behaviour every spreadsheet has and
        // nothing else does, and it is why they are commands rather than "move_right with a
        // condition". The walk is over the *current* range and not the selection's bounding box:
        // the box of two disjoint ranges contains cells that are not selected, and stepping onto
        // one of those would be the caret leaving the selection it is meant to be walking.
        static bool _walk_range(grid_t *grid, const grid_range_t &range, int32_t rows, int32_t columns)
        {
            uint32_t row_end = _resolve_end(range.row_end, grid->rows.count);
            uint32_t column_end = _resolve_end(range.column_end, grid->columns.count);
            uint32_t row = grid->active_row;
            uint32_t column = grid->active_column;
            if (columns > 0)
            {
                column = _step(grid->columns, column, +1, 1);
                if (column >= column_end || column == grid->active_column)
                {
                    column = _visible_at_or_after(grid->columns, range.column_begin);
                    row = _step(grid->rows, row, +1, 1);
                    if (row >= row_end || row == grid->active_row)
                    {
                        row = _visible_at_or_after(grid->rows, range.row_begin); // and round again, which is what a form entry wants
                    }
                }
            }
            else if (columns < 0)
            {
                column = _step(grid->columns, column, -1, 1);
                if (column < range.column_begin || column == grid->active_column)
                {
                    column = _visible_at_or_before(grid->columns, column_end ? column_end - 1 : range.column_begin);
                    row = _step(grid->rows, row, -1, 1);
                    if (row < range.row_begin || row == grid->active_row)
                    {
                        row = _visible_at_or_before(grid->rows, row_end ? row_end - 1 : range.row_begin);
                    }
                }
            }
            else if (rows > 0)
            {
                row = _step(grid->rows, row, +1, 1);
                if (row >= row_end || row == grid->active_row)
                {
                    row = _visible_at_or_after(grid->rows, range.row_begin);
                    column = _step(grid->columns, column, +1, 1);
                    if (column >= column_end || column == grid->active_column)
                    {
                        column = _visible_at_or_after(grid->columns, range.column_begin);
                    }
                }
            }
            else
            {
                row = _step(grid->rows, row, -1, 1);
                if (row < range.row_begin || row == grid->active_row)
                {
                    row = _visible_at_or_before(grid->rows, row_end ? row_end - 1 : range.row_begin);
                    column = _step(grid->columns, column, -1, 1);
                    if (column < range.column_begin || column == grid->active_column)
                    {
                        column = _visible_at_or_before(grid->columns, column_end ? column_end - 1 : range.column_begin);
                    }
                }
            }
            if (row == grid->active_row && column == grid->active_column)
            {
                return false;
            }
            grid->active_row = row;
            grid->active_column = column; // the anchor and the ranges are untouched: only the caret walks
            return true;
        }

        static bool _range_is_one_cell(const grid_t &grid, const grid_range_t &range)
        {
            uint32_t rows = _resolve_end(range.row_end, grid.rows.count) - range.row_begin;
            uint32_t columns = _resolve_end(range.column_end, grid.columns.count) - range.column_begin;
            return rows <= 1 && columns <= 1;
        }

        bool grid_apply(grid_t *grid, grid_command_t command, const grid_navigation_t &navigation)
        {
            if (!grid || !grid->rows.count || !grid->columns.count)
            {
                return false;
            }

            switch (command)
            {
            case grid_command_t::select_all:
                grid_select_all(grid);
                return true;
            case grid_command_t::select_row:
                grid_select(grid, {grid->active_row, grid->active_row + 1, 0, GRID_ALL});
                return true;
            case grid_command_t::select_column:
                grid_select(grid, {0, GRID_ALL, grid->active_column, grid->active_column + 1});
                return true;
            case grid_command_t::next_cell:
            case grid_command_t::previous_cell:
            case grid_command_t::commit_down:
            case grid_command_t::commit_up:
            {
                const grid_range_t *current = list_last(&grid->selection);
                if (current && !_range_is_one_cell(*grid, *current))
                {
                    int32_t rows = command == grid_command_t::commit_down ? +1 : (command == grid_command_t::commit_up ? -1 : 0);
                    int32_t columns = command == grid_command_t::next_cell ? +1 : (command == grid_command_t::previous_cell ? -1 : 0);
                    return _walk_range(grid, *current, rows, columns);
                }
                // A single cell: an ordinary move, and the selection follows the caret.
                grid_command_t plain = command == grid_command_t::next_cell       ? grid_command_t::move_right
                                       : command == grid_command_t::previous_cell ? grid_command_t::move_left
                                       : command == grid_command_t::commit_down   ? grid_command_t::move_down
                                                                                  : grid_command_t::move_up;
                return grid_apply(grid, plain, navigation);
            }
            default:
                break;
            }

            // Asked once from the caret to find out **whether** it is a move or an extend, and
            // asked again from the extend cursor when it is one. Two calls through one switch
            // rather than a second switch beside it saying which commands extend - that second
            // switch is exactly the kind that drifts from the first the next time a command is
            // added.
            uint32_t from_row = grid->active_row, from_column = grid->active_column;
            _grid_target_t target = _target(*grid, command, navigation, from_row, from_column);
            if (!target.known)
            {
                return false; // an edit or a clipboard command: not this function's, and the chord routes on
            }
            if (target.extend)
            {
                _extend_cursor(*grid, &from_row, &from_column);
                target = _target(*grid, command, navigation, from_row, from_column);
            }
            if (target.row >= grid->rows.count)
            {
                target.row = from_row;
            }
            if (target.column >= grid->columns.count)
            {
                target.column = from_column;
            }
            if (target.row == from_row && target.column == from_column)
            {
                return false; // at the edge: nothing moved, so the chord is not consumed
            }
            if (target.extend)
            {
                grid_extend(grid, target.row, target.column);
                return true;
            }
            grid_set_active(grid, target.row, target.column);
            grid_select(grid, {target.row, target.row + 1, target.column, target.column + 1});
            return true;
        }

        void clear_grid(grid_t *grid)
        {
            if (!grid)
            {
                return;
            }
            list_free(&grid->selection);
            free_grid_axis(&grid->rows);
            free_grid_axis(&grid->columns);
            *grid = {};
        }
    } // namespace ui
} // namespace pyco
