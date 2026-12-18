// pyco_base/src/ui/components/grid/view.cpp - the shell, a virtual container per
// pane, and one element per visible row.
//
// The one property the whole file is written to hold: **everything it does per frame is a function
// of the viewport and nothing is a function of the data's size.** A million rows and a thousand
// rows declare the same elements, draw the same primitives and cost the same to scroll. Nothing
// below loops over `count` - the axis map answers every question about where an entry is in
// O(log k) over the entries an app has *resized*, and the row pass walks only what a viewport
// covers.
//
// Three units are in play and each conversion happens in exactly one place. The axis maps are in
// **sheet points** and know nothing about the zoom. The panes and the solver are in **screen
// points**, which is sheet points times the zoom. And everything an *item* reports - `pointer`,
// `rectangle`, `element_result_t` - is in **pixels**, so anything that starts there is divided by
// `ui::scale(builder)` before it is anything else.
//
// Two constructions are worth reading before the code.
//
// **The shell is the item and the panes are not.** The keyboard must belong to the grid rather
// than to a pane, because the active cell can be in any of them and the arrows have to work
// wherever it is; and the pointer must too, because a drag that begins in the body and leaves it
// - past the last row, into the frozen column - is one gesture. So the shell is a `begin_item` and
// the panes are plain `virtual_box`es inside it. Nothing is lost by that: the wheel still reaches
// a pane, because a scroll container takes the wheel without asking, and a press on a scrollbar
// thumb still goes to the thumb, because the tracks are items *descended* from the pane and the
// hit takes children over parents - it is the ancestry that decides it and not the order things
// happen to be declared in.
//
// **The geometry is recomputed and never remembered.** The band lists and the pane rectangles are
// derived from the grid's own axes, its frozen counts and the panes' live scroll offsets, so
// `grid_visible_range` and `grid_cell_rectangle` rebuild them rather than read a copy that would
// have to be kept in step with what made it. What is kept in the store is only what nothing else
// can answer: the shell's own solved size, the header extents, and the window the row pass last
// covered.

#include "internal.h"

namespace pyco
{
    namespace ui
    {

        // ---- the layout record -------------------------------------------------------------

        static state_kind_t _grid_layout_kind(context_t context)
        {
            // A kind is its name, and registering one that is already registered answers with it -
            // which is the only way a component first used in the middle of a frame can have a
            // kind at all, since it has nowhere of its own to keep one between calls.
            return register_state(context, "ui.grid.layout", sizeof(_grid_layout_t), alignof(_grid_layout_t),
                                  state_lifetime_t::while_declared);
        }

        // ---- geometry ----------------------------------------------------------------------

        // The shell's own id, which is what everything else here hangs off. It has to be **the id
        // the core will give the shell's element**, or every door that takes one names nothing:
        // `interaction` answers about no item, so the grid never has the keyboard; `element_result`
        // answers about no element, so the region is never measured; and `set_scroll_offset` writes
        // a store entry no element carries, which is swept at the end of the frame with nothing
        // reported. That last one is the trap this file was written into once - the panes went on
        // scrolling from an offset the grid thought it had set, and every fallback quietly covered
        // for it. So the id and the box that carries it are written side by side and derived the
        // same way, exactly as `code_gutter_id` and the gutter's own declaration are.
        uint64_t _grid_id_of(builder_t builder, const grid_t *grid)
        {
            return ui::id(builder, "grid", (uint64_t)(uintptr_t)grid);
        }

        uint64_t _grid_pane_id(uint64_t grid_id, _grid_band_slot_t row_slot, _grid_band_slot_t column_slot)
        {
            // The path the solve declares it at - the shell, the band strip, the pane - and not a
            // child of the shell directly: a path that skipped the strip would be an id nothing
            // carries. Keyed by the **slot** and never by the band's index in the list, because a
            // split appearing moves every index after it and an id that moved would hand the body
            // pane the header's scroll offset on the frame a person turned a split on.
            uint64_t pane = (uint64_t)row_slot * (uint64_t)_grid_band_slot_t::_count + (uint64_t)column_slot;
            return child_id(child_id(grid_id, "band", (uint64_t)row_slot + 1), "pane", pane + 1);
        }

        void _grid_geometry(grid_t *grid, uint64_t grid_id, const _grid_layout_t &layout, _grid_geometry_t *out)
        {
            if (!out)
            {
                return;
            }
            *out = {};
            if (!grid)
            {
                return;
            }
            out->zoom = layout.zoom > 0.0f ? layout.zoom : 1.0f;

            // **The header bands scale with the zoom, like everything else on the sheet.** Their
            // labels are drawn at the zoomed em - a header is a cell drawn with the band's
            // defaults and goes through the same drawing as one - so a band that kept its size
            // clipped every label above zoom 1 and left a strip of empty ground below it.
            // The layout keeps them in *sheet* points for exactly this reason: the
            // zoom is applied here, so every rebuild picks up the zoom it is rebuilding at and
            // `_grid_zoom`'s own rebuild needs to know nothing about headers.
            _grid_band_request_t down = {};
            down.frozen_leading = grid->frozen_leading_rows;
            down.frozen_trailing = grid->frozen_trailing_rows;
            down.split = grid->split_row;
            down.header = layout.column_header * out->zoom; // the column headers are a band of the *row* axis
            down.region = layout.region_height;
            down.zoom = out->zoom;
            _grid_bands(&grid->rows, down, &out->rows);

            _grid_band_request_t across = {};
            across.frozen_leading = grid->frozen_leading_columns;
            across.frozen_trailing = grid->frozen_trailing_columns;
            across.split = grid->split_column;
            across.header = layout.row_header * out->zoom;
            across.region = layout.region_width;
            across.zoom = out->zoom;
            _grid_bands(&grid->columns, across, &out->columns);

            _grid_panes(out->rows, out->columns, &out->panes);
            for (uint32_t pane = 0; pane < out->panes.count; pane++)
            {
                const _grid_pane_t &current = out->panes.panes[pane];
                out->pane_ids[pane] = _grid_pane_id(grid_id, out->rows.bands[current.row_band].slot,
                                                    out->columns.bands[current.column_band].slot);
            }
        }

        // Where a band's content coordinates begin, in **sheet points**. A scrolling band after a
        // frozen one does not start at the axis's origin, and neither does a trailing pinned band,
        // so every band answers this the same way and the row pass needs no case for either.
        float64_t _band_origin(grid_axis_t *axis, const _grid_band_t &band)
        {
            return band.end > band.begin ? grid_axis_position(axis, band.begin) : 0.0;
        }

        // ---- the selection, by row ---------------------------------------------------------

        uint32_t _grid_row_spans(const grid_t &grid, uint32_t row, uint32_t first, uint32_t last,
                                 grid_range_t *out, uint32_t capacity)
        {
            if (!out || !capacity || first > last)
            {
                return 0;
            }
            uint32_t count = 0;
            for (uint32_t index = 0; index < grid.selection.length && count < capacity; index++)
            {
                const grid_range_t &range = grid.selection.data[index];
                uint32_t row_end = range.row_end == GRID_ALL ? grid.rows.count : range.row_end;
                if (row < range.row_begin || row >= row_end)
                {
                    continue;
                }
                uint32_t begin = range.column_begin;
                uint32_t end = range.column_end == GRID_ALL ? grid.columns.count : range.column_end;
                if (begin < first)
                {
                    begin = first;
                }
                if (end > last + 1)
                {
                    end = last + 1;
                }
                if (begin >= end)
                {
                    continue;
                }
                out[count++] = {row, row + 1, begin, end};
            }

            // Sorted and merged, so that the wash is one rectangle per run rather than one per
            // cell, and so that a cell never asks the range list about itself: per cell that is
            // O(cells x ranges), which at a screenful and a hundred ranges is 384 000 tests a
            // frame for an answer that is a handful of rectangles.
            for (uint32_t index = 1; index < count; index++)
            {
                grid_range_t moving = out[index];
                uint32_t place = index;
                while (place > 0 && out[place - 1].column_begin > moving.column_begin)
                {
                    out[place] = out[place - 1];
                    place--;
                }
                out[place] = moving;
            }
            uint32_t merged = 0;
            for (uint32_t index = 0; index < count; index++)
            {
                if (merged && out[index].column_begin <= out[merged - 1].column_end)
                {
                    if (out[index].column_end > out[merged - 1].column_end)
                    {
                        out[merged - 1].column_end = out[index].column_end;
                    }
                    continue;
                }
                out[merged++] = out[index];
            }
            return merged;
        }

        // ---- the frame -------------------------------------------------------------------

        // ---- the row pass ------------------------------------------------------------------

        // What a band shows of its axis, given where it is scrolled to. A frozen or a header band
        // shows exactly its own range - the cap is what makes that true, so there is no case here
        // for a band that owns more than it can draw.
        bool _band_window(grid_axis_t *axis, const _grid_band_t &band, float64_t offset, float32_t viewport,
                          float32_t zoom, uint32_t *first, uint32_t *last)
        {
            if (band.end <= band.begin)
            {
                return false;
            }
            if (!band.scrolls)
            {
                *first = band.begin;
                *last = band.end - 1;
                return true;
            }
            float64_t origin = _band_origin(axis, band);
            float64_t from = origin + offset / (float64_t)zoom;
            float64_t to = from + (float64_t)viewport / (float64_t)zoom;
            if (!grid_axis_range(axis, from, to, first, last))
            {
                return false;
            }
            // **The band's range is the authority**, and it is applied before the slack rather than
            // beside it. A scrolling band after a freeze starts part-way down the axis, so the
            // span a viewport covers can reach past either of its ends - and once it is clamped to
            // the band the slack is a second clamp of exactly the same shape, so a pane can never
            // draw an entry another band owns.
            if (*last < band.begin || *first >= band.end)
            {
                return false; // none of this band is in view
            }
            uint32_t begin = *first > band.begin ? *first : band.begin;
            uint32_t end = *last + 1 < band.end ? *last + 1 : band.end; // exclusive, for the arithmetic

            // The slack is what stops a scroll of one entry from re-pulling the whole viewport.
            *first = begin - band.begin > GRID_SLACK ? begin - GRID_SLACK : band.begin;
            *last = (end + GRID_SLACK < band.end ? end + GRID_SLACK : band.end) - 1;
            return true;
        }

        // The active cell's outline: one absolute element over the rows and declared **after**
        // them, because it may cross several and, once merges land, may cover one. It is drawn
        // whether or not the grid has the keyboard - it is the grid's caret and a person has to be
        // able to see where they were - and what changes when the keyboard is elsewhere is the
        // selection's wash, exactly as every spreadsheet does it.
        static void _declare_active(_grid_frame_t *frame, builder_t builder, const _grid_band_t &row_band,
                                    const _grid_band_t &column_band, const viewport_t &viewport, float64_t row_origin,
                                    float64_t column_origin)
        {
            grid_t *grid = frame->grid;
            if (grid->active_row < row_band.begin || grid->active_row >= row_band.end)
            {
                return;
            }
            if (grid->active_column < column_band.begin || grid->active_column >= column_band.end)
            {
                return;
            }
            float32_t zoom = frame->zoom;
            float32_t width = grid_axis_size(grid->columns, grid->active_column) * zoom;
            float32_t height = grid_axis_size(grid->rows, grid->active_row) * zoom;
            if (width <= 0.0f || height <= 0.0f)
            {
                return;
            }
            float64_t left =
                (grid_axis_position(&grid->columns, grid->active_column) - column_origin) * (float64_t)zoom - viewport.offset_x;
            float64_t top =
                (grid_axis_position(&grid->rows, grid->active_row) - row_origin) * (float64_t)zoom - viewport.offset_y;

            box_t box = {};
            box.id = "active";
            box.position = position_t::absolute;
            box.offset = {(float32_t)left, (float32_t)top};
            box.width = fixed(width);
            box.height = fixed(height);
            element_t element = begin_box(builder, box);
            render_buffer_t buffer = element_render(builder, element);
            add_rect(buffer, {0.0f, 0.0f, width, height},
                     {.border = solid(frame->tokens.active_outline), .border_width = points(GRID_ACTIVE_OUTLINE)});
            end_box(builder);
        }

