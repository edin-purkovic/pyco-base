// pyco_base/src/ui/components/table.cpp - the table view on the ui core.
//
// This file begins with the part that is not a component at all: the column geometry. It is pure
// arithmetic over the caller's columns and the widths the person has dragged, it belongs to the
// table's own state rather than to the layout, and both the header and the body declare from it -
// which is what keeps a cell under its own heading without either of them measuring the other.
// Declaration never reads this frame's solve, so nothing here can be answered by asking the
// solver; and the data grid wants exactly this model at sixteen thousand columns,
// where a running sum per cell would not do.
//
// The scope is settled: this is the inspector-grade table - dozens of columns, thousands of rows.
// The spreadsheet-grade grid is its own component; what it inherits from
// here is this model, the frozen-pane construction and the selection conventions, not the API.

#include "pyco_base.h"
#include "internal.h"

namespace pyco
{
    namespace ui
    {
        void _table_ensure_lists(table_t *table)
        {
            if (!table->allocator)
            {
                table->allocator = allocator_default();
            }
            if (!table->selection.allocator)
            {
                table->selection.allocator = table->allocator;
            }
            if (!table->widths.allocator)
            {
                table->widths.allocator = table->allocator;
            }
        }

        float32_t _table_stored_width(const table_column_width_t *stored, uint32_t stored_count, uint64_t column)
        {
            for (uint32_t index = 0; index < stored_count; index++)
            {
                if (stored[index].column == column)
                {
                    return stored[index].width;
                }
            }
            return 0.0f;
        }

        void _table_store_width(list_t<table_column_width_t> *stored, uint64_t column, float32_t width)
        {
            for (uint32_t index = 0; index < stored->length; index++)
            {
                if (stored->data[index].column == column)
                {
                    stored->data[index].width = width;
                    return;
                }
            }
            list_push(stored, {column, width});
        }

        float32_t _table_columns(const table_column_t *columns, uint32_t count, const table_column_width_t *stored, uint32_t stored_count, float32_t region, _table_column_layout_t *layout)
        {
            // Two passes, because a stretch column's share is what the fixed ones leave. A column
            // is fixed when it names a width or the person has dragged one; a width of 0 with no
            // override is the caller asking for the leftover room.
            float32_t fixed_total = 0.0f;
            uint32_t stretch_count = 0;
            for (uint32_t index = 0; index < count; index++)
            {
                float32_t floor = columns[index].minimum_width > 0.0f ? columns[index].minimum_width : TABLE_MINIMUM_COLUMN_WIDTH;
                float32_t resized = _table_stored_width(stored, stored_count, columns[index].id);
                float32_t width = resized > 0.0f ? resized : columns[index].width;
                if (width > 0.0f)
                {
                    layout[index].width = width > floor ? width : floor;
                    fixed_total += layout[index].width;
                }
                else
                {
                    layout[index].width = 0.0f; // decided below, once the fixed ones are known
                    stretch_count++;
                }
            }

            if (stretch_count > 0)
            {
                float32_t leftover = region - fixed_total;
                float32_t share = leftover > 0.0f ? leftover / (float32_t)stretch_count : 0.0f;
                for (uint32_t index = 0; index < count; index++)
                {
                    if (layout[index].width > 0.0f)
                    {
                        continue;
                    }
                    float32_t floor = columns[index].minimum_width > 0.0f ? columns[index].minimum_width : TABLE_MINIMUM_COLUMN_WIDTH;
                    layout[index].width = share > floor ? share : floor;
                }
            }

            float32_t offset = 0.0f;
            for (uint32_t index = 0; index < count; index++)
            {
                layout[index].offset = offset;
                offset += layout[index].width;
            }
            return offset;
        }

        // What the table keeps that is not the caller's: the resize in flight. It is not in
        // `table_t` for the reason the tree's half-typed word is not - a caller persisting a
        // table through a settings record has no business storing which border is being
        // dragged. The width at the press and the slack the stretch columns held *then* are
        // captured once, because a limit recomputed from the live layout is a limit the drag's
        // own writes move, and the growth would walk forward frame after frame.
        struct _table_state_t
        {
            uint64_t drag_column;
            float32_t drag_start_width;
            float32_t drag_slack;
            // The reorder in flight. The slot is remembered rather than read at the release
            // for the reason the tree's drop level is: by the frame `drag_ended` is reported
            // the gesture has let the pointer go, and an item reads it only while it is active.
            uint64_t reorder_column;
            uint32_t reorder_slot;
        };

        // **What a frame of the table says to the frame after, and no state**:
        // the tree's two pointers into the frame's own memory, a `frame` kind's - kept in the
        // table's own entry they were other bytes every frame, and a table whose rows carry a
        // drag or take a drop never let its context rest.
        struct _table_frame_t
        {
            // The frame's record of what a drag from a row carries (the lists'), which the
            // provider is asked out of in the next frame's input: read once, the frame after.
            const _list_drag_t *carried;
            // The rows this frame declared, where they take drops, for the frame after to ask
            // which of them a drop was told on (the lists' own).
            const _list_rows_t *declared;
        };

        // The chords the table owns while it has the keyboard. Enter is here rather than left
        // to the core's activation keys because it activates the *active row*, not the table.
        constexpr chord_t TABLE_CHORDS[] = {
            {application::key_t::down, MODIFIER_ANY},
            {application::key_t::up, MODIFIER_ANY},
            {application::key_t::home, MODIFIER_ANY},
            {application::key_t::end, MODIFIER_ANY},
            {application::key_t::page_down, MODIFIER_ANY},
            {application::key_t::page_up, MODIFIER_ANY},
            {application::key_t::enter, 0},
        };
        constexpr uint32_t TABLE_CHORD_COUNT = (uint32_t)PYCO_COUNT_OF(TABLE_CHORDS);

        constexpr const char *TABLE_STATE_KIND = "ui.table";
        constexpr const char *TABLE_FRAME_KIND = "ui.table.frame";
        constexpr uint32_t TABLE_SLACK_ROWS = 2;
        constexpr float32_t TABLE_DIVIDER_GRAB = 8.0f; // points either side of a column border: a target a pointer can actually hit

