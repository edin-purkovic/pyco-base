// pyco_base/src/ui/components/grid/headers.cpp - the header bands' panes, and the
// A1 column names.
//
// A header is a **control** and not a label: press to select the axis, drag to reorder,
// right-click for a menu, and a resize strip on its border. All four need the core's cursor, focus
// and drag machinery, so each header cell is its own item - declared inside the solve, like the
// editor's gutter zones, and read back at the top of the next frame through `interaction`, which
// answers from the resolve that already ran at `begin` for an id whose element does not exist yet.
// Declared in one place, read in another, one frame saved: the press that opens a header's context
// menu opens it now. This file declares them and draws the labels; `input.cpp` reads them back.

#include "internal.h"

namespace pyco
{
    namespace ui
    {
        uint32_t grid_column_label(uint32_t column, char *buffer, uint32_t size)
        {
            if (!buffer || !size)
            {
                return 0;
            }
            // **Base-26 with no zero**, which is what makes Z run on to AA rather than to BA: each
            // place holds 1..26 and the carry is taken before the digit rather than after it. The
            // ordinary base conversion gives A, B, ... Z, BA - a whole letter out from the first
            // wrap - and that is the mistake this exists to have made once.
            char digits[8];
            uint32_t length = 0;
            uint32_t value = column;
            do
            {
                digits[length++] = (char)('A' + (value % 26u));
                value = value / 26u;
                if (!value)
                {
                    break;
                }
                value--; // no zero digit: the place above borrows one
            } while (length < PYCO_COUNT_OF(digits));

            uint32_t written = 0;
            while (length > 0 && written + 1 < size)
            {
                buffer[written++] = digits[--length];
            }
            buffer[written] = 0;
            return written;
        }

        // A row's number, written by hand. Not `snprintf`: it is called once per visible row
        // header per frame - fifty times, before anything is drawn - and a format string parsed
        // fifty times a frame to write at most ten digits is a cost with nothing to show for it.
        // The digits are written into the tail and the run is returned from there, so there is no
        // second pass to reverse them.
        static string_t _row_number(uint32_t number, char *buffer, uint32_t size)
        {
            if (!size)
            {
                return {};
            }
            uint32_t written = 0;
            uint32_t value = number;
            do
            {
                buffer[size - 1 - written] = (char)('0' + (value % 10u));
                written++;
                value /= 10u;
            } while (value && written < size);
            return {buffer + size - written, written};
        }

        // The label a header shows when the app names none: the A1 letters across, and the
        // **1-based** number down, which is what every sheet shows and what a person types.
        static string_t _default_label(grid_axis_kind_t axis, uint32_t index, char *buffer, uint32_t size)
        {
            if (axis == grid_axis_kind_t::columns)
            {
                return {buffer, grid_column_label(index, buffer, size)};
            }
            return _row_number(index + 1u, buffer, size);
        }

        // Whether this header's own axis is entirely selected, which is what tells a whole-column
        // selection apart from a tall one. Asked of the selection's ranges and never of its cells.
        // Shared with the press, which decides from it whether a drag along the header extends the
        // selection or moves the entry.
        bool _grid_axis_selected(const grid_t &grid, grid_axis_kind_t axis, uint32_t index)
        {
            for (uint32_t range = 0; range < grid.selection.length; range++)
            {
                const grid_range_t &current = grid.selection.data[range];
                if (axis == grid_axis_kind_t::columns)
                {
                    uint32_t end = current.column_end == GRID_ALL ? grid.columns.count : current.column_end;
                    bool whole = current.row_begin == 0 && (current.row_end == GRID_ALL || current.row_end >= grid.rows.count);
                    if (whole && index >= current.column_begin && index < end)
                    {
                        return true;
                    }
                    continue;
                }
                uint32_t end = current.row_end == GRID_ALL ? grid.rows.count : current.row_end;
                bool whole = current.column_begin == 0 &&
                             (current.column_end == GRID_ALL || current.column_end >= grid.columns.count);
                if (whole && index >= current.row_begin && index < end)
                {
                    return true;
                }
            }
            return false;
        }

        // Does the selection reach this entry at all - a range crossing it, whether or not it
        // covers the axis whole? What a header is lit for: Excel and every sheet since light the
        // headers a selection spans, which is what makes "A3:C9" legible as a rectangle rather
        // than as a wash somebody has to trace the edges of. `_grid_axis_selected` is the stronger
        // question and stays a different one - the two are drawn differently.
        static bool _axis_touched(const grid_t &grid, grid_axis_kind_t axis, uint32_t index)
        {
            for (uint32_t range = 0; range < grid.selection.length; range++)
            {
                const grid_range_t &current = grid.selection.data[range];
                if (axis == grid_axis_kind_t::columns)
                {
                    uint32_t end = current.column_end == GRID_ALL ? grid.columns.count : current.column_end;
                    if (index >= current.column_begin && index < end)
                    {
                        return true;
                    }
                    continue;
                }
                uint32_t end = current.row_end == GRID_ALL ? grid.rows.count : current.row_end;
                if (index >= current.row_begin && index < end)
                {
                    return true;
                }
            }
            return false;
        }