        // **The selection's own border**, one rectangle's worth of edges per range, drawn over the
        // rows exactly as the active cell's outline is and for the same reason: a range crosses
        // rows, and a row's own buffer can only draw its own slice of it.
        //
        // It is **not** an absolute element the size of the range, which is what the active cell's
        // outline can afford to be: a range may be a whole column of a million-row sheet, and an
        // element twenty-four million points tall is a float32 whose last two points are noise.
        // The arithmetic is in float64 and every edge is tested against the viewport before it is
        // narrowed, so a range larger than the screen draws the edges that are on it and none of
        // the ones that are not - which is also what makes a range clipped by a band come out
        // right, its far edge simply being a coordinate this pane has no room for.
        bool _grid_selection_box(grid_t *grid, const _grid_band_t &row_band, const _grid_band_t &column_band, float32_t zoom,
                                 float64_t row_offset, float64_t column_offset, rectangle_t *out)
        {
            if (!grid || !out)
            {
                return false;
            }
            if (row_band.kind == _grid_band_kind_t::header || column_band.kind == _grid_band_kind_t::header)
            {
                return false;
            }
            // **Or the active cell, when there is no range.** A grid always has a caret and every
            // spreadsheet puts the handle on it from the first click - and the border a drag of it
            // grabs is the active cell's own outline, which is drawn there whether a range exists
            // or not. Asking about the selection alone made both the handle and the move
            // unreachable in the commonest state a sheet is ever in.
            grid_range_t bounds = grid->selection.length
                                      ? grid_selection_bounds(*grid)
                                      : grid_range_t{grid->active_row, grid->active_row + 1, grid->active_column,
                                                     grid->active_column + 1};
            if (bounds.row_begin >= grid->rows.count || bounds.column_begin >= grid->columns.count)
            {
                return false;
            }
            float64_t row_origin = grid_axis_position(&grid->rows, row_band.begin);
            float64_t column_origin = grid_axis_position(&grid->columns, column_band.begin);
            float64_t top = (grid_axis_position(&grid->rows, bounds.row_begin) - row_origin) * (float64_t)zoom - row_offset;
            float64_t bottom = (grid_axis_position(&grid->rows, bounds.row_end) - row_origin) * (float64_t)zoom - row_offset;
            float64_t left =
                (grid_axis_position(&grid->columns, bounds.column_begin) - column_origin) * (float64_t)zoom - column_offset;
            float64_t right =
                (grid_axis_position(&grid->columns, bounds.column_end) - column_origin) * (float64_t)zoom - column_offset;
            *out = {(float32_t)left, (float32_t)top, (float32_t)(right - left), (float32_t)(bottom - top)};
            return out->width > 0.0f && out->height > 0.0f;
        }

        rectangle_t _grid_fill_handle_box(const rectangle_t &selection)
        {
            float32_t handle = GRID_FILL_HANDLE;
            return {selection.x + selection.width - handle * 0.5f, selection.y + selection.height - handle * 0.5f, handle,
                    handle};
        }

        static void _declare_selection_border(_grid_frame_t *frame, builder_t builder, const _grid_band_t &row_band,
                                              const _grid_band_t &column_band, const viewport_t &viewport,
                                              float64_t row_origin, float64_t column_origin)
        {
            grid_t *grid = frame->grid;
            // No early return on an empty selection: the loop below then draws nothing, which is
            // right - the active cell's own outline is `_declare_active`'s - while the **handle**
            // past it still has to be drawn, since it sits on the caret as much as on a range.
            float32_t zoom = frame->zoom;
            float32_t weight = GRID_ACTIVE_OUTLINE;
            // The same weight and the same paint as the caret's own outline, because they are the
            // same idea drawn at two sizes - a single-cell selection is the active cell, and the
            // two rectangles then coincide exactly rather than framing each other.
            style_t edge = {.fill = solid(frame->tokens.active_outline)};

            box_t box = {};
            box.id = "selection border";
            box.position = position_t::absolute;
            box.width = fixed(viewport.size.x);
            box.height = fixed(viewport.size.y);
            element_t element = begin_box(builder, box);
            render_buffer_t buffer = element_render(builder, element);
            for (uint32_t index = 0; index < grid->selection.length; index++)
            {
                const grid_range_t &range = grid->selection.data[index];
                uint32_t row_end = range.row_end == GRID_ALL ? grid->rows.count : range.row_end;
                uint32_t column_end = range.column_end == GRID_ALL ? grid->columns.count : range.column_end;
                if (range.row_begin >= row_end || range.column_begin >= column_end)
                {
                    continue;
                }
                // Clamped to the band before the axis is asked, or a range that says GRID_ALL
                // walks the prefix sum to the end of a million rows for a number the viewport
                // cannot hold anyway. The clamp is what keeps the cost the viewport's.
                uint32_t top_row = range.row_begin > row_band.begin ? range.row_begin : row_band.begin;
                uint32_t bottom_row = row_end < row_band.end ? row_end : row_band.end;
                uint32_t left_column = range.column_begin > column_band.begin ? range.column_begin : column_band.begin;
                uint32_t right_column = column_end < column_band.end ? column_end : column_band.end;
                if (top_row >= bottom_row || left_column >= right_column)
                {
                    continue; // this pane's bands hold no part of the range
                }
                float64_t top = (grid_axis_position(&grid->rows, top_row) - row_origin) * (float64_t)zoom - viewport.offset_y;
                float64_t bottom =
                    (grid_axis_position(&grid->rows, bottom_row) - row_origin) * (float64_t)zoom - viewport.offset_y;
                float64_t left =
                    (grid_axis_position(&grid->columns, left_column) - column_origin) * (float64_t)zoom - viewport.offset_x;
                float64_t right =
                    (grid_axis_position(&grid->columns, right_column) - column_origin) * (float64_t)zoom - viewport.offset_x;
                if (bottom <= 0.0 || top >= (float64_t)viewport.size.y || right <= 0.0 || left >= (float64_t)viewport.size.x)
                {
                    continue;
                }
                // The span each pair of edges is drawn over, cut to the viewport: an edge is only
                // ever a few hundred points long however far the range runs.
                float32_t cut_top = (float32_t)(top < 0.0 ? 0.0 : top);
                float32_t cut_bottom = (float32_t)(bottom > (float64_t)viewport.size.y ? (float64_t)viewport.size.y : bottom);
                float32_t cut_left = (float32_t)(left < 0.0 ? 0.0 : left);
                float32_t cut_right = (float32_t)(right > (float64_t)viewport.size.x ? (float64_t)viewport.size.x : right);
                // **Drawn inside the range**, like every border in the library and unlike a focus
                // ring: half of it outside would sit on the neighbouring cell's text.
                if (top >= 0.0)
                {
                    add_rect(buffer, {cut_left, (float32_t)top, cut_right - cut_left, weight}, edge);
                }
                if (bottom <= (float64_t)viewport.size.y)
                {
                    add_rect(buffer, {cut_left, (float32_t)bottom - weight, cut_right - cut_left, weight}, edge);
                }
                if (left >= 0.0)
                {
                    add_rect(buffer, {(float32_t)left, cut_top, weight, cut_bottom - cut_top}, edge);
                }
                if (right <= (float64_t)viewport.size.x)
                {
                    add_rect(buffer, {(float32_t)right - weight, cut_top, weight, cut_bottom - cut_top}, edge);
                }
            }

            // **The fill handle**, on the whole selection's bottom-right corner and in the one pane
            // that corner falls in. Everything about it existed before it was ever drawn - the hit
            // zone, the drag, the `fill_requested` event and `theme_t::grid.fill_handle` - so the
            // component was shipping a gesture a person could only find by accident, which is worse
            // than not having it at all. It is the grid's and not an app's for
            // the reason the border above it is: the corner is a coordinate this pane may have no
            // room for, and working that out means the band clamp and the float64 arithmetic again.
            //
            // Drawn **over** the border and with a ring of the surface under it, which is how every
            // spreadsheet draws it: a square of the accent alone sitting on a gridline at the exact
            // corner of two cells has no edge a person can see. Not on a read-only grid - a fill
            // changes data, and `read_only` means nothing the grid does changes the data - and not
            // while an editor is open over the cell.
            // **What a fill or a move in flight would take**, outlined over the panes: a gesture
            // that changes a range and shows nothing until it is let go asks a person to hold a
            // rectangle in their head while they drag it, and nothing in this component drew one
            // although it was asked for from the start. Drawn in the
            // selection's own paint at half weight - it is what the selection is *about to* be,
            // not a second kind of thing - and from the very range the release will report.
            if (frame->preview)
            {
                const grid_range_t &want = frame->preview_range;
                uint32_t top_row = want.row_begin > row_band.begin ? want.row_begin : row_band.begin;
                uint32_t bottom_row = want.row_end < row_band.end ? want.row_end : row_band.end;
                uint32_t left_column = want.column_begin > column_band.begin ? want.column_begin : column_band.begin;
                uint32_t right_column = want.column_end < column_band.end ? want.column_end : column_band.end;
                if (top_row < bottom_row && left_column < right_column)
                {
                    float64_t top =
                        (grid_axis_position(&grid->rows, top_row) - row_origin) * (float64_t)zoom - viewport.offset_y;
                    float64_t bottom =
                        (grid_axis_position(&grid->rows, bottom_row) - row_origin) * (float64_t)zoom - viewport.offset_y;
                    float64_t left = (grid_axis_position(&grid->columns, left_column) - column_origin) * (float64_t)zoom -
                                     viewport.offset_x;
                    float64_t right = (grid_axis_position(&grid->columns, right_column) - column_origin) * (float64_t)zoom -
                                      viewport.offset_x;
                    if (!(bottom <= 0.0 || top >= (float64_t)viewport.size.y || right <= 0.0 ||
                          left >= (float64_t)viewport.size.x))
                    {
                        float32_t thin = GRID_PREVIEW_OUTLINE;
                        float32_t cut_top = (float32_t)(top < 0.0 ? 0.0 : top);
                        float32_t cut_bottom =
                            (float32_t)(bottom > (float64_t)viewport.size.y ? (float64_t)viewport.size.y : bottom);
                        float32_t cut_left = (float32_t)(left < 0.0 ? 0.0 : left);
                        float32_t cut_right =
                            (float32_t)(right > (float64_t)viewport.size.x ? (float64_t)viewport.size.x : right);
                        if (top >= 0.0)
                        {
                            add_rect(buffer, {cut_left, (float32_t)top, cut_right - cut_left, thin}, edge);
                        }
                        if (bottom <= (float64_t)viewport.size.y)
                        {
                            add_rect(buffer, {cut_left, (float32_t)bottom - thin, cut_right - cut_left, thin}, edge);
                        }
                        if (left >= 0.0)
                        {
                            add_rect(buffer, {(float32_t)left, cut_top, thin, cut_bottom - cut_top}, edge);
                        }
                        if (right <= (float64_t)viewport.size.x)
                        {
                            add_rect(buffer, {(float32_t)right - thin, cut_top, thin, cut_bottom - cut_top}, edge);
                        }
                    }
                }
            }

            // ...and the handle is not drawn under a drag of its own: it would sit inside the very
            // preview it produced, and there is nothing to grab while something is already held.
            rectangle_t box_selection = {};
            if (!frame->options.read_only && !grid->_editing && !frame->preview &&
                _grid_selection_box(grid, row_band, column_band, zoom, viewport.offset_y, viewport.offset_x, &box_selection))
            {
                rectangle_t handle = _grid_fill_handle_box(box_selection);
                if (handle.x >= 0.0f && handle.y >= 0.0f && handle.x + handle.width <= viewport.size.x &&
                    handle.y + handle.height <= viewport.size.y)
                {
                    float32_t ring = GRID_FILL_HANDLE_RING;
                    add_rect(buffer,
                             {handle.x - ring, handle.y - ring, handle.width + ring * 2.0f, handle.height + ring * 2.0f},
                             {.fill = solid(frame->tokens.surface)});
                    add_rect(buffer, handle, {.fill = solid(frame->tokens.fill_handle)});
                }
            }
            end_box(builder);
        }