        static state_kind_t _table_kind(context_t owner)
        {
            return register_state(owner, TABLE_STATE_KIND, sizeof(_table_state_t), alignof(_table_state_t), state_lifetime_t::while_declared);
        }

        static state_kind_t _table_frame_kind(context_t owner)
        {
            return register_state(owner, TABLE_FRAME_KIND, sizeof(_table_frame_t), alignof(_table_frame_t), state_lifetime_t::frame);
        }

        struct _table_geometry_t
        {
            float32_t row_height;
            float32_t header_height;
            float32_t padding; // a cell's inset at either end
            float32_t gap;     // between an icon and its text
            float32_t chevron; // the sort mark's box
        };

        static _table_geometry_t _table_geometry(builder_t builder)
        {
            _metrics_t metrics = _metrics(builder);
            _table_geometry_t geometry = {};
            geometry.row_height = metrics.control_height;
            geometry.header_height = metrics.control_height;
            geometry.padding = metrics.padding_x;
            geometry.gap = metrics.spacing_x * 0.5f;
            geometry.chevron = metrics.font_size * 0.5f;
            return geometry;
        }

        // The sort mark: up for ascending, down for descending, drawn rather than taken from
        // an icon set for the reason the tree's expander is - it is two strokes, and a table
        // that needed an icon set registered before it could show its sort order would be a
        // poor table.
        static void _table_chevron(render_buffer_t buffer, vector2_t center, float32_t size, color_t color, bool descending)
        {
            float32_t half = size * 0.5f;
            vector2_t arms[3] = {};
            if (descending)
            {
                arms[0] = {center.x - half, center.y - half * 0.5f};
                arms[1] = {center.x, center.y + half * 0.5f};
                arms[2] = {center.x + half, center.y - half * 0.5f};
            }
            else
            {
                arms[0] = {center.x - half, center.y + half * 0.5f};
                arms[1] = {center.x, center.y - half * 0.5f};
                arms[2] = {center.x + half, center.y + half * 0.5f};
            }
            add_stroke(buffer, arms, 3, {.paint = solid(color), .width = pixels(1.5f), .join = shapes::join_t::round, .cap = shapes::cap_t::round});
        }

        // One cell's content, header or body: an optional icon then the text, clipped to the
        // column. The box is the column's width less its padding, and it clips - so a value
        // too long for its column stops at the edge instead of running under the next one.
        static void _table_cell_content(builder_t builder, const table_cell_t &cell, const _table_geometry_t &geometry, float32_t width, bool right_aligned, bool dimmed, source_t source)
        {
            const theme_t &tokens = theme(builder);
            begin_box(builder,
                      {.width = fixed(width),
                       .height = grow(),
                       .direction = direction_t::row,
                       .gap = points(geometry.gap),
                       .align_x = right_aligned ? alignment_t::end : alignment_t::start,
                       .align_y = alignment_t::center,
                       .overflow = overflow_t::clip,
                       .source = source},
                      source);
            if (cell.figures && cell.icon < cell.figures->count)
            {
                icon(builder, *cell.figures, cell.icon, {.size = geometry.chevron * 2.0f, .paint = solid(dimmed || cell.dimmed ? tokens.text_muted : tokens.text), .source = source}, source);
            }
            if (cell.text && cell.text[0])
            {
                text(builder, cell.text,
                     {.truncate = pyco::text::truncate_t::end,
                      .style = {.text = solid(dimmed || cell.dimmed ? tokens.text_muted : tokens.text)},
                      .source = source},
                     source);
            }
            end_box(builder);
        }

        // Everything one row's declaration needs, so the row function takes one argument.
        struct _table_pass_t
        {
            table_t *table;
            const table_column_t *columns;
            const _table_column_layout_t *layout;
            uint32_t column_count;
            const uint64_t *rows;
            const uint32_t *visible; // indices into `rows`, in display order: what the filter left
            uint32_t visible_count;
            const table_options_t *options;
            table_event_t *event;
            _table_geometry_t geometry;
            uint64_t table_id;
            uint64_t body_id;
            float32_t content_width;
            float32_t region;        // the room the columns were resolved against: what a strip has to be inside to be declared
            uint32_t dragged_column; // while a header is being dragged: which one, and where it would land
            uint32_t drop_slot;
            bool show_active;
            _list_drag_t *carries; // a drag from a row carries the app's formats (drag_provide): the frame's block every row's record points at; null = it does not
            uint64_t dragged;      // the row a drag in flight from this table began on, out of the drag's own bytes; 0 = none of this table's
            const void *carried;   // ... and those bytes, which name every row it carries: what "among those dragged" is asked of
            size_t carried_size;
            const char *const *announces; // what a row's source announces: the lists' own format, then the app's
            uint64_t drag_began;          // the row a drag of the table's began on in this frame's events
            _list_rows_t *declares;       // the rows this frame declares, written down for the next one; null = the rows take no drop
        };

        // Which insertion slot a pointer at `x` (in the content's own space) names: the nearest
        // column border, counted as an index into the caller's column array. A column dropped
        // on a slot on either side of itself has not moved.
        static uint32_t _table_reorder_slot(const _table_pass_t *pass, float32_t x)
        {
            uint32_t nearest = 0;
            float32_t best = -1.0f;
            for (uint32_t slot = 0; slot <= pass->column_count; slot++)
            {
                float32_t border = slot == pass->column_count ? pass->content_width : pass->layout[slot].offset;
                float32_t distance = border > x ? border - x : x - border;
                if (best < 0.0f || distance < best)
                {
                    best = distance;
                    nearest = slot;
                }
            }
            return nearest;
        }

