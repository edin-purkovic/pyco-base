// pyco_base/src/ui/components/grid/merges.cpp - merged regions, and the one
// function every gesture asks what a merge is.
//
// A merge is pulled **once per pane per frame** for that pane's window and never per cell, sorted
// by (row, column) so the row pass walks it with a cursor - the editor's mark rule, said again,
// and for the same reason: a search per cell is a search fifteen hundred times a frame for an
// answer that is almost always "none".
//
// The rule that keeps every gesture agreeing about a merge is that there is only one of them.
// `_grid_merge_resolve` is reached by the press, by an extended range and by the arrows, so a cell
// inside a merge resolves to its anchor wherever the question is asked - which is what makes
// "pressing any part of a merge activates the same cell", "a range extended over part of one grows
// to cover it whole" and "the arrows step it in a single move" three consequences of one rule
// rather than three rules that could drift apart.

#include "internal.h"

namespace pyco
{
    namespace ui
    {
        static uint32_t _span(uint32_t span)
        {
            return span > 1u ? span : 1u; // 0 and 1 both mean "this cell only"
        }

        static bool _covers(const grid_merge_t &merge, uint32_t row, uint32_t column)
        {
            return row >= merge.row && row < merge.row + _span(merge.row_span) && column >= merge.column &&
                   column < merge.column + _span(merge.column_span);
        }

        static bool _before(const grid_merge_t &left, const grid_merge_t &right)
        {
            return left.row != right.row ? left.row < right.row : left.column < right.column;
        }

        void _grid_pull_merges(builder_t builder, const grid_options_t &options, const grid_window_t &window,
                               _grid_merges_t *out)
        {
            if (!out)
            {
                return;
            }
            *out = {};
            if (!options.merges)
            {
                return;
            }
            grid_merge_t *items = allocate_array<grid_merge_t>(allocator_temporary(), GRID_MAXIMUM_MERGES);
            uint32_t count = options.merges(options.user_data, window, items, GRID_MAXIMUM_MERGES);
            if (count > GRID_MAXIMUM_MERGES)
            {
                // The app is asked for the count it **wrote**, so one that returns more than the
                // capacity is reporting a truncation rather than a length - and a merge that is
                // not drawn is a cell that is drawn twice, which is never something to pass over
                // in silence.
                count = GRID_MAXIMUM_MERGES;
                diagnose(builder, diagnostic_kind_t::merges_truncated,
                         "grid: more merges intersect this pane than GRID_MAXIMUM_MERGES; the rest are not drawn");
            }

            // Insertion sort by (row, column): the list is a pane's worth and is very nearly
            // sorted already, since an app walking its own merge table hands them over in order.
            for (uint32_t index = 1; index < count; index++)
            {
                grid_merge_t moving = items[index];
                uint32_t place = index;
                while (place > 0 && _before(moving, items[place - 1]))
                {
                    items[place] = items[place - 1];
                    place--;
                }
                items[place] = moving;
            }

            // **Overlaps are the app's mistake and are reported rather than drawn.** Two merges
            // over one cell drawn on top of each other is a picture nobody can read and a bug
            // nobody can find; the first in sort order wins and the frame says so once.
            uint32_t kept = 0;
            bool overlapped = false;
            // The list is sorted by row, so a kept merge that **ends** before this one begins can
            // never clash with it, nor with anything after it - the cursor only ever moves
            // forward. `tallest` is what makes that sound with spans of different heights: every
            // kept merge is at most that tall, so one whose row plus that bound is at or before
            // this row is behind the sweep for good. Without it this is a comparison against every
            // merge kept so far, which at the thousand a pane may hold is half a million a frame.
            uint32_t first = 0;
            uint32_t tallest = 1;
            for (uint32_t index = 0; index < count; index++)
            {
                while (first < kept && items[first].row + tallest <= items[index].row)
                {
                    first++;
                }
                bool clashes = false;
                for (uint32_t earlier = first; earlier < kept && !clashes; earlier++)
                {
                    const grid_merge_t &other = items[earlier];
                    clashes = items[index].row < other.row + _span(other.row_span) &&
                              other.row < items[index].row + _span(items[index].row_span) &&
                              items[index].column < other.column + _span(other.column_span) &&
                              other.column < items[index].column + _span(items[index].column_span);
                }
                if (clashes)
                {
                    overlapped = true;
                    continue;
                }
                tallest = maximum(tallest, _span(items[index].row_span));
                items[kept++] = items[index];
            }
            if (overlapped)
            {
                diagnose(builder, diagnostic_kind_t::merged_cells_overlap,
                         "grid: two merges cover the same cell; the first in (row, column) order is drawn");
            }
            out->items = items;
            out->count = kept;
        }