        // One frozen boundary, if this pane has one on either edge of its band: a hairline, and -
        // **when the band is scrolled away from its own start** - a short shadow falling onto the
        // scrolling side of it. The shadow is the cue that says "there is more over there, and
        // this part is pinned", and it is the half that distinguishes a frozen column from a
        // drawn rule: a seam with nothing scrolled under it needs no shadow, because nothing is
        // hidden behind the pinned band yet. Excel, Sheets and Numbers all draw exactly this.
        //
        // Drawn by the pane on the **scrolling** side into its own buffer, so it follows that
        // pane's clip and costs nothing where there is no frozen band.
        static void _seam(_grid_frame_t *frame, builder_t builder, uint32_t index, const _grid_bands_t &bands,
                          const _grid_band_t &band, bool across, const viewport_t &viewport, float32_t hairline,
                          float64_t offset_along)
        {
            if (!band.scrolls)
            {
                return;
            }
            bool leading = index > 0 && bands.bands[index - 1].kind == _grid_band_kind_t::frozen;
            bool trailing = index + 1 < bands.count && bands.bands[index + 1].kind == _grid_band_kind_t::frozen;
            // A trailing pin hides what is *after* the band, so its shadow shows while there is
            // still content to scroll to; a leading one hides what is before it, so its shadow
            // shows once anything has been scrolled past.
            float64_t limit = band.content * (float64_t)frame->zoom - (float64_t)band.extent;
            bool scrolled_from_start = offset_along > 0.5;
            bool scrolled_from_end = limit > 0.5 && offset_along < limit - 0.5;
            for (uint32_t edge = 0; edge < 2; edge++)
            {
                if (!(edge == 0 ? leading : trailing))
                {
                    continue;
                }
                float32_t along = across ? viewport.size.x : viewport.size.y;
                float32_t place = edge == 0 ? 0.0f : along - hairline;
                box_t seam = {};
                seam.id = across ? "column seam" : "row seam";
                seam.key = (uint64_t)edge + 1;
                seam.position = position_t::absolute;
                // The shadow falls **into** this pane, so the element is the hairline plus the
                // shadow's depth and stands at the hairline's own edge.
                float32_t depth = GRID_SEAM_SHADOW;
                bool shows = (edge == 0 ? scrolled_from_start : scrolled_from_end) && frame->tokens.band_shadow.a > 0.0f;
                float32_t thickness = shows ? hairline + depth : hairline;
                float32_t from = edge == 0 ? place : place - (thickness - hairline);
                seam.offset = across ? vector2_t{from, 0.0f} : vector2_t{0.0f, from};
                seam.width = across ? fixed(thickness) : fixed(viewport.size.x);
                seam.height = across ? fixed(viewport.size.y) : fixed(thickness);
                element_t element = begin_box(builder, seam);
                render_buffer_t buffer = element_render(builder, element);
                if (shows)
                {
                    // Opaque against the seam and transparent at its far end, so the gradient runs
                    // the way the light would: `gradient`'s start and end are fractions of the
                    // rectangle it fills, which is the whole of the shadow's own box.
                    color_t dark = frame->tokens.band_shadow;
                    color_t clear = {dark.r, dark.g, dark.b, 0.0f};
                    rectangle_t area = across ? rectangle_t{edge == 0 ? hairline : 0.0f, 0.0f, depth, viewport.size.y}
                                              : rectangle_t{0.0f, edge == 0 ? hairline : 0.0f, viewport.size.x, depth};
                    vector2_t start = across ? vector2_t{edge == 0 ? 0.0f : 1.0f, 0.0f} : vector2_t{0.0f, edge == 0 ? 0.0f : 1.0f};
                    vector2_t stop = across ? vector2_t{edge == 0 ? 1.0f : 0.0f, 0.0f} : vector2_t{0.0f, edge == 0 ? 1.0f : 0.0f};
                    add_rect(buffer, area, {.fill = gradient(dark, clear, start, stop)});
                }
                add_rect(buffer,
                         across ? rectangle_t{edge == 0 ? 0.0f : thickness - hairline, 0.0f, hairline, viewport.size.y}
                                : rectangle_t{0.0f, edge == 0 ? 0.0f : thickness - hairline, viewport.size.x, hairline},
                         {.fill = solid(frame->tokens.band_seam)});
                end_box(builder);
            }
        }

        static void _grid_pane_declare(void *user_data, builder_t builder, const viewport_t &viewport)
        {
            _grid_pane_context_t *context = (_grid_pane_context_t *)user_data;
            _grid_frame_t *frame = context->frame;
            grid_t *grid = frame->grid;
            const _grid_pane_t &pane = frame->geometry.panes.panes[context->pane];
            const _grid_band_t &row_band = frame->geometry.rows.bands[pane.row_band];
            const _grid_band_t &column_band = frame->geometry.columns.bands[pane.column_band];

            // A header band holds no entries of its own axis, so a pane on one draws headers and
            // never rows - the labels, the sort marks and the resize strips.
            if (row_band.kind == _grid_band_kind_t::header || column_band.kind == _grid_band_kind_t::header)
            {
                _grid_declare_headers(frame, builder, context->pane, viewport);
                return;
            }

            uint32_t row_first = 0, row_last = 0, column_first = 0, column_last = 0;
            if (!_band_window(&grid->rows, row_band, viewport.offset_y, viewport.size.y, frame->zoom, &row_first, &row_last))
            {
                return;
            }
            if (!_band_window(&grid->columns, column_band, viewport.offset_x, viewport.size.x, frame->zoom, &column_first,
                              &column_last))
            {
                return;
            }

            // What this pane covers, folded into the frame's window. The app's `prepare` is handed
            // the union of every pane once, at the top of the frame, from the same arithmetic -
            // this is what makes `grid_visible_range` exact once the frame has been solved.
            if (!frame->window_known)
            {
                frame->window = {row_first, row_last + 1, column_first, column_last + 1};
                frame->window_known = true;
            }
            else
            {
                frame->window.row_begin = minimum(frame->window.row_begin, row_first);
                frame->window.row_end = maximum(frame->window.row_end, row_last + 1);
                frame->window.column_begin = minimum(frame->window.column_begin, column_first);
                frame->window.column_end = maximum(frame->window.column_end, column_last + 1);
            }

            float64_t row_origin = _band_origin(&grid->rows, row_band);
            float64_t column_origin = _band_origin(&grid->columns, column_band);

            // The frame's one merge list, walked with a cursor by every row and never searched
            // per cell.
            const _grid_merges_t &merges = frame->merges;

            // **Stepped through the visible entries and never index by index.** A window is a
            // range of indices and a filter hides a run inside it, so `row++` made this loop a
            // function of the filter's length rather than of the viewport's - a quarter of a
            // million iterations for the twenty-six rows on screen.
            for (uint32_t row = _axis_visible_from(&grid->rows, row_first); row <= row_last;
                 row = _axis_visible_from(&grid->rows, row + 1))
            {
                _grid_declare_row(frame, builder, viewport, row, column_first, column_last, row_origin, column_origin, merges);
            }
            // The merges themselves, **after** the rows: a merge spanning rows cannot live in one
            // row's buffer, so each is its own absolute element over them with the anchor cell's
            // content drawn against the merged rectangle - which is what makes vertical centring
            // and spill about the merge rather than about one of its rows.
            _grid_declare_merges(frame, builder, viewport, merges, row_first, row_last, column_first, column_last, row_origin,
                                 column_origin);
            // The range's border first and the caret's outline over it: where a single cell is
            // both, the caret is what a person is looking for.
            _declare_selection_border(frame, builder, row_band, column_band, viewport, row_origin, column_origin);
            _declare_active(frame, builder, row_band, column_band, viewport, row_origin, column_origin);

            // What an app draws over the whole pane, on top of everything the grid drew and under
            // nothing: a floating object, a precedent arrow, a marquee of its own.
            if (frame->options.overlay)
            {
                box_t over = {};
                over.id = "overlay";
                over.position = position_t::absolute;
                over.width = fixed(viewport.size.x);
                over.height = fixed(viewport.size.y);
                element_t element = begin_box(builder, over);
                grid_projection_t projection = {viewport.offset_x, viewport.offset_y, frame->zoom, {0.0f, 0.0f, viewport.size.x, viewport.size.y}};
                frame->options.overlay(frame->options.user_data, builder, element_render(builder, element), projection);
                end_box(builder);
            }

            // The seams: the frozen boundaries, drawn by the pane on the **scrolling** side into
            // its own buffer, so each follows that pane's clip and costs nothing where there is no
            // frozen band. A scrolling band can abut one on either side - a leading freeze and a
            // trailing pin are the same band kind, which is the whole reason the band list exists
            // - so both edges are asked about rather than only the one a leading freeze produces.
            // The hairline is `theme_t::grid.band_seam`; the shadow that falls from it once the
            // band is scrolled away from its start is derived from that, and is what makes a
            // freeze read as pinned rather than as a line somebody drew.
            float32_t hairline = 1.0f / frame->scale;
            _seam(frame, builder, pane.row_band, frame->geometry.rows, row_band, false, viewport, hairline,
                  (float64_t)viewport.offset_y);
            _seam(frame, builder, pane.column_band, frame->geometry.columns, column_band, true, viewport, hairline,
                  (float64_t)viewport.offset_x);
        }