        // The rules that turn a list of rows into a grid of cells: one on every column border,
        // and one along the bottom edge of the strip that asked for them. They are drawn per
        // row rather than once over the body because that is what survives both the
        // virtualisation and the horizontal scroll - only the visible rows are declared at
        // all, and each one is already placed where its own rules belong. `border` and never
        // `divider`: divider is every preset's `background_recessed` value, which is invisible
        // on the surface a table's rows sit on.
        static void _table_gridlines(builder_t builder, element_t element, const _table_pass_t *pass, float32_t height, bool underline)
        {
            const theme_t &tokens = theme(builder);
            render_buffer_t buffer = element_render(builder, element);
            stroke_t rule = {.width = pixels(1.0f), .paint = solid(tokens.border)};
            for (uint32_t column = 0; column + 1 < pass->column_count; column++)
            {
                float32_t border = pass->layout[column].offset + pass->layout[column].width;
                vector2_t line[2] = {{border, 0.0f}, {border, height}};
                add_stroke(buffer, line, 2, rule);
            }
            if (underline)
            {
                vector2_t line[2] = {{0.0f, height}, {pass->content_width, height}};
                add_stroke(buffer, line, 2, rule);
            }
        }

        // The header: one item per column, and a divider item on each border. The divider is
        // declared *after* the header cells and positioned absolutely over the border, so the
        // topmost item wins the press - a grab strip that overlapped a header cell would
        // otherwise be the cell's, and the resize would sort the column instead.
        static void _table_header(builder_t builder, _table_pass_t *pass, _table_state_t *live, source_t source)
        {
            const theme_t &tokens = theme(builder);
            const _table_geometry_t &geometry = pass->geometry;
            table_t *table = pass->table;

            element_t header_strip = begin_box(builder,
                                               {.id = "header",
                                                .width = fixed(pass->content_width),
                                                .height = fixed(geometry.header_height),
                                                .direction = direction_t::row,
                                                .style = {.fill = solid(tokens.background_recessed)},
                                                .source = source},
                                               source);
            for (uint32_t column = 0; column < pass->column_count; column++)
            {
                const table_column_t &description = pass->columns[column];
                bool sorted_here = table->sort_column == description.id;
                // Named by what it says and keyed by where it is, the rule every cell a test
                // or the inspector has to find follows: two columns may share a heading, and
                // the id alone would then be a duplicate.
                const char *heading_name = description.label ? description.label : "column";
                uint64_t cell_id = id(builder, heading_name, description.id);
                item_t before = interaction(builder, cell_id);
                box_t cell = {};
                cell.id = heading_name;
                cell.key = description.id;
                cell.width = fixed(pass->layout[column].width);
                cell.height = grow();
                cell.direction = direction_t::row;
                cell.gap = points(geometry.gap);
                cell.align_y = alignment_t::center;
                cell.padding = edges(geometry.padding, 0.0f);
                cell.overflow = overflow_t::clip;
                cell.source = source;
                if (description.sortable)
                {
                    color_t cell_fill = _state_fill(builder, before.id, before.state, {}, tokens.surface_hovered, {});
                    if (cell_fill.a > 0.0f)
                    {
                        cell.style.fill = solid(cell_fill);
                    }
                }
                item_options_t taken = {};
                taken.buttons = description.sortable || pass->options->reorder_columns ? POINTER_BUTTON_LEFT : 0;
                taken.drag = pass->options->reorder_columns;
                taken.no_blur = true;
                taken.no_focus_ring = true;
                taken.cursor = description.sortable ? application::cursor_t::pointer : application::cursor_t::arrow;
                taken.role = description.sortable ? role_t::button : role_t::table_cell;
                taken.label = description.label;
                item_t header = begin_item(builder, cell, taken, source);

                // The chevron is packed with the label rather than pinned to the far edge: a
                // right-aligned column would otherwise put its mark where its digits are.
                float32_t label_room = pass->layout[column].width - geometry.padding * 2.0f;
                if (sorted_here)
                {
                    label_room -= geometry.chevron * 2.0f + geometry.gap;
                }
                table_cell_t heading = {};
                heading.text = description.label;
                heading.dimmed = true;
                _table_cell_content(builder, heading, geometry, label_room > 0.0f ? label_room : 0.0f, description.right_aligned, true, source);
                if (sorted_here)
                {
                    element_t mark = box(builder, {.width = fixed(geometry.chevron * 2.0f), .height = grow(), .source = source}, source);
                    _table_chevron(element_render(builder, mark), {geometry.chevron, geometry.header_height * 0.5f}, geometry.chevron, tokens.text, table->sort_descending);
                }
                end_box(builder);

                if (header.clicked && description.sortable)
                {
                    // A drag never reports `clicked`, so the two gestures do not fight: a
                    // press that stays put sorts, one that travels reorders. The same column
                    // again turns the order over; a different one starts ascending, which is
                    // what every file list does.
                    table->sort_descending = sorted_here ? !table->sort_descending : false;
                    table->sort_column = description.id;
                    pass->event->sorted = description.id;
                }

                // The reorder gesture. The pointer is read in the header cell's own space -
                // an item goes on reading it wherever the drag has gone, for as long as it is
                // active - and put back into the content's, where the column borders are.
                if (header.dragging)
                {
                    float32_t local = header.pointer.x / header.scale; // last frame's pixels, by the scale they were solved at
                    live->reorder_column = description.id;
                    live->reorder_slot = _table_reorder_slot(pass, pass->layout[column].offset + local);
                    pass->dragged_column = column;
                    pass->drop_slot = live->reorder_slot;
                }
                // **A heading is a part of the table**, `no_blur` so that its press takes the keyboard
                // from nothing: at the end of its gesture - a sort's click, the end of its own reorder
                // drag - it gives the table the keyboard, as a row does.
                if (header.clicked || header.drag_ended)
                {
                    focus(builder, pass->table_id, focus_reason_t::pointer);
                }
                if (header.drag_ended && live->reorder_column == description.id)
                {
                    // A slot on either side of the column is where it already is, so nothing
                    // moved: reporting it would be a reorder event for a column that stayed.
                    if (live->reorder_slot != column && live->reorder_slot != column + 1)
                    {
                        pass->event->reordered = description.id;
                        // The slot counts borders in the array as it stands; taking the column
                        // out first shifts every slot after it down by one.
                        pass->event->reordered_to = live->reorder_slot > column ? live->reorder_slot - 1 : live->reorder_slot;
                    }
                    live->reorder_column = 0;
                }
            }

            if (pass->options->gridlines)
            {
                _table_gridlines(builder, header_strip, pass, geometry.header_height, true);
            }

            // The ghost and the insertion line, drawn after every heading so no later one
            // covers them, and into the header's own buffer so both are clipped to it - a
            // column can only be dropped among the columns, so neither needs a layer of its
            // own to escape into.
            if (pass->dragged_column < pass->column_count)
            {
                render_buffer_t buffer = element_render(builder, header_strip);
                const _table_column_layout_t &dragged = pass->layout[pass->dragged_column];
                color_t tint = tokens.accent;
                tint.a *= 0.20f;
                add_rect(buffer, {dragged.offset, 0.0f, dragged.width, geometry.header_height}, {.fill = solid(tint)});
                float32_t border = pass->drop_slot == pass->column_count ? pass->content_width : pass->layout[pass->drop_slot].offset;
                vector2_t line[2] = {{border, 0.0f}, {border, geometry.header_height}};
                add_stroke(buffer, line, 2, {.paint = solid(tokens.accent), .width = points(2.0f)});
            }
            end_box(builder);
        }