        // The id of one header cell, and **the id the solve actually declares it at**: the shell,
        // the band strip, the pane, the cell. The pane depends on which band the entry is in - a
        // frozen column's header is declared in a different pane from a scrolling one's - so this
        // resolves it rather than assuming, and `grid_header_id` hands an app the same answer the
        // declaration produces. Two rules computing it apart is how an anchored menu comes to open
        // at the window's corner with nothing reporting why.
        uint32_t _grid_header_pane(const _grid_geometry_t &geometry, grid_axis_kind_t axis, uint32_t index)
        {
            bool columns = axis == grid_axis_kind_t::columns;
            const _grid_bands_t &along = columns ? geometry.columns : geometry.rows;
            const _grid_bands_t &across = columns ? geometry.rows : geometry.columns;
            bool has_header = across.count && across.bands[0].kind == _grid_band_kind_t::header;
            if (!has_header)
            {
                return _GRID_NO_PANE; // that axis has no header band, so no element carries this
            }
            for (uint32_t band = 0; band < along.count; band++)
            {
                if (along.bands[band].kind == _grid_band_kind_t::header || index < along.bands[band].begin ||
                    index >= along.bands[band].end)
                {
                    continue;
                }
                // Found through the pane list rather than rebuilt, so the id is the one the pane
                // was actually declared with.
                for (uint32_t entry = 0; entry < geometry.panes.count; entry++)
                {
                    const _grid_pane_t &current = geometry.panes.panes[entry];
                    const _grid_band_t &down = geometry.rows.bands[current.row_band];
                    const _grid_band_t &along_band = geometry.columns.bands[current.column_band];
                    bool matches = columns ? (down.kind == _grid_band_kind_t::header && along_band.slot == along.bands[band].slot)
                                           : (along_band.kind == _grid_band_kind_t::header && down.slot == along.bands[band].slot);
                    if (matches)
                    {
                        return entry;
                    }
                }
            }
            return _GRID_NO_PANE;
        }

        uint64_t _grid_header_pane_id(const _grid_geometry_t &geometry, grid_axis_kind_t axis, uint32_t index)
        {
            uint32_t pane = _grid_header_pane(geometry, axis, index);
            return pane == _GRID_NO_PANE ? 0 : geometry.pane_ids[pane];
        }

        uint64_t _grid_header_cell_id(const _grid_geometry_t &geometry, grid_axis_kind_t axis, uint32_t index)
        {
            uint64_t pane = _grid_header_pane_id(geometry, axis, index);
            if (!pane)
            {
                return 0;
            }
            return child_id(pane, axis == grid_axis_kind_t::columns ? "column header" : "row header", (uint64_t)index + 1);
        }

        // **A header's own default treatment.** Centred on both axes, which is what every
        // spreadsheet draws: a column of row numbers reads as a column, and a letter over a
        // column of figures belongs over the middle of it rather than pushed against its leading
        // edge. It is an ordinary `grid_style_t` handed to the drawing as the band's default, so
        // there is no case for headers in `_grid_draw_content` and an app that gives a header a
        // style index replaces it whole - alignment included.
        static const grid_style_t _HEADER_STYLE = {.horizontal = grid_align_t::center, .vertical = grid_align_t::center};