        // ---- the band offsets ----------------------------------------------------------------
        //
        // Two panes over one scrolling band must share that band's offset, or the frozen column
        // drifts away from the rows beside it. Each pane has an offset of its own in the store, so
        // the grid reconciles them once a frame before anything is declared: the pane whose value
        // differs from what the grid last wrote is the one the input moved - the wheel, a thumb, a
        // keyboard page - and its value becomes the band's, which is then written back onto every
        // pane over that band. If none differs the band keeps its value; if two do, the first in
        // pane order wins, which makes the case deterministic rather than arbitrary.
        //
        // This is the table's header mirroring generalised from one strip to a band list, and it
        // is why `grid_reveal` writes the *band's* value and not a pane's.
        //
        // A pane's value can also differ because **the solve clamped it** - the content shrank
        // under a stale offset - and adopting it is then exactly right: the band should take the
        // clamped value too. The clamp is written back only when it actually moved the offset, so
        // nothing creeps here at a scale that is not a power of two.
        static void _reconcile_axis(builder_t builder, const _grid_geometry_t &geometry, _grid_layout_t *layout, bool rows_axis)
        {
            const _grid_bands_t &bands = rows_axis ? geometry.rows : geometry.columns;
            float64_t *stored = rows_axis ? layout->row_offsets : layout->column_offsets;
            for (uint32_t band = 0; band < bands.count; band++)
            {
                uint32_t slot = (uint32_t)bands.bands[band].slot;
                if (!bands.bands[band].scrolls)
                {
                    stored[slot] = 0.0;
                    continue;
                }
                float64_t adopted = stored[slot];
                bool moved = false;
                for (uint32_t pane = 0; pane < geometry.panes.count; pane++)
                {
                    uint32_t on_axis = rows_axis ? geometry.panes.panes[pane].row_band : geometry.panes.panes[pane].column_band;
                    if (on_axis != band)
                    {
                        continue;
                    }
                    // **A pane that was not declared last frame has no offset of its own**, and
                    // asking the store for one answers 0 - which the comparison below would read
                    // as "the input moved this pane to the top". It is not input; it is a pane
                    // that has only just appeared, and every way a band list grows produces one:
                    // turning a freeze on, turning a split on, a header strip switched back. Each
                    // of those would have snapped the band it appeared in to the first row. A pane
                    // with no history takes the band's value in the write-back below like every
                    // other, and says nothing about what that value should be.
                    if (!element_result(builder, geometry.pane_ids[pane]).present)
                    {
                        continue;
                    }
                    scroll_offset_t offset = scroll_offset(builder, geometry.pane_ids[pane]);
                    float64_t value = rows_axis ? offset.y : offset.x;
                    float64_t difference = value - stored[slot];
                    if (!moved && (difference > 0.001 || difference < -0.001))
                    {
                        adopted = value;
                        moved = true;
                    }
                }
                stored[slot] = adopted;
                for (uint32_t pane = 0; pane < geometry.panes.count; pane++)
                {
                    uint32_t on_axis = rows_axis ? geometry.panes.panes[pane].row_band : geometry.panes.panes[pane].column_band;
                    if (on_axis != band)
                    {
                        continue;
                    }
                    // Read back before writing, so that reconciling one axis does not undo what
                    // the other just wrote: `set_scroll_offset` takes both numbers at once.
                    scroll_offset_t offset = scroll_offset(builder, geometry.pane_ids[pane]);
                    float64_t was = rows_axis ? offset.y : offset.x;
                    if (was == adopted)
                    {
                        // **Nothing to say, so nothing is written.** A direct write is the core's
                        // word for "somebody is saying where this container *is*" and it cancels an
                        // eased scroll - so a `smooth_reveal` died one frame in, every pane over
                        // the band having its own animation cancelled by a reconcile that was
                        // writing back the very number it had just read. Every pane over a band
                        // eases in lockstep, from the same start to the same target on the same
                        // clock, so they all already agree and none of them is written.
                        continue;
                    }
                    if (rows_axis)
                    {
                        offset.y = adopted;
                    }
                    else
                    {
                        offset.x = adopted;
                    }
                    set_scroll_offset(builder, geometry.pane_ids[pane], offset);
                }
            }
        }

        // Where one axis wants its band scrolled to for `index` to be in view, and false when it
        // is already there. The margin is the **keyboard's**: a cell the arrows walked to the edge
        // is kept GRID_REVEAL_MARGIN entries clear of it, and a cell the pointer pressed is where
        // the pointer is and needs none - or the content slides under a button that is still held
        // and the frames after it read as a drag over the rows going past.
        //
        // **It writes nothing.** Both axes are settled first and written together below, because
        // `scroll_to` takes both numbers at once and eases both: asking it once per axis restarts
        // the clock of the axis the second call did not mean to move, which is the "two axes are
        // two legs and want two clocks" trap said from the caller's side of it.
        static bool _reveal_offset(const _grid_geometry_t &geometry, const _grid_layout_t &layout, grid_axis_t *axis,
                                   bool rows_axis, uint32_t index, bool margin, uint32_t *out_band, float64_t *out_offset)
        {
            const _grid_bands_t &bands = rows_axis ? geometry.rows : geometry.columns;
            const float64_t *stored = rows_axis ? layout.row_offsets : layout.column_offsets;
            float32_t zoom = geometry.zoom;
            for (uint32_t band = 0; band < bands.count; band++)
            {
                const _grid_band_t &current = bands.bands[band];
                if (!current.scrolls || index < current.begin || index >= current.end)
                {
                    continue; // a frozen band is always showing its entries: nothing to scroll
                }
                uint32_t slot = (uint32_t)current.slot;
                float64_t origin = grid_axis_position(axis, current.begin);
                float64_t top = (grid_axis_position(axis, index) - origin) * (float64_t)zoom;
                float64_t bottom = top + (float64_t)grid_axis_size(*axis, index) * (float64_t)zoom;

                // The clearance, measured in the entries either side rather than in a default
                // size, so that a run of short rows and a run of tall ones both keep one entry.
                float64_t before = 0.0, after = 0.0;
                if (margin)
                {
                    uint32_t lead = index > current.begin + GRID_REVEAL_MARGIN ? index - GRID_REVEAL_MARGIN : current.begin;
                    uint32_t trail = index + 1 + GRID_REVEAL_MARGIN < current.end ? index + 1 + GRID_REVEAL_MARGIN : current.end;
                    before = (grid_axis_position(axis, index) - grid_axis_position(axis, lead)) * (float64_t)zoom;
                    after = (grid_axis_position(axis, trail) - grid_axis_position(axis, index + 1)) * (float64_t)zoom;
                }

                float64_t offset = stored[slot];
                if (top - before < offset)
                {
                    offset = top - before;
                }
                else if (bottom + after > offset + (float64_t)current.extent)
                {
                    offset = bottom + after - (float64_t)current.extent;
                }
                float64_t limit = current.content * (float64_t)zoom - (float64_t)current.extent;
                if (offset > limit)
                {
                    offset = limit;
                }
                if (offset < 0.0)
                {
                    offset = 0.0;
                }
                *out_band = band;
                *out_offset = offset;
                // **Reveal only when the thing moved**: the wheel and the thumb are the person's,
                // and a grid that scrolled itself back to the active cell every frame could not be
                // read past it.
                return offset != stored[slot];
                // The first scrolling band that holds it; under a split the other follows its own
                // offset.
            }
            return false;
        }

        // One cell brought into view, on both axes at once.
        static void _grid_reveal_cell(builder_t builder, const _grid_geometry_t &geometry, _grid_layout_t *layout,
                                      grid_t *grid, uint32_t row, uint32_t column, bool margin, bool smooth)
        {
            uint32_t row_band = 0, column_band = 0;
            float64_t row_offset = 0.0, column_offset = 0.0;
            bool moves_rows = _reveal_offset(geometry, *layout, &grid->rows, true, row, margin, &row_band, &row_offset);
            bool moves_columns =
                _reveal_offset(geometry, *layout, &grid->columns, false, column, margin, &column_band, &column_offset);
            if (!moves_rows && !moves_columns)
            {
                return;
            }
            // **The band's value is where the panes *are*, not where they are going.** An
            // immediate write puts them there in this frame's solve, so the record says so; an
            // eased one leaves them where they were and the reconcile follows the ease frame by
            // frame, which is the same thing a wheel does.
            if (!smooth)
            {
                if (moves_rows)
                {
                    layout->row_offsets[(uint32_t)geometry.rows.bands[row_band].slot] = row_offset;
                }
                if (moves_columns)
                {
                    layout->column_offsets[(uint32_t)geometry.columns.bands[column_band].slot] = column_offset;
                }
            }
            for (uint32_t pane = 0; pane < geometry.panes.count; pane++)
            {
                const _grid_pane_t &current = geometry.panes.panes[pane];
                bool takes_rows = moves_rows && current.row_band == row_band;
                bool takes_columns = moves_columns && current.column_band == column_band;
                if (!takes_rows && !takes_columns)
                {
                    continue;
                }
                // Read back before writing, so that one axis's reveal does not undo the other's:
                // both doors below take the two numbers at once.
                scroll_offset_t value = scroll_offset(builder, geometry.pane_ids[pane]);
                scroll_offset_t was = value;
                if (takes_rows)
                {
                    value.y = row_offset;
                }
                if (takes_columns)
                {
                    value.x = column_offset;
                }
                if (value.x == was.x && value.y == was.y)
                {
                    continue; // already there, and a write would cancel an ease for nothing
                }
                if (smooth)
                {
                    // **The eased form, and it inherits `scroll_to`'s own rule**: any input on
                    // that container cancels it on the frame the input arrives, which is what a
                    // wheel or a thumb during a long jump has to mean.
                    scroll_to(builder, geometry.pane_ids[pane], value);
                    continue;
                }
                // **A live write**, so it lands in this frame's solve: the frame that decided to
                // reveal a cell draws it inside the clip rather than one frame later.
                set_scroll_offset(builder, geometry.pane_ids[pane], value);
            }
        }

        // The last band on an axis that scrolls: the one that grows into whatever the fixed bands
        // leave, and the one that carries a scrollbar track.
        static uint32_t _last_scrolling(const _grid_bands_t &bands)
        {
            uint32_t answer = bands.count; // none: every band is fixed, so nothing grows
            for (uint32_t band = 0; band < bands.count; band++)
            {
                if (bands.bands[band].scrolls)
                {
                    answer = band;
                }
            }
            return answer;
        }

        // ---- what the scrollbars span -------------------------------------------------------
        //
        // **A scrollbar is a picture of the document, and a million addressable rows is not the
        // document.** An axis says what a person may *reach*; a bar says how much there is and
        // where in it they are - so measuring the bar against the address space of a spreadsheet
        // makes the thumb a sliver in which one pixel of travel is a thousand rows, and a control
        // that cannot be aimed is not a control. Excel spans its bars over the **used range**, and
        // `grid_options_t::used_rows` is how an app says what that is: the grid pulls one viewport
        // at a time and has no idea what is in the rest, which is exactly why it has to ask.
        //
        // **The used range plus one screenful**, and the second half is not a rounding of the
        // first. A sheet is a place to *work*, not only a table to read: what is under the last
        // row it holds is where the next row goes, and a bar that stopped at the data would be no
        // bar at all on the shape nearly every sheet has - eight rows in a window of thirty is
        // nothing to scroll, no thumb on either edge, and a wheel that does nothing at all
        // (it reads as a grid that is broken rather than as one that is
        // showing everything there is). One screenful is also the library's own answer elsewhere:
        // a code view with `no_scroll_past_end` off is a page taller than its file, for the same
        // reason. So every used entry can be brought to the *top* of the window and no further,
        // which is a rule a person can feel the end of.
        //
        // The bar also **stretches to wherever the view has been sent**. Ctrl+Down, a Find, an
        // arrow past the last used row and a drag-select that ran off the bottom edge all put the
        // view outside the used range, and a content extent that could not describe where the view
        // is would be a clamp in the solve pulling it back on the very frame it got there. So the
        // reach is `max(used, where the view's top is)` - and the scroll paths that are the grid's
        // own (the reveal, the auto-scroll, the zoom) clamp against the band's whole content
        // rather than against this, which is what lets them go out there in the first place. What
        // is bounded is the bar and the wheel, which are the core's over the pane; what is
        // unbounded is everything the grid drives itself. Which is what makes the empty sheet
        // walkable: Page Down or an arrow at the foot of the window moves the caret, reveals it,
        // the reach follows, and the screenful of slack moves down with it.
        //
        // **The view's top and not its far edge**, which is what makes the two halves fit
        // together instead of chasing each other. The bar ends one screenful past the reach, so
        // the furthest the bar itself can take the view *is* the reach - measured at the far edge
        // that would read as the view having reached a screenful further, and the bar would grow
        // by a screenful every frame, for ever. Measured at the top it is a fixed point: the
        // person scrolls to the end of the bar and the bar stays exactly where it is.
        //
        // It **follows the view in both directions, and is held while the bar itself is what is
        // moving the view** (`scroll_dragging`). Following is what a person watching the thumb
        // expects: wheel down and the bar grows under the sheet, wheel back up and it gives the
        // room back as you go, rather than staying stretched all the way home and snapping at the
        // top (Excel snaps, and it is the one thing about Excel's bar
        // everybody notices). The hold is what makes following safe at all: the thumb writes the
        // offset from an *absolute* fraction of its track, so an extent that followed it would
        // shrink under the pointer, the fraction would resolve to a smaller offset, and the thumb
        // would run away downwards once a frame all the way home - the loop closing through the
        // person's hand. Held, that loop is open; and the release needs no rule of its own, since
        // the view is not moving on the frame the button comes up.
        static void _grid_reach_axis(grid_axis_t *axis, const _grid_bands_t &bands, const float64_t *offsets, uint32_t used,
                                     float32_t zoom, bool held, float64_t *reach)
        {
            float64_t whole = grid_axis_extent(axis);
            float64_t inside = used && used < axis->count ? grid_axis_position(axis, used) : whole;
            // Where the top of the view is, over every band that scrolls: a split's two halves
            // are two places at once, and the bar has to describe the further of them. A band
            // after a freeze starts part-way down the axis, so its own start counts - a band that
            // begins past the used range still has to be describable.
            float64_t here = 0.0;
            for (uint32_t band = 0; band < bands.count; band++)
            {
                const _grid_band_t &current = bands.bands[band];
                if (!current.scrolls || current.end <= current.begin)
                {
                    continue;
                }
                float64_t top = _band_origin(axis, current) + offsets[(uint32_t)current.slot] / (float64_t)zoom;
                here = here > top ? here : top;
            }
            // The used range, or where the view has reached if that is further - and while the bar
            // is being dragged, whatever it already was, which can then only grow.
            float64_t want = held ? *reach : 0.0;
            want = want > inside ? want : inside;
            want = want > here ? want : here;
            *reach = want < whole ? want : whole;
        }