        // The selection rule is `_selection_press`, shared with the tree and the property grid;
        // what is left is mapping its positions back to this table's row ids.
        static void _table_apply_selection(_table_pass_t *pass, uint32_t position, bool additive, bool range)
        {
            table_t *table = pass->table;
            uint64_t anchor_id = table->anchor ? table->anchor : table->active;
            int32_t anchor = -1;
            for (uint32_t scan = 0; anchor_id != 0 && scan < pass->visible_count; scan++)
            {
                if (pass->rows[pass->visible[scan]] == anchor_id)
                {
                    anchor = (int32_t)scan;
                    break;
                }
            }
            _selection_press_t press = _selection_press(anchor, position, additive, range, pass->options->multiple_selection);
            if (press.replace && _id_set_range_room(&table->selection, press.low, press.high)) // refused: the selection as it was, said
            {
                table->selection.length = 0;
                for (uint32_t scan = press.low; scan <= press.high; scan++)
                {
                    _id_set_listed(&table->selection, pass->rows[pass->visible[scan]], true); // into the room had
                }
            }
            else if (press.toggle)
            {
                uint64_t id = pass->rows[pass->visible[press.low]];
                _id_set_listed(&table->selection, id, !_id_listed(table->selection.data, table->selection.length, id));
            }
            table->active = pass->rows[pass->visible[position]]; // the cursor always follows the press
            if (press.set_anchor)
            {
                table->anchor = table->active;
            }
            pass->event->selection_changed = true;
        }