        const grid_merge_t *_grid_merge_at(const _grid_merges_t &merges, uint32_t row, uint32_t column, uint32_t *cursor)
        {
            if (!merges.count)
            {
                return nullptr;
            }
            // The cursor is carried across a row's columns, so the walk is linear in the merges
            // rather than a search per cell. It is only ever advanced past merges that end before
            // this cell, which keeps it correct when a row is walked more than once.
            uint32_t index = cursor ? *cursor : 0;
            while (index < merges.count && merges.items[index].row + _span(merges.items[index].row_span) <= row)
            {
                index++;
            }
            if (cursor)
            {
                *cursor = index;
            }
            for (uint32_t probe = index; probe < merges.count && merges.items[probe].row <= row; probe++)
            {
                if (_covers(merges.items[probe], row, column))
                {
                    return &merges.items[probe];
                }
            }
            return nullptr;
        }

        void _grid_merge_resolve(const _grid_merges_t &merges, uint32_t *row, uint32_t *column)
        {
            if (!row || !column)
            {
                return;
            }
            uint32_t cursor = 0;
            const grid_merge_t *merge = _grid_merge_at(merges, *row, *column, &cursor);
            if (!merge)
            {
                return;
            }
            *row = merge->row;
            *column = merge->column;
        }

        void _grid_merge_advance(const grid_t &grid, const _grid_merges_t &merges, uint32_t from_row, uint32_t from_column,
                                 uint32_t *row, uint32_t *column)
        {
            if (!row || !column || !merges.count)
            {
                return;
            }
            uint32_t cursor = 0;
            const grid_merge_t *landed = _grid_merge_at(merges, *row, *column, &cursor);
            if (!landed)
            {
                return;
            }
            // **The arrows step over a merge in one move**, which is the rule a caret that moved
            // *inside* one needs: resolving to the anchor there would put the caret back where it
            // started and the arrow would do nothing at all, for ever. The step's direction is the
            // sign of what the move actually did, so a page move and a ctrl+arrow get the same
            // treatment as an arrow with no case of their own.
            if (_covers(*landed, from_row, from_column))
            {
                int32_t row_step = (*row > from_row) - (*row < from_row);
                int32_t column_step = (*column > from_column) - (*column < from_column);
                if (row_step > 0)
                {
                    *row = landed->row + _span(landed->row_span);
                }
                else if (row_step < 0)
                {
                    *row = landed->row > 0 ? landed->row - 1 : 0;
                }
                if (column_step > 0)
                {
                    *column = landed->column + _span(landed->column_span);
                }
                else if (column_step < 0)
                {
                    *column = landed->column > 0 ? landed->column - 1 : 0;
                }
                if (*row >= grid.rows.count)
                {
                    *row = grid.rows.count ? grid.rows.count - 1 : 0;
                }
                if (*column >= grid.columns.count)
                {
                    *column = grid.columns.count ? grid.columns.count - 1 : 0;
                }
            }
            // Wherever it ended up, it lands on an anchor: a caret is never inside a merge.
            _grid_merge_resolve(merges, row, column);
        }