        static void _grid_reach(builder_t builder, grid_t *grid, const grid_options_t &options,
                                const _grid_geometry_t &geometry, _grid_layout_t *layout)
        {
            // **Is a hand on the grid's own bars?** Both tracks are on the one pane that scrolls
            // on both axes, so there is one question and not two - and an axis whose bar is not
            // the one being dragged is an axis whose view is not moving, which answers the same
            // either way.
            uint32_t row_band = _last_scrolling(geometry.rows);
            uint32_t column_band = _last_scrolling(geometry.columns);
            bool held = false;
            if (row_band < geometry.rows.count && column_band < geometry.columns.count)
            {
                held = scroll_dragging(builder, geometry.pane_ids[row_band * geometry.columns.count + column_band]);
            }
            _grid_reach_axis(&grid->rows, geometry.rows, layout->row_offsets, options.used_rows, geometry.zoom, held,
                             &layout->row_reach);
            _grid_reach_axis(&grid->columns, geometry.columns, layout->column_offsets, options.used_columns, geometry.zoom,
                             held, &layout->column_reach);
        }

        // What one scrolling band hands the core as its content, in **screen** points: the reach
        // plus one screenful - the band's own extent, which is what a screenful means here - and
        // never more than the band has. The band keeps the whole of it, and the reveal, the
        // auto-scroll and the zoom clamp against *that*, which is how the view gets past the used
        // range at all; the cut is made here, at the one call that decides what the scrollbars and
        // the wheel can address.
        //
        // ...and never less than where the pane already is. The reach is in sheet points and this
        // is in screen points, so at the far end of a stretch the crossing can land a float's dust
        // short of an offset the pane is already holding - which the solve clamps, and a clamp
        // written back cancels an eased scroll for nothing. Said as a maximum here rather than as a
        // slack in the reach, because slack in the reach is room to scroll into, which the next
        // frame reads as the view having reached further: a bar that grows by that slack every
        // frame, for ever. **No case reaches it** - the two numbers agree to the bit on this
        // machine - and it is kept for the reason the fold index's buffer watermark is: without it
        // the arithmetic is exact only by a coincidence of rounding, which is a non-local
        // invariant nothing reports the breaking of.
        static float64_t _grid_pane_content(grid_axis_t *axis, const _grid_band_t &band, float64_t reach, float64_t offset,
                                            float32_t zoom)
        {
            float64_t whole = band.content * (float64_t)zoom;
            if (!band.scrolls)
            {
                return whole;
            }
            float64_t within = (reach - _band_origin(axis, band)) * (float64_t)zoom + (float64_t)band.extent;
            float64_t content = within < whole ? within : whole;
            float64_t holds = offset + (float64_t)band.extent;
            holds = holds < whole ? holds : whole;
            return content > holds ? content : holds;
        }

        // What every pane covers between them, from the band geometry alone - which is what
        // `prepare` is handed before the row pass has run, and the seed the row pass refines from
        // the panes' real viewports.
        static grid_window_t _grid_window(grid_t *grid, const _grid_geometry_t &geometry, const _grid_layout_t &layout)
        {
            grid_window_t window = {};
            bool known = false;
            for (uint32_t pane = 0; pane < geometry.panes.count; pane++)
            {
                const _grid_pane_t &current = geometry.panes.panes[pane];
                const _grid_band_t &down = geometry.rows.bands[current.row_band];
                const _grid_band_t &across = geometry.columns.bands[current.column_band];
                if (down.kind == _grid_band_kind_t::header || across.kind == _grid_band_kind_t::header)
                {
                    continue;
                }
                uint32_t row_first = 0, row_last = 0, column_first = 0, column_last = 0;
                if (!_band_window(&grid->rows, down, layout.row_offsets[(uint32_t)down.slot], down.extent, geometry.zoom,
                                  &row_first, &row_last))
                {
                    continue;
                }
                if (!_band_window(&grid->columns, across, layout.column_offsets[(uint32_t)across.slot], across.extent,
                                  geometry.zoom, &column_first, &column_last))
                {
                    continue;
                }
                if (!known)
                {
                    window = {row_first, row_last + 1, column_first, column_last + 1};
                    known = true;
                    continue;
                }
                window.row_begin = minimum(window.row_begin, row_first);
                window.row_end = maximum(window.row_end, row_last + 1);
                window.column_begin = minimum(window.column_begin, column_first);
                window.column_end = maximum(window.column_end, column_last + 1);
            }
            return window;
        }

        // **The row header is as wide as the numbers in it.** An axis that addresses a million rows
        // has a seven-digit number at the bottom of it and a one-digit number at the top, and a
        // fixed width is wrong at both ends: sized for seven it takes a column of the sheet away
        // from a person looking at row 4, and sized for two it clips row 100 000 into "100...".
        // So it is measured, from the widest row the bands are actually showing - which is what
        // every spreadsheet does and is why the strip widens as a long sheet is scrolled.
        //
        // Exact in the frame it is asked rather than a frame behind, because the rows a band shows
        // do not depend on the row header's width at all: the row bands are divided by the
        // *column* header's extent and the region's height, so the window below is the same one
        // the final geometry will produce.
        //
        // The digits are measured as **the widest digit** and not as the number itself. What must
        // not move is the width *within* a digit count: a strip that grew as a scroll ran through
        // 111 to 888 would shift the whole sheet sideways for no reason a person could name. But
        // the reference digit has to be the widest one and not `0` - `0` is what CSS calls `ch`,
        // and a `ch` is a *typographic* unit, not a promise that no glyph is wider. Inter draws
        // `4` wider than `0`, so a strip measured in `0`s fitted 41, 42 and 43 and truncated 40
        // and 44 to an ellipsis, on a face the library ships and at the first size anybody uses
        // (only reachable at all once the sheet could be scrolled that
        // far). Ten measurements of one character each, which is a fraction of a microsecond and
        // needs no state to be wrong about.
        //
        // An app whose row headers are not numbers says so with `row_header_width`, which is what
        // that option is for: measuring the `header` callback's own labels would mean calling it
        // twice per row per frame, once to size the strip and once to draw it.
        static float32_t _row_header_width(builder_t builder, grid_t *grid, const _grid_geometry_t &geometry,
                                           const _grid_layout_t &layout)
        {
            uint32_t largest = 1; // the 1-based number of the last row any band is showing
            for (uint32_t band = 0; band < geometry.rows.count; band++)
            {
                const _grid_band_t &current = geometry.rows.bands[band];
                if (current.kind == _grid_band_kind_t::header)
                {
                    continue;
                }
                uint32_t first = 0, last = 0;
                if (!_band_window(&grid->rows, current, layout.row_offsets[(uint32_t)current.slot], current.extent,
                                  geometry.zoom, &first, &last))
                {
                    continue;
                }
                if (last + 1 > largest)
                {
                    largest = last + 1;
                }
            }
            uint32_t length = 1;
            for (uint32_t value = largest; value >= 10 && length < 16; value /= 10)
            {
                length++;
            }

            float32_t scale = ui::scale(builder);
            pyco::text::text_style_t style = {};
            style.face = face(builder);
            style.pixel_size = font_size(builder) * scale;
            float32_t widest = 0.0f;
            for (char digit = '0'; digit <= '9'; digit++)
            {
                float32_t one = pyco::text::measure(text_context(ui::context(builder)), style, {&digit, 1}).x;
                widest = one > widest ? one : widest;
            }
            float32_t measured = widest * (float32_t)length / scale;
            float32_t width = measured + _GRID_CELL_PADDING * 2.0f;
            // ...and never a sliver. A one-digit strip beside a row the height of a control reads
            // as a seam rather than as a column, and the corner above it is the one place two
            // header bands meet.
            return width < GRID_DEFAULT_SIZE ? GRID_DEFAULT_SIZE : width;
        }

        // ---- the call --------------------------------------------------------------------

        void grid_reveal(grid_t *grid, uint32_t row, uint32_t column)
        {
            if (!grid)
            {
                return;
            }
            grid->_reveal = true;
            grid->_reveal_row = row;
            grid->_reveal_column = column;
            grid->_reveal_margin = true;
        }

        // How many entries a page move covers: what the band's viewport shows, which is the number
        // a person means by Page Down and not a fixed count.
        static uint32_t _page_entries(grid_axis_t *axis, const _grid_bands_t &bands, const float64_t *offsets, float32_t zoom)
        {
            for (uint32_t band = 0; band < bands.count; band++)
            {
                const _grid_band_t &current = bands.bands[band];
                if (!current.scrolls || current.end <= current.begin)
                {
                    continue;
                }
                float64_t origin = grid_axis_position(axis, current.begin);
                float64_t from = origin + offsets[(uint32_t)current.slot] / (float64_t)zoom;
                uint32_t first = 0, last = 0;
                if (!grid_axis_range(axis, from, from + (float64_t)current.extent / (float64_t)zoom, &first, &last))
                {
                    return 1;
                }
                // **The entries a person can see, counted by stepping over the hidden ones.** The
                // index span is not the count: a page over a filtered run would be a page of a
                // hundred thousand rows, and Page Down would step through every one of them.
                uint32_t entries = 0;
                for (uint32_t index = _axis_visible_from(axis, first); index <= last;
                     index = _axis_visible_from(axis, index + 1))
                {
                    entries++;
                }
                return entries > 1 ? entries - 1 : 1;
            }
            return 1;
        }