        // One row: its fill, its cells, and the press that selects it. The row's own state is
        // read before its box is handed over, as every control here does, so a click shows its
        // selection on the frame it happens rather than the frame after.
        static void _table_row_declare(builder_t builder, _table_pass_t *pass, uint32_t position, source_t source)
        {
            const theme_t &tokens = theme(builder);
            const _table_geometry_t &geometry = pass->geometry;
            table_t *table = pass->table;
            uint32_t row_index = pass->visible[position];
            uint64_t row_id = pass->rows[row_index];
            bool selected = _id_listed(table->selection.data, table->selection.length, row_id);

            uint64_t element_row_id = id(builder, "row", row_id);
            _list_rows_add(pass->declares, row_id, element_row_id);
            item_t before = interaction(builder, element_row_id);
            box_t row = {};
            row.id = "row";
            row.key = row_id;
            row.width = fixed(pass->content_width);
            row.height = fixed(geometry.row_height);
            row.direction = direction_t::row;
            row.source = source;
            // Active over hovered over selected over the stripe, which is the tree's order and
            // has to stay the tree's: two list-shaped components that shade a row differently
            // read as two libraries.
            // `surface_active` whole for a selection, not a fraction of it: a stripe is only a
            // few percent off the page and a softened selection lands on the same value, which
            // is a selection nobody can see. Measured, not guessed - 48 against a stripe's 49.
            color_t rest = selected ? tokens.surface_active
                                    : (pass->options->striped && (position & 1) != 0 && tokens.table_stripe.a > 0.0f ? tokens.table_stripe : color_t{});
            color_t row_fill = _state_fill(builder, before.id, before.state, rest, tokens.surface_hovered, tokens.surface_active, rest);
            if (row_fill.a > 0.0f)
            {
                row.style.fill = solid(row_fill);
            }
            // The active row carries the ring while the *keyboard* is driving: it is the row
            // the arrows move from, which is a different thing from the rows selected, and a
            // mouse user has no use for it.
            if (pass->show_active && table->active == row_id)
            {
                row.style.border = solid(tokens.focus_ring);
                row.style.border_width = pixels(1.0f);
            }
            item_options_t taken = {};
            taken.buttons = POINTER_BUTTON_LEFT | POINTER_BUTTON_RIGHT;
            taken.no_blur = true; // the keyboard belongs to the table, not to a row
            taken.no_focus_ring = true;
            taken.role = role_t::list_item;
            // What a drag from this row carries: the lists' own format - this table, this row and
            // every row carried, which is how the table knows the drag in flight as its own and
            // which rows are among those dragged - and the app's formats, all of them built at the
            // threshold by the lists' provider, which is handed this row (internal.h, "a drag from
            // a list").
            drag_source_t row_source = {};
            // The image is the row's first cell - its icon and its text - which is pulled here,
            // once, and is the cell the row then draws: `cell` is asked once a visible cell a
            // frame, whether or not the table carries.
            table_cell_t first = {};
            bool first_pulled = pass->carries && pass->column_count > 0;
            if (first_pulled)
            {
                pass->options->cell(pass->options->user_data, row_index, row_id, pass->columns[0].id, &first);
            }
            if (pass->carries)
            {
                row_source.formats = pass->announces;
                row_source.format_count = pass->options->drag_format_count + 1;
                row_source.provide = _list_drag_provide;
                row_source.user_data = _list_drag_item(frame_allocator(builder), pass->carries, row_id); // the frame's: read in the next frame's input, whatever became of the table
                row_source.operations = pass->options->drag_operations ? pass->options->drag_operations : application::DROP_COPY;
                // how many are carried: the selection when this row is in it, this row alone when not
                row_source.image = {.figures = first.figures, .icon = first.icon, .label = first.text, .count = selected ? table->selection.length : 1};
                taken.drag_source = &row_source;
            }
            // A row among those dragged - the rows the drag's own bytes name: the one it began on
            // and, where that was in the selection as the drag began, every row selected then -
            // takes nothing of its own drag, wherever the selection has gone since. That is asked
            // first, and the app's own answer (`row_takes`) only of a row that is not one of them.
            bool among_dragged = pass->dragged != 0 && _list_drag_carries(pass->carried, pass->carried_size, pass->table_id, row_id);
            if (pass->options->drop_target && !among_dragged && (!pass->options->row_takes || pass->options->row_takes(pass->options->user_data, row_index, row_id)))
            {
                taken.drop_target = pass->options->drop_target;
            }
            item_t item = begin_item(builder, row, taken, source);
            if (item.hovered)
            {
                pass->event->hovered = row_id;
            }
            if (pass->options->gridlines)
            {
                // Under the cells: an element's own buffer is emitted after its fill and
                // before its children, which is where a rule belongs.
                _table_gridlines(builder, item.element, pass, geometry.row_height, true);
            }
            for (uint32_t column = 0; column < pass->column_count; column++)
            {
                table_cell_t cell = first;
                if (column > 0 || !first_pulled)
                {
                    cell = {};
                    pass->options->cell(pass->options->user_data, row_index, row_id, pass->columns[column].id, &cell);
                }
                begin_box(builder,
                          {.id = "cell",
                           .key = pass->columns[column].id,
                           .width = fixed(pass->layout[column].width),
                           .height = grow(),
                           .padding = edges(geometry.padding, 0.0f),
                           .overflow = overflow_t::clip,
                           .source = source},
                          source);
                float32_t cell_room = pass->layout[column].width - geometry.padding * 2.0f;
                _table_cell_content(builder, cell, geometry, cell_room > 0.0f ? cell_room : 0.0f, pass->columns[column].right_aligned, false, source);
                end_box(builder);
            }
            if (pass->options->row_callback)
            {
                table_row_t info = {};
                info.id = row_id;
                info.row_index = row_index;
                info.item = item;
                info.selected = selected;
                pass->options->row_callback(pass->options->user_data, builder, info);
            }
            end_box(builder);

            // A drag that begins on a row: what it carries becomes the selection, once every row
            // has said what it has to say (`table_view`, after the rows).
            if (item.drag_started && pass->carries)
            {
                pass->drag_began = row_id;
            }
            if (item.clicked)
            {
                uint32_t held = modifiers(builder);
                _table_apply_selection(pass, position, (held & application::MODIFIER_CONTROL) != 0 || (held & application::MODIFIER_SUPER) != 0,
                                       (held & application::MODIFIER_SHIFT) != 0);
                focus(builder, pass->table_id, focus_reason_t::pointer);
            }
            if (item.double_clicked)
            {
                pass->event->activated = row_id;
            }
            if (item.right_clicked)
            {
                // A context click on an unselected row selects it first: acting on something
                // that is not visibly selected is how a menu deletes the wrong thing.
                if (!selected)
                {
                    _table_apply_selection(pass, position, false, false);
                }
                pass->event->context_menu = row_id;
                focus(builder, pass->table_id, focus_reason_t::pointer);
            }
        }

        // The grab strips over the column borders, declared last and placed absolutely so the
        // topmost item takes the press: a strip that shared its space with a header cell would
        // sort the column instead of resizing it, which is the same trap the property grid's
        // divider fell into on the imgui engine.
        //
        // A drag is absolute travel from the press (`item_t::drag_total`) over the width the
        // column had *then*, never accumulated deltas - and its growth stops where the stretch
        // columns would go under their floors, measured once at the press for the same reason:
        // a limit recomputed from the live layout is a limit the drag's own writes move, and
        // the growth would walk forward frame after frame.
        // What the stretch columns other than `except` hold above their floors: what a drag may
        // still take before one of them would break. Growth stops there rather than pushing the
        // table into horizontal scroll, which is not something a resize should do silently -
        // and it is measured once, at the press, because a limit recomputed from the live
        // layout is a limit the drag's own writes move.
        static float32_t _table_stretch_slack(const _table_pass_t *pass, uint64_t except)
        {
            float32_t slack = 0.0f;
            for (uint32_t column = 0; column < pass->column_count; column++)
            {
                const table_column_t &description = pass->columns[column];
                if (description.id == except || description.width > 0.0f)
                {
                    continue;
                }
                if (_table_stored_width(pass->table->widths.data, pass->table->widths.length, description.id) > 0.0f)
                {
                    continue; // resized once, so it is a fixed column now
                }
                float32_t floor = description.minimum_width > 0.0f ? description.minimum_width : TABLE_MINIMUM_COLUMN_WIDTH;
                float32_t room = pass->layout[column].width - floor;
                slack += room > 0.0f ? room : 0.0f;
            }
            return slack;
        }