        void _grid_declare_merges(_grid_frame_t *frame, builder_t builder, const viewport_t &viewport,
                                  const _grid_merges_t &merges, uint32_t row_first, uint32_t row_last,
                                  uint32_t column_first, uint32_t column_last, float64_t row_origin,
                                  float64_t column_origin)
        {
            grid_t *grid = frame->grid;
            float32_t zoom = frame->zoom;
            for (uint32_t index = 0; index < merges.count; index++)
            {
                const grid_merge_t &merge = merges.items[index];
                uint32_t row_end = merge.row + _span(merge.row_span);
                uint32_t column_end = merge.column + _span(merge.column_span);
                if (row_end <= row_first || merge.row > row_last || column_end <= column_first || merge.column > column_last)
                {
                    continue;
                }

                // The union of its cells, in this pane's own points. **A merge that crosses a band
                // boundary is declared in both panes and clipped by each**, which is the only
                // construction that is right for a frozen column holding half of one: the half in
                // the frozen band is pinned and the half in the scrolling band moves, and both
                // draw the same content against the same rectangle.
                float64_t top = (grid_axis_position(&grid->rows, merge.row) - row_origin) * (float64_t)zoom - viewport.offset_y;
                float64_t left = (grid_axis_position(&grid->columns, merge.column) - column_origin) * (float64_t)zoom -
                                 viewport.offset_x;
                float32_t height =
                    (float32_t)((grid_axis_position(&grid->rows, row_end) - grid_axis_position(&grid->rows, merge.row)) *
                                (float64_t)zoom);
                float32_t width = (float32_t)((grid_axis_position(&grid->columns, column_end) -
                                               grid_axis_position(&grid->columns, merge.column)) *
                                              (float64_t)zoom);
                if (width <= 0.0f || height <= 0.0f)
                {
                    continue; // every entry it covers is hidden, so the merge occupies no space
                }

                box_t box = {};
                box.id = "merge";
                // **The two halves of the key do not share bits.** Multiplying the row by 65536
                // and adding the column collides the moment a sheet has more columns than that -
                // row 0 column 65536 and row 1 column 0 are the same number - and two elements with
                // one id is a `duplicate_id` on a sheet wide enough to reach it.
                box.key = ((uint64_t)merge.row + 1ull) << 32 | ((uint64_t)merge.column + 1ull);
                box.position = position_t::absolute;
                box.offset = {(float32_t)left, (float32_t)top};
                box.width = fixed(width);
                box.height = fixed(height);
                box.overflow = overflow_t::clip;
                element_t element = begin_box(builder, box);
                render_buffer_t buffer = element_render(builder, element);

                grid_cell_t cell = {};
                if (frame->options.cell)
                {
                    frame->options.cell(frame->options.user_data, merge.row, merge.column, &cell);
                }
                rectangle_t area = {0.0f, 0.0f, width, height};
                // The ground is the row's, which is already drawn under this - but a merge covers
                // cells whose stripes disagree, so it paints its own before anything else or a
                // merged block comes out banded.
                add_rect(buffer, area, {.fill = solid(frame->tokens.surface)});
                // **A merge is a cell with a bigger rectangle**, so the anchor's own style is
                // drawn here exactly as the row pass draws a cell's - its fill under the wash and
                // its four borders over it, against the merged rectangle rather than against one
                // row of it. It was once the ground and the content alone, which
                // dropped the fill and the border of the one cell in a sheet most likely to have
                // both: a merged title block is a merge *because* it is filled and boxed.
                const grid_style_t *style = _grid_style_at(frame->options, cell.style);
                if (style && style->fill.kind != paint_kind_t::unset)
                {
                    add_rect(buffer, area, {.fill = style->fill});
                }
                bool selected = grid_selected(*grid, merge.row, merge.column);
                if (selected)
                {
                    add_rect(buffer, area,
                             {.fill = solid(frame->focused ? frame->tokens.selection : frame->tokens.selection_idle)});
                }
                if (style)
                {
                    // The neighbours' styles are not consulted: a merge's edge is against cells
                    // the row pass has already drawn, and `_edge_border`'s tie-break is about two
                    // cells of one row. The heavier of the two is still what shows, since this is
                    // drawn over them.
                    float32_t hairline = 1.0f / frame->scale;
                    _grid_draw_border(buffer, style->left, frame->tokens, 0.0f, 0.0f, height, true, hairline);
                    _grid_draw_border(buffer, style->right, frame->tokens, width - hairline, 0.0f, height, true, hairline);
                    _grid_draw_border(buffer, style->top, frame->tokens, 0.0f, 0.0f, width, false, hairline);
                    _grid_draw_border(buffer, style->bottom, frame->tokens, 0.0f, height - hairline, width, false, hairline);
                }
                _grid_draw_content(frame, builder, buffer, cell, area, area, merge.row, merge.column, selected,
                                   grid->active_row == merge.row && grid->active_column == merge.column);
                end_box(builder);
            }
        }
    } // namespace ui
} // namespace pyco