        // The wheel and the pinch into a zoom, and the geometry rebuilt at it. Answered here and
        // not in `_grid_input` because a zoom changes what every pane's rectangle is: applied after
        // the geometry, the offsets it moves are in a scale the frame is not drawn at.
        static void _grid_zoom(builder_t builder, grid_t *grid, _grid_geometry_t *geometry, _grid_layout_t *layout,
                               uint64_t grid_id, const item_t &shell)
        {
            float32_t zoom = grid->zoom > 0.0f ? grid->zoom : 1.0f;
            float32_t wanted = zoom;
            uint32_t held = modifiers(builder);
            // **The bare wheel is not a zoom**: a grid inside a scrolling page would swallow it and
            // the page could never be scrolled past. A pinch is never gated - two fingers on a
            // trackpad are unambiguous.
            //
            // **By the wheel's distance and not its sign**: a step a notch, and a swipe -
            // ten points of which are a notch to the wheel's delta - by as much of a step as it
            // went. A power of the step, the tile view's form: a frame's wheel is the sum of its
            // events, and only a power makes the sum zoom as the events would one at a time, so a
            // swipe zooms the same however its frames fell, and a notch out undoes a notch in.
            if (shell.wheel.y != 0.0f && (held & (application::MODIFIER_CONTROL | application::MODIFIER_SUPER)))
            {
                wanted = zoom * powf(GRID_ZOOM_STEP, shell.wheel.y);
            }
            if (shell.pinching && shell.pinch_scale > 0.0f)
            {
                wanted = zoom * shell.pinch_scale;
            }
            wanted = clamp(wanted, GRID_ZOOM_MINIMUM, GRID_ZOOM_MAXIMUM);
            if (wanted == zoom)
            {
                return;
            }
            grid->zoom = wanted;
            vector2_t point = _grid_shell_point(shell);
            // **The rebuild happens between the two halves of keeping the point still**, because
            // the pane the point is in is a different rectangle at the new zoom: the header bands
            // and the frozen ones all scale, so the pane's own corner moves and a shift worked out
            // entirely against the old geometry is wrong by however much that corner travelled -
            // visibly so on a sheet with a tall header or a wide freeze. So the sheet coordinate
            // under the pointer is read from the geometry the person is looking at, the geometry
            // is rebuilt at the new zoom, and the offsets are then chosen to put that same sheet
            // coordinate back under the same screen point in the *new* rectangle.
            _grid_geometry_t before = *geometry;
            layout->zoom = wanted;
            _grid_geometry(grid, grid_id, *layout, geometry);
            _grid_zoom_about(builder, grid, before, *geometry, layout, point, zoom, wanted);
            // The offsets the shift just wrote are the band values and the panes hold them, so
            // this adopts nothing new - it is here because a zoom can move a frozen band's cap,
            // and a band list that changed has panes whose ids are new.
            _reconcile_axis(builder, *geometry, layout, true);
            _reconcile_axis(builder, *geometry, layout, false);
        }

        // **The wheel the panes could not use**, which is the whole of how a mouse gets into the
        // room past the used range. The bar spans what the sheet holds plus a screenful, and the
        // panes are scroll containers bounded by exactly that - so a wheel at the foot of the bar
        // is declined by the pane and walks outward to the shell, which is `item_options_t::
        // wheel_overflow`. Here it scrolls the band directly, clamped to the *whole* axis, and the
        // reach is worked out afterwards and follows: the bar rescales as the sheet goes by, which
        // is what Excel does and what "there is more down there" has to mean with a wheel in hand.
        //
        // **The shell asks for it only where there really is more** - an axis that addresses more
        // than it holds - because an item that takes the overflow takes it for ever: a grid whose
        // rows are its data (a query's results, a folder's files) declines, the wheel leaves the
        // subtree at the last row, and the page the grid sits in scrolls as it always did. That is
        // the same rule `wheel_modifiers` is there for, applied to the axis rather than to the
        // gesture.
        //
        // The travel convention is the component's, as the core says it must be: `item_t::wheel`
        // is the wheel as the OS reported it, y positive away from the person and x positive to the
        // right, so the two axes are brought into the offsets' own sign before Shift swaps them.
        // **How far is the core's to say** (`item_t::wheel_points`): the frame's wheel as a
        // distance in points - a swipe's own travel where the platform said it, forty-eight a
        // notch otherwise - in the wheel's signs. A band is scrolled by that and by no number of
        // the grid's: multiplied here as a notch's delta is, a trackpad's swipe went 4.8 points
        // for every point the OS asked for.
        static void _grid_wheel(builder_t builder, const _grid_geometry_t &geometry, _grid_layout_t *layout,
                                const item_t &shell)
        {
            if (shell.wheel_points.x == 0.0f && shell.wheel_points.y == 0.0f)
            {
                return; // asked of the distance, which is what is scrolled by: a frame's deltas may be nothing where its distance is not (a notch one way and ten points of swipe the other)
            }
            uint32_t held = modifiers(builder);
            if (held & (application::MODIFIER_CONTROL | application::MODIFIER_SUPER))
            {
                return; // the zoom's, claimed before this and answered by `_grid_zoom`
            }
            vector2_t travel = {shell.wheel_points.x, -shell.wheel_points.y};
            if (held & application::MODIFIER_SHIFT)
            {
                travel = {travel.y, travel.x};
            }
            vector2_t point = _grid_shell_point(shell); // the panes' areas are the shell's points, and a frame answers the pointer in pixels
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
                // **The band the pointer is over, and the sheet's own where that band is pinned.**
                // A wheel over a header strip or a frozen run left the grid entirely before this,
                // which is a notch that does nothing; now that the event arrives here, the honest
                // answer is the one every spreadsheet gives - it scrolls the sheet the header heads.
                uint32_t sheet_row = _last_scrolling(geometry.rows);
                uint32_t sheet_column = _last_scrolling(geometry.columns);
                const _grid_band_t *rows_band = down.scrolls                      ? &down
                                                : sheet_row < geometry.rows.count ? &geometry.rows.bands[sheet_row]
                                                                                  : nullptr;
                const _grid_band_t *columns_band = across.scrolls ? &across
                                                   : sheet_column < geometry.columns.count
                                                       ? &geometry.columns.bands[sheet_column]
                                                       : nullptr;
                if (rows_band && travel.y != 0.0f)
                {
                    _grid_scroll_band(builder, geometry, layout, true, rows_band->slot, (float64_t)travel.y);
                }
                if (columns_band && travel.x != 0.0f)
                {
                    _grid_scroll_band(builder, geometry, layout, false, columns_band->slot, (float64_t)travel.x);
                }
                return;
            }
        }