        static void _table_dividers(builder_t builder, _table_pass_t *pass, _table_state_t *live, float32_t total_height, source_t source)
        {
            const theme_t &tokens = theme(builder);
            table_t *table = pass->table;
            // The strips are declared in the table frame's space and the body scrolls sideways
            // under them, so the offset the header is drawn with is taken off here too - or a
            // floored table scrolled sideways has every strip on the wrong border. A border
            // scrolled out of the region gets no strip at all: the frame does not clip, and a
            // strip past its edge would sit over whatever is beside the table.
            float32_t shift = (float32_t)scroll_offset(builder, pass->body_id).x;
            for (uint32_t column = 0; column + 1 <= pass->column_count; column++)
            {
                const table_column_t &description = pass->columns[column];
                float32_t border = pass->layout[column].offset + pass->layout[column].width - shift;
                if (border < -TABLE_DIVIDER_GRAB * 0.5f || border > pass->region + TABLE_DIVIDER_GRAB * 0.5f)
                {
                    continue;
                }
                item_t strip = item(builder,
                                    {.id = "divider",
                                     .key = description.id,
                                     .width = fixed(TABLE_DIVIDER_GRAB),
                                     .height = fixed(total_height),
                                     .position = position_t::absolute,
                                     .offset = {border - TABLE_DIVIDER_GRAB * 0.5f, 0.0f},
                                     .source = source},
                                    {.drag = true, .no_blur = true, .no_focus_ring = true, .cursor = application::cursor_t::resize_ew, .role = role_t::separator, .label = description.label},
                                    source);
                if (strip.hovered || strip.dragging)
                {
                    render_buffer_t buffer = element_render(builder, strip.element);
                    vector2_t line[2] = {{TABLE_DIVIDER_GRAB * 0.5f, 0.0f}, {TABLE_DIVIDER_GRAB * 0.5f, total_height}};
                    add_stroke(buffer, line, 2, {.paint = solid(tokens.accent), .width = pixels(1.0f)});
                }
                if (strip.drag_started)
                {
                    live->drag_column = description.id;
                    live->drag_start_width = pass->layout[column].width;
                    live->drag_slack = _table_stretch_slack(pass, description.id);
                }
                if (strip.dragging && live->drag_column == description.id)
                {
                    float32_t floor = description.minimum_width > 0.0f ? description.minimum_width : TABLE_MINIMUM_COLUMN_WIDTH;
                    float32_t wanted = live->drag_start_width + strip.drag_total.x / maximum(scale(builder), 0.001f);
                    float32_t ceiling = live->drag_start_width + live->drag_slack;
                    wanted = wanted < ceiling ? wanted : ceiling;
                    wanted = wanted > floor ? wanted : floor;
                    if (fabsf(wanted - _table_stored_width(table->widths.data, table->widths.length, description.id)) > 0.25f)
                    {
                        _table_store_width(&table->widths, description.id, wanted);
                        pass->event->resized = description.id;
                    }
                }
                if (strip.drag_ended && live->drag_column == description.id)
                {
                    live->drag_column = 0;
                }
                // A column's border is a part of the table too: the end of its gesture gives the table
                // the keyboard, as its heading's does.
                if (strip.clicked || strip.drag_ended)
                {
                    focus(builder, pass->table_id, focus_reason_t::pointer);
                }
            }
        }