        static void _header_cell(_grid_frame_t *frame, builder_t builder, grid_axis_kind_t axis, uint32_t index,
                                 rectangle_t area, bool corner)
        {
            grid_t *grid = frame->grid;
            bool selected = !corner && _grid_axis_selected(*grid, axis, index);
            bool touched = !corner && (selected || _axis_touched(*grid, axis, index));

            box_t box = {};
            box.id = axis == grid_axis_kind_t::columns ? "column header" : "row header";
            box.key = (uint64_t)index + 1;
            box.position = position_t::absolute;
            box.offset = {area.x, area.y};
            box.width = fixed(area.width);
            box.height = fixed(area.height);
            box.overflow = overflow_t::clip;

            item_options_t options = {};
            options.buttons = POINTER_BUTTON_LEFT | POINTER_BUTTON_RIGHT;
            options.drag = true;
            options.no_blur = true; // a press on a header is not a press away from the grid's keyboard
            options.cursor = application::cursor_t::arrow;
            // **The corner is a plain box and not an item**, which is what lets the press reach
            // the shell beneath it: select-all is the shell's answer to a press on the corner, and
            // an item here would take that press and have to forward it. A header cell *is* an
            // item, because its cursor, its drag and the layer a right-click anchors all need one.
            control_state_t state = control_state_t::normal;
            element_t element = {};
            if (corner)
            {
                element = begin_box(builder, box);
            }
            else
            {
                item_t cell = begin_item(builder, box, options);
                element = cell.element;
                state = cell.state;
            }
            render_buffer_t buffer = element_render(builder, element);

            // **The ground first and the state as a wash over it**, exactly as a cell's selection
            // is: the lit states are accent at low alpha, so drawing one *instead* of the ground
            // would let whatever is behind the pane through. Three states and not two - the axis
            // selected whole, the selection merely reaching this entry, and neither - with a hover
            // reading as the strong one, since a pointer resting on a header is about to select it.
            add_rect(buffer, {0.0f, 0.0f, area.width, area.height}, {.fill = solid(frame->tokens.header)});
            bool strong = selected || state == control_state_t::hovered;
            if (strong || touched)
            {
                add_rect(buffer, {0.0f, 0.0f, area.width, area.height},
                         {.fill = solid(strong ? frame->tokens.header_active : frame->tokens.header_touched)});
            }
            float32_t hairline = 1.0f / frame->scale;
            add_rect(buffer, {area.width - hairline, 0.0f, hairline, area.height}, {.fill = solid(frame->tokens.gridline)});
            add_rect(buffer, {0.0f, area.height - hairline, area.width, hairline}, {.fill = solid(frame->tokens.gridline)});
            // **And a line on the edge the cells are on**, which is the half that survives a
            // theme whose header ground and its active ground are a few values apart - a fill
            // alone says "this header is lit" only on a preset with the contrast to spare, and
            // the line is the same accent the selection's own border is drawn in, so the eye
            // follows one mark from the header to the range.
            if (touched)
            {
                float32_t weight = GRID_ACTIVE_OUTLINE;
                rectangle_t line = axis == grid_axis_kind_t::columns
                                       ? rectangle_t{0.0f, area.height - weight, area.width, weight}
                                       : rectangle_t{area.width - weight, 0.0f, weight, area.height};
                add_rect(buffer, line, {.fill = solid(frame->tokens.active_outline)});
            }
            if (corner)
            {
                end_box(builder);
                return;
            }

            char text[32];
            grid_header_t header = {};
            if (frame->options.header)
            {
                frame->options.header(frame->options.user_data, axis, index, &header);
            }
            string_t label = header.label.length && header.label.data ? header.label
                                                                      : _default_label(axis, index, text, sizeof(text));
            grid_cell_t as_cell = {};
            as_cell.text = label;
            as_cell.style = header.style;
            as_cell.icon = header.icon;
            as_cell.draw = header.draw;
            as_cell.declare = header.declare;
            as_cell.user_data = header.user_data;
            // A header's content goes through the same function a cell's does, so the two doors an
            // app has in a cell are the same two it has in a header - a filter funnel, a sort mark
            // or a type icon is the app's drawing with nothing added here for it.
            rectangle_t local = {0.0f, 0.0f, area.width, area.height};
            // **A header has one coordinate and the other is `GRID_ALL`.** A column header is
            // about its column and about every row, which is the same thing a whole-column
            // selection says (`{0, GRID_ALL, c, c + 1}`) - and it is what lets an app's `declare`
            // tell which band it has been called in. Both were once the index, which
            // made a control in a row header and one in a column header indistinguishable.
            bool on_columns = axis == grid_axis_kind_t::columns;
            uint32_t context_row = on_columns ? GRID_ALL : index;
            uint32_t context_column = on_columns ? index : GRID_ALL;
            color_t was = frame->text_color;
            const grid_style_t *was_style = frame->default_style;
            frame->text_color = frame->tokens.header_text;
            frame->default_style = &_HEADER_STYLE;
            _grid_draw_content(frame, builder, buffer, as_cell, local, local, context_row, context_column, selected, false);
            frame->text_color = was;
            frame->default_style = was_style;
            end_box(builder);
        }