        grid_event_t grid_view(builder_t builder, grid_t *grid, const grid_options_t &options, source_t source)
        {
            grid_event_t event = {};
            if (!grid)
            {
                return event;
            }
            context_t context = ui::context(builder);
            const theme_t &tokens = theme(builder);
            uint64_t grid_id = _grid_id_of(builder, grid);

            // The axes are the caller's and the counts are the options': an app that resizes its
            // sheet says so in one place. The defaults are resolved here rather than in the axis
            // map, which has no theme to ask - a row is a control height, and a column has no such
            // measure to be sized from, so it gets one of its own.
            if (!grid->rows.allocator)
            {
                grid->rows.allocator = grid->allocator;
            }
            if (!grid->columns.allocator)
            {
                grid->columns.allocator = grid->allocator;
            }
            grid->rows.count = options.rows;
            grid->columns.count = options.columns;
            if (grid->rows.default_size <= 0.0f)
            {
                grid->rows.default_size = _resolved_control_height(builder, control_size_t::small);
            }
            if (grid->columns.default_size <= 0.0f)
            {
                grid->columns.default_size = GRID_DEFAULT_COLUMN_WIDTH;
            }
            _grid_clamp_selection(grid);

            state_kind_t kind = _grid_layout_kind(context);
            const _grid_layout_t *previous = (const _grid_layout_t *)state(builder, grid_id, kind);
            _grid_layout_t layout = previous ? *previous : _grid_layout_t{};
            layout.zoom = grid->zoom > 0.0f ? grid->zoom : 1.0f;

            // The shell's own solved size, which is **last frame's** and is the one thing here
            // that cannot be known at declaration. It decides only the frozen bands' cap, and it
            // cannot oscillate the way a collapsing row can: the region does not depend on how the
            // bands divide it, so narrowing pins fewer columns and nothing about that widens the
            // region again. Before the first frame the window is the honest upper bound - a grid
            // is never larger than the frame it is in - so a grid that fills its panel, which is
            // what a sheet does, is exact from the very first frame rather than un-frozen for one.
            element_result_t shell_result = element_result(builder, grid_id);
            float32_t scale = ui::scale(builder); // this frame's: what the drawing inside the solve is in
            if (shell_result.present && shell_result.rectangle.width > 0.0f)
            {
                layout.region_width = shell_result.rectangle.width / shell_result.scale; // last frame's pixels, by the scale they were solved at
                layout.region_height = shell_result.rectangle.height / shell_result.scale;
            }
            else if (!layout.laid_out)
            {
                // The first frame: the window's room is an estimate - in the window's points, not
                // the grid's inside a zoom - which the frame after measures.
                vector2_t frame_extent = frame_size(builder);
                layout.region_width = frame_extent.x;
                layout.region_height = frame_extent.y;
            }

            float32_t header_height = options.header_height > 0.0f ? options.header_height : grid->rows.default_size;
            layout.column_header = options.no_column_headers ? 0.0f : header_height;
            // The width the last frame settled on, which is what the geometry below is built with
            // and what the measurement then confirms or replaces. Seeding it from the stored
            // layout is what makes the rebuild happen on the one frame the digit count changes
            // rather than on all of them.
            layout.row_header = options.no_row_headers ? 0.0f
                                : options.row_header_width > 0.0f
                                    ? options.row_header_width
                                    : (layout.row_header > 0.0f ? layout.row_header : GRID_DEFAULT_SIZE);

            _grid_geometry_t geometry = {};
            _grid_geometry(grid, grid_id, layout, &geometry);
            _reconcile_axis(builder, geometry, &layout, true);
            _reconcile_axis(builder, geometry, &layout, false);

            // **The zoom is resolved before anything is placed with it.** It was answered inside
            // `_grid_input`, which runs after the geometry is built - so the frame a wheel notch
            // arrived on moved the band offsets to keep the point under the pointer still *at the
            // new zoom* and then drew the sheet at the old one. One notch is a visible jolt; a
            // pinch, which produces one every frame, is a sheet sliding under the fingers for as
            // long as it is held.
            //
            // `interaction` answers from the resolve that already ran at `begin`, for an id whose
            // element does not exist yet - so the wheel and the pinch are readable here, and the
            // geometry the shift is computed against is the one the *old* zoom built, which is
            // where the pointer is now. Then it is rebuilt, and the frame draws at the zoom its
            // offsets are in.
            _grid_zoom(builder, grid, &geometry, &layout, grid_id, interaction(builder, grid_id));
            // ...and the wheel the panes themselves could not use, which is how the room past the
            // used range is reached with a mouse. After the zoom, since a notch is one or the
            // other and never both, and before anything is declared, so the frame that took it is
            // the frame that draws it.
            _grid_wheel(builder, geometry, &layout, interaction(builder, grid_id));

            // Measured from the rows this frame is showing, and the geometry rebuilt when it
            // moved: the row header is a band of the *column* axis, so a width that changed
            // divides that axis differently and the panes' rectangles move with it. The row bands
            // are untouched by it, which is why the offsets reconciled above are still the right
            // ones and only the column axis has to be reconciled again.
            if (!options.no_row_headers && options.row_header_width <= 0.0f)
            {
                float32_t measured = _row_header_width(builder, grid, geometry, layout);
                if (measured != layout.row_header)
                {
                    layout.row_header = measured;
                    _grid_geometry(grid, grid_id, layout, &geometry);
                    _reconcile_axis(builder, geometry, &layout, false);
                }
            }

            // Read before the frame is built, because the selection's wash and the chord list
            // both turn on whether the grid has the keyboard, and `interaction` answers from the
            // resolve that already ran at `begin` for an id whose element does not exist yet.
            item_t before = interaction(builder, grid_id);

            _grid_frame_t *frame = allocate_struct<_grid_frame_t>(allocator_temporary());
            *frame = {};
            frame->grid = grid;
            frame->options = options;
            // **The style table is copied, and the pointer the caller handed over is not kept.**
            // A style table is derived from the theme, so an app builds it on the stack every
            // frame - which is the natural thing to write and exactly what the row pass cannot
            // read, because the pass runs inside the *solve* and the caller's frame is long gone
            // by then. The options are already held by value for that reason; this is the one
            // array the same argument applies to, it is bounded by `style_count`, and copying it
            // costs a memcpy of a few hundred bytes into the frame arena.
            //
            // The callbacks and `user_data` cannot be copied - the grid has no idea what they
            // point at - so the rule that remains is about those alone, which is a rule an app
            // can actually follow.
            if (options.styles && options.style_count)
            {
                grid_style_t *kept = allocate_array<grid_style_t>(allocator_temporary(), options.style_count);
                memcpy(kept, options.styles, sizeof(grid_style_t) * options.style_count);
                frame->options.styles = kept;
            }
            frame->id = grid_id;
            frame->scale = scale;
            frame->zoom = geometry.zoom;
            frame->geometry = geometry;
            frame->gridlines = options.gridlines;
            frame->striped = options.striped;
            frame->tokens = _grid_theme(tokens);
            frame->text_color = tokens.text;
            frame->kept = _grid_kept_open(builder, grid_id, grid->allocator);
            if (frame->kept)
            {
                frame->kept->frame++; // one frame of the cache's clock per frame of the grid's
            }
            frame->face = face(builder);
            frame->font_size = font_size(builder);
            frame->text = text_context(context);
            frame->padding = _GRID_CELL_PADDING;
            frame->focused = before.focused;

            // The app is handed the window **before** the row pass, so that a store which has to
            // be asked has the whole frame to answer in. It is this frame's, from the band
            // geometry - the row pass refines it from the panes' real viewports as it runs.
            frame->window = _grid_window(grid, geometry, layout);
            if (options.prepare)
            {
                options.prepare(options.user_data, frame->window);
            }

            // **The merges once a frame, for the union of what the panes show**, and not once per
            // pane as a first cut had it. Two reasons, and the first decides it: the keyboard
            // is answered before anything is declared, and a caret that steps over a merge has to
            // know about one *then* - a per-pane pull happens inside the solve, long after. And an
            // app is asked once rather than up to sixteen times for overlapping windows. What it
            // costs is a split, where the union spans both halves of a divided view; what it buys
            // is that every gesture and the drawing read one list and cannot disagree.
            _grid_pull_merges(builder, frame->options, frame->window, &frame->merges);
            if (frame->kept && frame->kept->merges)
            {
                frame->kept->merge_count =
                    frame->merges.count < GRID_MAXIMUM_MERGES ? frame->merges.count : GRID_MAXIMUM_MERGES;
                memcpy(frame->kept->merges, frame->merges.items, sizeof(grid_merge_t) * frame->kept->merge_count);
            }

            // The chords, declared only while the grid has the keyboard and only for the commands
            // it will act on. A declared chord is **consumed**, so declaring Copy or Escape before
            // there is anything here to do with them would take them from whatever is outside the
            // grid - a dialog, a panel - which is the rule an unedited field already follows.
            const grid_keymap_t *keymap = options.keymap ? options.keymap : grid_default_keymap();
            chord_t chords[128];
            uint32_t chord_count = 0;
            if (before.focused && keymap)
            {
                for (uint32_t index = 0; index < keymap->count && chord_count < PYCO_COUNT_OF(chords); index++)
                {
                    if (_grid_acts(keymap->bindings[index].command, options, *grid))
                    {
                        chords[chord_count++] = {keymap->bindings[index].key, keymap->bindings[index].modifiers};
                    }
                }
            }

            item_options_t interactive = {};
            interactive.focusable = true;
            interactive.tab_stop = true;
            interactive.no_activation_keys = true; // Enter walks the selection here, and Space is text
            // **Typing over a cell is what begins an edit**, so the shell takes an OS text input
            // session - and only where an edit is possible at all: a read-only grid opening one
            // would put an IME over a control with nowhere to put what it composed.
            interactive.text_input = !options.read_only;
            // **The active cell's outline is the focus indicator**, as the caret is the editor's.
            // The ring is drawn one width *outside* the element it belongs to, so on a grid that
            // fills its panel three of its four edges fall outside the container's clip and what
            // is left reads as a rule nobody drew - which is the geometry that took the ring off
            // the code editor's view.
            interactive.no_focus_ring = true;
            interactive.drag = true;
            // **Zero**, and not the library's default. A threshold exists to tell a drag from a
            // click where the two mean different things - a dock tab, a tree row - and on a cell
            // they mean the same thing: a press selects one cell and a press that moved selects
            // the run it moved over. A few points in which nothing happens at the start of every
            // selection is all a threshold would buy here.
            interactive.drag_threshold = 0.0f;
            // Both buttons: a right click on a cell is a context menu, and the grid reports it
            // rather than acting - what the menu holds is the app's.
            interactive.buttons = POINTER_BUTTON_LEFT | POINTER_BUTTON_RIGHT;
            // **The bare wheel is not a zoom.** It reaches the shell only with Control or Super
            // held, so a grid inside a scrolling page does not swallow the wheel and the page can
            // still be scrolled past it - the convention every embedded map and dashboard uses,
            // and the one the charts already follow. Without the modifier the wheel goes to the
            // pane under the pointer, which is a scroll container and takes it without asking.
            interactive.wheel = true;
            interactive.wheel_modifiers = application::MODIFIER_CONTROL | application::MODIFIER_SUPER;
            // **...and the wheel the panes could not use, where there is more sheet than data.**
            // The bars span the used range and a screenful; past that the panes decline and this
            // is what catches it. Asked for only where an axis addresses more than it holds: a
            // grid whose rows *are* its data hands the wheel back at its last row, and the page it
            // sits in scrolls as it always did.
            interactive.wheel_overflow = (options.used_rows > 0 && options.used_rows < grid->rows.count) ||
                                         (options.used_columns > 0 && options.used_columns < grid->columns.count);
            // A pinch is never gated: two fingers on a trackpad are unambiguous.
            interactive.pinch = true;
            interactive.cursor = application::cursor_t::crosshair; // the nearest thing the platform set has to a sheet's own
            interactive.role = role_t::table_cell;
            interactive.focus_keys = chords; // every frame: the frame the keyboard arrives in is routed by this one's
            interactive.focus_key_count = chord_count;

            box_t shell = {};
            shell.id = "grid";
            shell.key = (uint64_t)(uintptr_t)grid;
            shell.width = grow();
            shell.height = options.height > 0.0f ? fixed(options.height) : grow();
            shell.overflow = overflow_t::clip;
            shell.source = source;
            item_t item = begin_item(builder, shell, interactive, source);

            // The pointer, before the keyboard: a press moves the caret, and a chord in the same
            // frame acts from where the press put it, which is the order a person's hands are in.
            _grid_input(builder, frame, grid_id, item, &layout, &event);

            // The keyboard. Every chord goes through `grid_apply`, which is the same door a menu
            // item or a toolbar button uses - which is what keeps the keymap replaceable instead
            // of load-bearing.
            grid_navigation_t navigation = {};
            navigation.page_rows = _page_entries(&grid->rows, geometry.rows, layout.row_offsets, geometry.zoom);
            navigation.page_columns = _page_entries(&grid->columns, geometry.columns, layout.column_offsets, geometry.zoom);
            navigation.edge = options.edge;
            navigation.user_data = options.user_data;
            for (uint32_t index = 0; index < item.key_count; index++)
            {
                grid_command_t command = grid_command_t::none;
                for (uint32_t binding = 0; keymap && binding < keymap->count; binding++)
                {
                    if (keymap->bindings[binding].key == item.keys[index].key &&
                        keymap->bindings[binding].modifiers == item.keys[index].modifiers)
                    {
                        command = keymap->bindings[binding].command;
                        break;
                    }
                }
                uint32_t was_row = grid->active_row;
                uint32_t was_column = grid->active_column;
                // The commands the grid **reports** rather than answers: what a copy or a paste
                // means is the data's, and shipping the obvious answer as an event is what lets an
                // app whose cells are immutable log lines use this component at all.
                grid_range_t range = grid->selection.length
                                         ? grid_selection_bounds(*grid)
                                         : grid_range_t{grid->active_row, grid->active_row + 1, grid->active_column,
                                                        grid->active_column + 1};
                // **While a cell is being edited the grid navigates nowhere.** Every arrow, page
                // and Home/End is either the editor's (it moves the caret) or the session's (a
                // `replace` edit reserves them and commits), and what reaches the shell is only
                // what the editor *refused* - an arrow at the end of the text, which does nothing
                // in every spreadsheet. Letting that fall through moves the cell out from under
                // the person editing it, which is the one thing they are certainly not asking
                // for. The enum's order is what makes this one comparison: everything above
                // `begin_edit` moves the caret or the ranges.
                if (grid->_editing && command != grid_command_t::none && command < grid_command_t::begin_edit)
                {
                    continue;
                }
                switch (command)
                {
                case grid_command_t::copy:
                    event.copy_requested = true;
                    event.clipboard_range = range;
                    continue;
                case grid_command_t::cut:
                    event.cut_requested = true;
                    event.clipboard_range = range;
                    continue;
                case grid_command_t::paste:
                    event.paste_requested = true;
                    event.clipboard_range = range;
                    continue;
                case grid_command_t::clear:
                    event.clear_requested = true;
                    event.clipboard_range = range;
                    continue;
                case grid_command_t::begin_edit:
                case grid_command_t::replace_edit:
                    // Never a restart: F2 routes out to the shell while a session is open,
                    // because the editor neither reserves it nor consumes it, and acting on it
                    // there would throw away what has been typed.
                    if (!grid->_editing && !options.read_only)
                    {
                        grid_begin_edit(grid, grid->active_row, grid->active_column,
                                        command == grid_command_t::begin_edit ? grid_edit_start_t::in_place
                                                                              : grid_edit_start_t::replace);
                        event.edit_begun = true;
                        event.edit_row = grid->active_row;
                        event.edit_column = grid->active_column;
                    }
                    continue;
                case grid_command_t::cancel:
                    // Declared only while there is a session (`_grid_acts`), so this is reached
                    // only by an **app's** editor letting Escape route out - the grid's own
                    // reserves it and hands it back where the session is answered.
                    if (grid->_editing)
                    {
                        grid_end_edit(grid, false);
                    }
                    continue;
                case grid_command_t::show_context_menu:
                    event.context_menu = true;
                    event.context_part = grid_part_t::cell;
                    event.context_row = grid->active_row;
                    event.context_column = grid->active_column;
                    continue;
                default:
                    break;
                }
                if (grid_apply(grid, command, navigation))
                {
                    uint32_t row = grid->active_row, column = grid->active_column;
                    _grid_merge_advance(*grid, frame->merges, was_row, was_column, &row, &column);
                    if (row != grid->active_row || column != grid->active_column)
                    {
                        grid_set_active(grid, row, column);
                        grid_select(grid, {row, row + 1, column, column + 1});
                    }
                    event.selection_changed = true;
                    grid->_reveal = true;
                    grid->_reveal_row = grid->active_row;
                    grid->_reveal_column = grid->active_column;
                    grid->_reveal_margin = true; // the keyboard's clearance
                }
            }

            // **Typing over a cell begins an edit, and what was typed is the whole new value.**
            // That is the mode a person is in when they are entering data, and it is why the
            // arrows commit here and move the caret when the edit began any other way. The core
            // never reports the character a chord consumed - Option+Z on macOS is an omega and a
            // bound shortcut does not type - so this needs no test for one.
            if (item.typed && item.typed[0] && !grid->_editing && !options.read_only)
            {
                grid_begin_edit(grid, grid->active_row, grid->active_column, grid_edit_start_t::replace);
                uint32_t length = (uint32_t)strlen(item.typed);
                uint32_t room = (uint32_t)sizeof(grid->_edit_seed) - 1;
                if (length > room)
                {
                    // Back off to a **codepoint boundary**, or the seed ends in half a character
                    // and the editor opens on a byte sequence that is not text. `0x80` in the top
                    // two bits is a continuation byte, so the cut walks back to the lead byte it
                    // belongs to.
                    length = room;
                    while (length && (item.typed[length] & 0xC0) == 0x80)
                    {
                        length--;
                    }
                }
                memcpy(grid->_edit_seed, item.typed, length);
                grid->_edit_seed[length] = 0;
                event.edit_begun = true;
                event.edit_row = grid->active_row;
                event.edit_column = grid->active_column;
            }

            // Answered here, after the keyboard and before anything is declared, so that the frame
            // that asked is the frame that draws it. **Only when something asked**: the wheel and
            // the thumb are the person's, and a grid that scrolled itself back to the active cell
            // every frame could not be read past it.
            if (event.selection_changed && !grid->_reveal && !frame->pointer_selection)
            {
                // **A reveal is for a selection the person did not point at.** It reveals the
                // *active* cell, and the active cell is the anchor - it deliberately does not move
                // while a range is dragged out - so asking for one on a pointer's change scrolls
                // the sheet back to where the drag began, every frame, for as long as the button
                // is down. A drag that has left the bottom edge then creeps two rows and stops,
                // with the auto-scroll and the reveal pulling against each other.
                // The pointer's own answer to "the selection has reached the edge" is that
                // auto-scroll, which scrolls by exactly what the pointer went past.
                //
                // No margin, for the case that is left: a selection changed from a menu, a Find,
                // `grid_select` from the app. The keyboard asks for its own reveal with the
                // margin, above.
                grid->_reveal = true;
                grid->_reveal_row = grid->active_row;
                grid->_reveal_column = grid->active_column;
                grid->_reveal_margin = false;
            }
            if (grid->_reveal)
            {
                _grid_reveal_cell(builder, geometry, &layout, grid, grid->_reveal_row, grid->_reveal_column,
                                  grid->_reveal_margin, options.smooth_reveal);
                grid->_reveal = false;
            }

            // **After every way this frame could have moved the view, and before the panes are
            // declared with it.** The reveal above, the auto-scroll and the zoom inside
            // `_grid_input` all clamp against the band's whole content, so any of them may have
            // put a band past where the scrollbars could describe - and the content the panes are
            // about to be given has to cover wherever they landed, or the solve clamps them back
            // on the frame they got there.
            _grid_reach(builder, grid, options, geometry, &layout);

            // The pane grid is **ordinary layout**: a column of band rows, each a row of band
            // panes, fixed for a header or a frozen band and growing for a scrolling one. Nothing
            // measures a band and reads it back, so a window resize moves the panes in the frame
            // it happens.
            // **A freeze and a split on one axis is reported, not resolved in silence.** The band
            // list works out that they cannot share an axis and says which won; the kind has been
            // in `diagnostic_kind_t` since it was added and nothing ever raised it, so an app
            // that turned a split on over a frozen column saw the split quietly do nothing.
            if (geometry.rows.conflict || geometry.columns.conflict)
            {
                diagnose(builder, diagnostic_kind_t::band_conflict,
                         "grid: an axis was asked for a freeze and a split at once, which no sheet allows; the freeze won");
            }

            _grid_pane_context_t *contexts = allocate_array<_grid_pane_context_t>(allocator_temporary(), geometry.panes.count);
            uint32_t last_scrolling_row = _last_scrolling(geometry.rows);
            uint32_t last_scrolling_column = _last_scrolling(geometry.columns);
            for (uint32_t row_band = 0; row_band < geometry.rows.count; row_band++)
            {
                const _grid_band_t &down = geometry.rows.bands[row_band];
                box_t strip = {};
                strip.id = "band";
                strip.key = (uint64_t)down.slot + 1;
                strip.direction = direction_t::row;
                strip.width = grow();
                strip.height = down.scrolls && row_band == last_scrolling_row ? grow() : fixed(down.extent);
                begin_box(builder, strip, source);
                for (uint32_t column_band = 0; column_band < geometry.columns.count; column_band++)
                {
                    const _grid_band_t &across = geometry.columns.bands[column_band];
                    uint32_t pane = row_band * geometry.columns.count + column_band;
                    contexts[pane].frame = frame;
                    contexts[pane].pane = pane;

                    box_t box = {};
                    box.id = "pane";
                    box.key = (uint64_t)down.slot * (uint64_t)_grid_band_slot_t::_count + (uint64_t)across.slot + 1;
                    box.width = across.scrolls && column_band == last_scrolling_column ? grow() : fixed(across.extent);
                    box.height = grow();
                    // **One flag, two tracks.** The bars go on the pane that scrolls on both axes,
                    // which for every construction anyone has asked for - a plain grid, a header
                    // strip, a leading freeze - is also the pane on the grid's own far edges. A
                    // *trailing* pin puts them at that pane's edge instead, which is inside the
                    // pinned run, and a split's second scrolling pane would want a vertical track
                    // and no horizontal one. Both are the same missing thing - a per-axis flag in
                    // `box_t`, or a track that belongs to a band rather than to an element - and
                    // neither is worth a core change for the two shapes the grid is for.
                    // It is the price of the split's second bar.
                    box.scrollbars = row_band == last_scrolling_row && column_band == last_scrolling_column;
                    // A sheet is panned, as Excel's is: a swipe goes the way the fingers do, and
                    // past the data the shell takes the wheel as the OS said it.
                    box.free_pan = true;
                    box.source = source;

                    virtual_t content = {};
                    content.content_width = _grid_pane_content(&grid->columns, across, layout.column_reach,
                                                               layout.column_offsets[(uint32_t)across.slot], geometry.zoom);
                    content.content_height = _grid_pane_content(&grid->rows, down, layout.row_reach,
                                                                layout.row_offsets[(uint32_t)down.slot], geometry.zoom);
                    content.declare = _grid_pane_declare;
                    content.user_data = &contexts[pane];
                    virtual_box(builder, box, content, source);
                }
                end_box(builder);
            }
            // **After the panes, so it is drawn over them, and inside the shell, so it survives a
            // scroll.** This is also where a commit is answered, which is why the session's
            // chords are reported in the frame they arrive rather than a frame later: the
            // editing element hands back what it reserved at the moment it is declared.
            _grid_declare_editor(frame, builder, item, layout, navigation, &event);

            end_box(builder); // the shell

            if (frame->window_known)
            {
                layout.window = frame->window;
            }
            // **The zoom the record carries is the one the offsets are in**, which is this frame's
            // *resolved* zoom and not the one the geometry above was built with. A Control+wheel
            // changes it inside `_grid_input`, and `_grid_zoom_about` immediately moves the band
            // offsets so that the point under the pointer stays under it - so a record left
            // carrying the old zoom would describe offsets measured against a different scale, and
            // every reader would answer about a place the grid is not. The drawing of the frame
            // the zoom changed on is the old scale's, one frame behind, exactly as every item
            // option in this library is.
            layout.zoom = grid->zoom > 0.0f ? grid->zoom : 1.0f;
            layout.laid_out = true;
            _grid_layout_t *written = (_grid_layout_t *)write_state(builder, grid_id, kind);
            if (written)
            {
                *written = layout;
            }
            return event;
        }