        table_event_t table_view(builder_t builder, table_t *table, const table_column_t *columns, uint32_t column_count,
                                 const uint64_t *rows, uint32_t row_count, const table_options_t &options, source_t source)
        {
            table_event_t event = {};
            if (!table)
            {
                set_error("ui::table_view: a table_t is required");
                return event;
            }
            if (!columns || column_count == 0 || !options.cell)
            {
                set_error("ui::table_view: columns and the cell callback are required");
                return event;
            }
            if (column_count > MAXIMUM_TABLE_COLUMNS)
            {
                set_error("ui::table_view: at most %u columns", MAXIMUM_TABLE_COLUMNS);
                column_count = MAXIMUM_TABLE_COLUMNS;
            }
            _table_ensure_lists(table);
            if (!rows)
            {
                row_count = 0;
            }

            context_t owner = context(builder);
            state_kind_t kind = _table_kind(owner);
            // The state struct is the identity, exactly as the tree's is: one table_t is one
            // table, wherever in the element tree it is declared.
            uint64_t table_id = id(builder, "table", (uint64_t)(uintptr_t)table);
            uint64_t body_id = child_id(table_id, "body");
            const _table_state_t *stored = (const _table_state_t *)state(builder, table_id, kind);
            _table_state_t live = stored ? *stored : _table_state_t{};
            state_kind_t frame_kind = _table_frame_kind(owner);
            const _table_frame_t *previous = (const _table_frame_t *)state(builder, table_id, frame_kind); // the frame before's word, or none

            _table_geometry_t geometry = _table_geometry(builder);
            allocator_t *temporary = allocator_temporary();

            // The filter asks the cell callback once per row per column, so it runs over every
            // row rather than only the visible ones - which is what a filter is: the rows it
            // leaves are what the viewport then shows a screenful of.
            uint32_t *visible = row_count > 0 ? allocate_array<uint32_t>(temporary, row_count) : nullptr;
            uint32_t visible_count = 0;
            bool filtering = options.filter && options.filter[0] != 0;
            for (uint32_t row_index = 0; row_index < row_count; row_index++)
            {
                bool keep = !filtering;
                for (uint32_t column = 0; !keep && column < column_count; column++)
                {
                    table_cell_t cell = {};
                    options.cell(options.user_data, row_index, rows[row_index], columns[column].id, &cell);
                    keep = _label_matches(cell.text, options.filter);
                }
                if (keep)
                {
                    visible[visible_count++] = row_index;
                }
            }

            // Last frame's pixels into points by the scale they were solved at,
            // never this frame's: the two part while a zoom moves.
            element_result_t body_was = element_result(builder, body_id);
            float32_t viewport_height = body_was.rectangle.height / body_was.scale;
            float32_t region = body_was.rectangle.width / body_was.scale;
            if (region <= 0.0f)
            {
                region = frame_size(builder).x; // the first frame, before anything has been solved: an estimate in the window's points, which the frame after measures
            }
            // The vertical track is drawn over the far edge of the content, so the columns get
            // the room less what a thumb covers - otherwise the last column's text runs under it.
            if ((float32_t)visible_count * geometry.row_height > viewport_height && viewport_height > 0.0f)
            {
                region -= scrollbar_width(builder);
            }

            _table_column_layout_t layout[MAXIMUM_TABLE_COLUMNS] = {};
            float32_t content_width = _table_columns(columns, column_count, table->widths.data, table->widths.length, region, layout);

            item_options_t keys = {};
            keys.focusable = true;
            keys.tab_stop = true;
            keys.no_activation_keys = true; // Enter activates a row here, it does not press the table
            keys.no_focus_ring = true;      // the active row wears it, which is the row the arrows move from
            keys.role = role_t::list;
            keys.focus_keys = TABLE_CHORDS; // every frame: the frame the keyboard arrives in is routed by this one's
            keys.focus_key_count = TABLE_CHORD_COUNT;
            box_t frame = {};
            frame.id = "table";
            frame.key = (uint64_t)(uintptr_t)table;
            frame.width = grow();
            frame.height = options.height > 0.0f ? fixed(options.height) : grow();
            frame.source = source;
            item_t table_item = begin_item(builder, frame, keys, source);

            _table_pass_t pass = {};
            pass.table = table;
            pass.columns = columns;
            pass.layout = layout;
            pass.column_count = column_count;
            pass.rows = rows;
            pass.visible = visible;
            pass.visible_count = visible_count;
            pass.options = &options;
            pass.event = &event;
            pass.geometry = geometry;
            pass.table_id = table_id;
            pass.body_id = body_id;
            pass.content_width = content_width;
            pass.region = region;
            pass.dragged_column = column_count; // none
            // The drag in flight, if it is one of this table's rows: which row, out of its own
            // bytes. And what a drag from a row carries of the app's: the provider as the options
            // say it now, in a block of the frame's that each row's record points at.
            const void *carried_bytes = nullptr;
            size_t carried_size = 0;
            if (drag_data(builder, LIST_ITEM_FORMAT.text, &carried_bytes, &carried_size))
            {
                pass.dragged = _list_drag_from(carried_bytes, carried_size, table_id);
                pass.carried = carried_bytes;
                pass.carried_size = carried_size;
            }
            if (options.drag_provide && options.drag_formats && options.drag_format_count)
            {
                pass.carries = _list_drag_begin(frame_allocator(builder), table_id, options.drag_provide, options.user_data);
                pass.announces = _list_drag_formats(frame_allocator(builder), options.drag_formats, options.drag_format_count);
            }
            // The active row wears its outline while the keyboard is driving, which is the core's
            // own answer (`show_focus`: set by Tab and by a keyboard focus request, cleared by a
            // click) - and a scope forcing `focused` counts, as it does for the tree and for a
            // field's border: a gallery and a golden image have no keyboard to focus with.
            pass.show_active = table_item.show_focus || table_item.state == control_state_t::focused;

            // The keyboard runs before the rows are declared, so what it changes is what this
            // frame draws rather than the next one - the same beat the tree keeps.
            int32_t active_position = -1;
            for (uint32_t scan = 0; table->active != 0 && scan < visible_count; scan++)
            {
                if (rows[visible[scan]] == table->active)
                {
                    active_position = (int32_t)scan;
                    break;
                }
            }
            if (table_item.focused && visible_count > 0)
            {
                int32_t target = -1;
                uint32_t held = modifiers(builder);
                bool range = (held & application::MODIFIER_SHIFT) != 0;
                uint32_t page = (uint32_t)maximum(1.0f, viewport_height / geometry.row_height - 1.0f);
                for (uint32_t index = 0; index < table_item.key_count; index++)
                {
                    switch (table_item.keys[index].key)
                    {
                    case application::key_t::down:
                        target = active_position < 0 ? 0 : (active_position + 1 < (int32_t)visible_count ? active_position + 1 : active_position);
                        break;
                    case application::key_t::up:
                        target = active_position < 0 ? (int32_t)visible_count - 1 : (active_position > 0 ? active_position - 1 : 0);
                        break;
                    case application::key_t::home:
                        target = 0;
                        break;
                    case application::key_t::end:
                        target = (int32_t)visible_count - 1;
                        break;
                    case application::key_t::page_down:
                        target = active_position < 0 ? 0 : (int32_t)minimum((uint32_t)active_position + page, visible_count - 1);
                        break;
                    case application::key_t::page_up:
                        target = active_position < 0 ? 0 : (active_position > (int32_t)page ? active_position - (int32_t)page : 0);
                        break;
                    case application::key_t::enter:
                        if (active_position >= 0)
                        {
                            event.activated = rows[visible[active_position]];
                        }
                        break;
                    default:
                        break;
                    }
                }
                if (target >= 0 && target < (int32_t)visible_count)
                {
                    _table_apply_selection(&pass, (uint32_t)target, false, range);
                    active_position = target;
                    table->_reveal = true;
                    pass.show_active = true; // this frame, not the next: the ring moves with the key, and the request below lands at the end of the frame
                    // The keyboard is driving, so it asks for the keyboard back saying so -
                    // which is what turns the ring on for a keyboard user and leaves a mouse
                    // user without one.
                    focus(builder, table_id, focus_reason_t::keyboard);
                }
            }

            // Reveal moves the offset only as far as it must: a row already in view is left
            // where it is, or an arrow key would re-centre the whole table.
            if (table->_reveal)
            {
                if (active_position >= 0)
                {
                    scroll_offset_t reveal = scroll_offset(builder, body_id);
                    float64_t top = (float64_t)active_position * (float64_t)geometry.row_height;
                    float64_t bottom = top + (float64_t)geometry.row_height;
                    if (top < reveal.y)
                    {
                        reveal.y = top;
                    }
                    else if (viewport_height > 0.0f && bottom > reveal.y + (float64_t)viewport_height)
                    {
                        reveal.y = bottom - (float64_t)viewport_height;
                    }
                    set_scroll_offset(builder, body_id, reveal);
                }
                table->_reveal = false;
            }

            // The header does not scroll vertically with the body and does scroll horizontally
            // with it: two children of a column, sharing one horizontal offset through the
            // store. Frozen columns are this construction one level in, which is what the data
            // grid will need.
            if (!options.no_header)
            {
                begin_box(builder, {.id = "header strip", .width = grow(), .height = fixed(geometry.header_height), .overflow = overflow_t::clip, .source = source}, source);
                begin_box(builder, {.width = fixed(content_width), .height = grow(), .offset = {-(float32_t)scroll_offset(builder, body_id).x, 0.0f}, .position = position_t::absolute, .source = source}, source);
                _table_header(builder, &pass, &live, source);
                end_box(builder);
                end_box(builder);
            }

            begin_box(builder,
                      {.id = "body",
                       .width = grow(),
                       .height = grow(),
                       .overflow = content_width > region ? overflow_t::scroll : overflow_t::scroll_y,
                       .scrollbars = true,
                       .source = source},
                      source);
            scroll_offset_t offset = scroll_offset(builder, body_id);
            uint32_t first = 0;
            uint32_t last = visible_count;
            _visible_window(offset.y, viewport_height, geometry.row_height, visible_count, TABLE_SLACK_ROWS, &first, &last);
            // **The row a drop was told on is declared in the frame that tells it**, wherever
            // the window is: a drop is the resolve's, made against the rows the frame before
            // declared, and the same frame's events may have scrolled the table since the
            // release. Asked only in a frame whose drag ended taken (`_list_dropped_row`); a row
            // that has gone from the caller's array, or that the filter no longer shows, is no
            // row of this frame and is told nothing. It stands where it belongs, the spacer's
            // run split round it, and is clipped.
            if (options.drop_target)
            {
                pass.declares = _list_rows_begin(frame_allocator(builder), (last - first) + 1);
            }
            uint32_t told_position = visible_count; // visible_count = nothing to place
            uint64_t told = _list_dropped_row(builder, previous ? previous->declared : nullptr);
            for (uint32_t position = 0; told != 0 && position < visible_count; position++)
            {
                if (rows[visible[position]] == told)
                {
                    told_position = position >= first && position < last ? visible_count : position;
                    break;
                }
            }
            if (told_position < first)
            {
                spacer(builder, (float32_t)told_position * geometry.row_height);
                _table_row_declare(builder, &pass, told_position, source);
                spacer(builder, (float32_t)(first - told_position - 1) * geometry.row_height);
            }
            else
            {
                spacer(builder, (float32_t)first * geometry.row_height);
            }
            for (uint32_t position = first; position < last; position++)
            {
                _table_row_declare(builder, &pass, position, source);
            }
            if (told_position >= last && told_position < visible_count)
            {
                spacer(builder, (float32_t)(told_position - last) * geometry.row_height);
                _table_row_declare(builder, &pass, told_position, source);
                spacer(builder, (float32_t)(visible_count - told_position - 1) * geometry.row_height);
            }
            else
            {
                spacer(builder, (float32_t)(visible_count - last) * geometry.row_height);
            }
            end_box(builder); // the body

            float32_t total_height = (options.no_header ? 0.0f : geometry.header_height) + (viewport_height > 0.0f ? viewport_height : geometry.row_height);
            _table_dividers(builder, &pass, &live, total_height, source);
            end_box(builder); // the table

            // **A drag that began on a row**: what it carries becomes the selection - the
            // selection as it stood where the pressed row was in it, that row alone where it was
            // not, the cursor and the anchor on it then - whatever modifiers are held, which
            // during a drag say the operation. Asked of the record the provider answered out of
            // (`_list_drag_select`), and after every row's own click.
            if (pass.drag_began)
            {
                bool was_selected = table_selected(*table, pass.drag_began);
                bool changed = _list_drag_select(previous ? previous->carried : nullptr, pass.drag_began, &table->selection);
                if (changed || !was_selected)
                {
                    table->active = pass.drag_began;
                    table->anchor = pass.drag_began;
                }
                event.selection_changed = event.selection_changed || changed;
            }
            // The selection as this frame leaves it - after the rows, whose presses are what
            // change it - and, while a drag could carry more than one row, the rows in display
            // order beside it: the caller's array has gone by the time the provider is asked.
            if (pass.carries)
            {
                uint64_t *order = _list_drag_selection(frame_allocator(builder), pass.carries, table->selection.data, table->selection.length, row_count);
                if (order)
                {
                    memcpy(order, rows, (size_t)row_count * sizeof(uint64_t));
                }
            }
            if (!stored || memcmp(&live, stored, sizeof(live)) != 0)
            {
                _table_state_t *write = (_table_state_t *)write_state(builder, table_id, kind);
                if (write)
                {
                    *write = live;
                }
            }
            if (pass.carries || pass.declares)
            {
                _table_frame_t *word = (_table_frame_t *)write_state(builder, table_id, frame_kind);
                if (word)
                {
                    *word = {pass.carries, pass.declares};
                }
            }
            return event;
        }