        void _grid_declare_headers(_grid_frame_t *frame, builder_t builder, uint32_t pane, const viewport_t &viewport)
        {
            grid_t *grid = frame->grid;
            const _grid_pane_t &current = frame->geometry.panes.panes[pane];
            const _grid_band_t &down = frame->geometry.rows.bands[current.row_band];
            const _grid_band_t &across = frame->geometry.columns.bands[current.column_band];
            bool column_headers = down.kind == _grid_band_kind_t::header;
            bool row_headers = across.kind == _grid_band_kind_t::header;

            // **The corner is a header of both axes** rather than a fourth kind of thing, which is
            // the whole reason the band list exists: it is simply the pane where two header bands
            // meet. Pressing it selects all.
            if (column_headers && row_headers)
            {
                _header_cell(frame, builder, grid_axis_kind_t::columns, 0, {0.0f, 0.0f, viewport.size.x, viewport.size.y},
                             true);
                return;
            }

            grid_axis_kind_t axis = column_headers ? grid_axis_kind_t::columns : grid_axis_kind_t::rows;
            grid_axis_t *map = column_headers ? &grid->columns : &grid->rows;
            const _grid_band_t &band = column_headers ? across : down;
            float32_t zoom = frame->zoom;
            uint32_t first = 0, last = 0;
            if (!_band_window(map, band, column_headers ? viewport.offset_x : viewport.offset_y,
                              column_headers ? viewport.size.x : viewport.size.y, zoom, &first, &last))
            {
                return;
            }
            float64_t origin = grid_axis_position(map, band.begin);
            float64_t offset = column_headers ? viewport.offset_x : viewport.offset_y;
            // **Stepped through the visible entries**, like every other loop over a window here: a
            // filter hides a run inside it, and `index++` walked every hidden entry to find that it
            // had nothing to draw.
            for (uint32_t index = _axis_visible_from(map, first); index <= last;
                 index = _axis_visible_from(map, index + 1))
            {
                float32_t extent = grid_axis_size(*map, index) * zoom;
                float32_t at = (float32_t)((grid_axis_position(map, index) - origin) * (float64_t)zoom - offset);
                rectangle_t area = column_headers ? rectangle_t{at, 0.0f, extent, viewport.size.y}
                                                  : rectangle_t{0.0f, at, viewport.size.x, extent};
                _header_cell(frame, builder, axis, index, area, false);
            }

            // **And the one holding a gesture, wherever it has scrolled to.** A drag along the
            // headers auto-scrolls the band under the very item that is driving it, and the core
            // sweeps `active` the moment an element stops being declared - so the drag would end
            // itself a second in, with the button still down and the selection left wherever it
            // had reached. Declared outside the window it is clipped by the pane, which is exactly
            // what should be drawn there: nothing.
            if (frame->header_gesture && frame->header_axis == axis &&
                (frame->header_index < first || frame->header_index > last) && frame->header_index >= band.begin &&
                frame->header_index < band.end)
            {
                uint32_t index = frame->header_index;
                float32_t extent = grid_axis_size(*map, index) * zoom;
                float32_t at = (float32_t)((grid_axis_position(map, index) - origin) * (float64_t)zoom - offset);
                rectangle_t area = column_headers ? rectangle_t{at, 0.0f, extent, viewport.size.y}
                                                  : rectangle_t{0.0f, at, viewport.size.x, extent};
                _header_cell(frame, builder, axis, index, area, false);
            }

            // **The strips are declared after the headings and placed absolutely over the
            // borders**, so the topmost-item rule gives them the press: a strip sharing space with
            // a heading must resize and not select. That is the table's construction and the
            // reason it is written that way there.
            //
            // They live on the **header** borders and nowhere else, which is where every
            // spreadsheet puts them - a drag on the border between two body cells is a selection,
            // not a resize - and it is also what keeps their number the header's and not the
            // viewport's.
            for (uint32_t index = _axis_visible_from(map, first); index <= last;
                 index = _axis_visible_from(map, index + 1))
            {
                float32_t extent = grid_axis_size(*map, index) * zoom;
                float32_t at = (float32_t)((grid_axis_position(map, index) - origin) * (float64_t)zoom - offset) + extent;
                box_t strip = {};
                strip.id = column_headers ? "column strip" : "row strip";
                strip.key = (uint64_t)index + 1;
                strip.position = position_t::absolute;
                strip.offset = column_headers ? vector2_t{at - GRID_BORDER_GRAB, 0.0f}
                                              : vector2_t{0.0f, at - GRID_BORDER_GRAB};
                strip.width = column_headers ? fixed(GRID_BORDER_GRAB * 2.0f) : fixed(viewport.size.x);
                strip.height = column_headers ? fixed(viewport.size.y) : fixed(GRID_BORDER_GRAB * 2.0f);

                item_options_t options = {};
                options.drag = true;
                options.drag_threshold = 0.0f; // a resize begins where the press is, as a divider's does
                options.no_blur = true;
                options.cursor = column_headers ? application::cursor_t::resize_ew : application::cursor_t::resize_ns;
                item(builder, strip, options);
            }
        }

        uint64_t _grid_strip_id(const _grid_geometry_t &geometry, grid_axis_kind_t axis, uint32_t index)
        {
            uint64_t header = _grid_header_cell_id(geometry, axis, index);
            if (!header)
            {
                return 0;
            }
            // The strip is a sibling of the header cell, so its path is the header's with a
            // different name - derived from the one function that knows which pane either is in.
            return child_id(_grid_header_pane_id(geometry, axis, index),
                            axis == grid_axis_kind_t::columns ? "column strip" : "row strip", (uint64_t)index + 1);
        }
    } // namespace ui
} // namespace pyco