        // ---- what the frame answers about itself -------------------------------------------

        // The band offsets the panes actually hold **now** - which is what the reconcile and any
        // reveal settled on this frame, and not the copy the layout record was written with last
        // frame. Both readers below go through this, so neither can answer about a scroll position
        // the grid has already moved past.
        static void _live_offsets(builder_t builder, const _grid_geometry_t &geometry, _grid_layout_t *layout)
        {
            for (uint32_t pane = 0; pane < geometry.panes.count; pane++)
            {
                const _grid_pane_t &current = geometry.panes.panes[pane];
                scroll_offset_t offset = scroll_offset(builder, geometry.pane_ids[pane]);
                layout->row_offsets[(uint32_t)geometry.rows.bands[current.row_band].slot] = offset.y;
                layout->column_offsets[(uint32_t)geometry.columns.bands[current.column_band].slot] = offset.x;
            }
        }

        bool _grid_reader_state(builder_t builder, grid_t *grid, _grid_layout_t *layout, _grid_geometry_t *geometry)
        {
            uint64_t grid_id = _grid_id_of(builder, grid);
            const _grid_layout_t *stored = (const _grid_layout_t *)state(builder, grid_id, _grid_layout_kind(ui::context(builder)));
            if (!stored || !stored->laid_out)
            {
                return false;
            }
            *layout = *stored;
            _grid_geometry(grid, grid_id, *layout, geometry);
            _live_offsets(builder, *geometry, layout);
            return true;
        }

        grid_window_t grid_visible_range(builder_t builder, grid_t *grid)
        {
            grid_window_t window = {};
            _grid_layout_t layout = {};
            _grid_geometry_t geometry = {};
            if (!grid || !_grid_reader_state(builder, grid, &layout, &geometry))
            {
                return window;
            }
            return _grid_window(grid, geometry, layout);
        }

        rectangle_t grid_cell_rectangle(builder_t builder, grid_t *grid, uint32_t row, uint32_t column)
        {
            rectangle_t area = {};
            if (!grid)
            {
                return area;
            }
            _grid_layout_t layout = {};
            _grid_geometry_t geometry = {};
            if (!_grid_reader_state(builder, grid, &layout, &geometry))
            {
                return area;
            }
            for (uint32_t pane = 0; pane < geometry.panes.count; pane++)
            {
                const _grid_pane_t &current = geometry.panes.panes[pane];
                const _grid_band_t &down = geometry.rows.bands[current.row_band];
                const _grid_band_t &across = geometry.columns.bands[current.column_band];
                if (row < down.begin || row >= down.end || column < across.begin || column >= across.end)
                {
                    continue;
                }
                float32_t zoom = geometry.zoom;
                float64_t top = (grid_axis_position(&grid->rows, row) - grid_axis_position(&grid->rows, down.begin)) *
                                    (float64_t)zoom -
                                layout.row_offsets[(uint32_t)down.slot];
                float64_t left = (grid_axis_position(&grid->columns, column) -
                                  grid_axis_position(&grid->columns, across.begin)) *
                                     (float64_t)zoom -
                                 layout.column_offsets[(uint32_t)across.slot];
                rectangle_t placed = {current.area.x + (float32_t)left, current.area.y + (float32_t)top,
                                      grid_axis_size(grid->columns, column) * zoom, grid_axis_size(grid->rows, row) * zoom};
                // A cell whose band holds it but whose pane has scrolled away from it is **in no
                // pane**, which is what this answers `{}` for: an app placing something over a
                // cell wants nothing rather than a rectangle off the edge of the grid, and a
                // hidden row or column - which occupies no space - answers the same way.
                if (placed.width <= 0.0f || placed.height <= 0.0f || placed.x + placed.width <= current.area.x ||
                    placed.y + placed.height <= current.area.y || placed.x >= current.area.x + current.area.width ||
                    placed.y >= current.area.y + current.area.height)
                {
                    return area;
                }
                return placed;
            }
            return area;
        }

        uint64_t grid_header_id(builder_t builder, grid_t *grid, grid_axis_kind_t axis, uint32_t index)
        {
            _grid_layout_t layout = {};
            _grid_geometry_t geometry = {};
            if (!grid || !_grid_reader_state(builder, grid, &layout, &geometry))
            {
                return 0;
            }
            return _grid_header_cell_id(geometry, axis, index);
        }
    } // namespace ui
} // namespace pyco