        // The selection over the caller's own table_t: an app drives it from a menu, a search or
        // a restore as readily as the pointer does, so these take no builder and sit beside the
        // struct in `ui`.
        bool table_selected(const table_t &table, uint64_t id)
        {
            return _id_listed(table.selection.data, table.selection.length, id);
        }

        void table_select(table_t *table, uint64_t id)
        {
            if (!table || id == 0)
            {
                return;
            }
            _table_ensure_lists(table);
            _id_set_listed(&table->selection, id, true);
        }

        void table_deselect(table_t *table, uint64_t id)
        {
            if (!table)
            {
                return;
            }
            _id_set_listed(&table->selection, id, false);
        }

        void table_deselect_all(table_t *table)
        {
            if (!table)
            {
                return;
            }
            table->selection.length = 0;
        }

        void table_reveal(table_t *table, uint64_t id)
        {
            if (!table || id == 0)
            {
                return;
            }
            _table_ensure_lists(table);
            table->selection.length = 0;
            _id_set_listed(&table->selection, id, true);
            table->active = id;
            table->anchor = id; // a reveal starts a fresh range, as a plain press does
            table->_reveal = true;
        }

        void clear_table(table_t *table)
        {
            if (!table)
            {
                return;
            }
            list_free(&table->selection);
            list_free(&table->widths);
            *table = {};
        }
    } // namespace ui
} // namespace pyco
