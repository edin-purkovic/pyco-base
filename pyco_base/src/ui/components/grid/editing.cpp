// pyco_base/src/ui/components/grid/editing.cpp - the grid owns the session, the
// app may own the editor.
//
// The split is the whole of this file. **The session is the grid's**: which cell is being edited,
// how the edit began, what ends it and where the caret goes when it does. Those are questions
// about a grid and every consumer answers them the same way. **The editor may be the app's**:
// `grid_options_t::cell_editor` is handed the cell's rectangle and the session, and whatever it
// declares there is the editor. Without it the grid declares the library's own editing element -
// the same one the text fields, the tag input, the number fields and the date fields are built on.
// With it, an app declares a `code_field` and gets a syntax-colored formula editor with
// completion and squiggles, from a component that has never heard of a formula.
//
// That is the seam that makes this a base for a spreadsheet rather than a spreadsheet's table.
//
// Two things here are easy to get wrong and are written out where they happen: the **display text
// and the edit text are not the same string**, and **the arrows belong to whoever the edit was
// begun by**.

#include "internal.h"

namespace pyco
{
    namespace ui
    {
        // ---- the session ---------------------------------------------------------------------

        bool grid_editing(const grid_t &grid, uint32_t *row, uint32_t *column)
        {
            if (row)
            {
                *row = grid._edit_row;
            }
            if (column)
            {
                *column = grid._edit_column;
            }
            return grid._editing;
        }

        void grid_begin_edit(grid_t *grid, uint32_t row, uint32_t column, grid_edit_start_t how)
        {
            if (!grid)
            {
                return;
            }
            grid->_editing = true;
            grid->_edit_row = row;
            grid->_edit_column = column;
            grid->_edit_start = how;
            grid->_edit_point = 0.0f;
            grid->_edit_seed[0] = 0;
            grid->_edit_fresh = true; // the next grid_view seeds the buffer and takes the keyboard
            grid->_edit_end = false;
        }

        void grid_end_edit(grid_t *grid, bool commit)
        {
            if (!grid || !grid->_editing)
            {
                return;
            }
            // A **request**, answered by the next `grid_view`, exactly as `grid_reveal` is: this is
            // called from outside a frame - a Done button on a toolbar, a command palette - and
            // closing the session here would leave the editor element declared this frame with its
            // store entry already gone.
            grid->_edit_end = true;
            grid->_edit_end_commit = commit;
        }

        // Closing it for real, which only this file does and only from inside a frame.
        static void _close_session(grid_t *grid)
        {
            grid->_editing = false;
            grid->_edit_fresh = false;
            grid->_edit_end = false;
            grid->_edit_seed[0] = 0;
            grid->_edit_point = 0.0f;
        }

        // A session that ends because the cell stopped existing - hidden, scrolled out of an axis
        // that shrank under a saved layout, or a `read_only` applied while it was open. It is a
        // **cancel and not a silence**: what was typed is gone either way, and an app told nothing
        // has no way to know its editor closed, which is the difference between "the value was not
        // saved" and "the value was not saved and nobody said so".
        static void _end_without_editing(grid_t *grid, grid_event_t *event)
        {
            event->edit_cancelled = true;
            event->edit_row = grid->_edit_row;
            event->edit_column = grid->_edit_column;
            event->commit = grid_commit_t::cancel;
            _close_session(grid);
        }

        void _grid_after_commit(grid_t *grid, grid_commit_t how, const grid_navigation_t &navigation,
                                const _grid_merges_t &merges)
        {
            // Enter walks down and Tab walks right, and both walk **inside the selection** when
            // there is more than one cell in it - which is what makes filling a selected block by
            // typing work, and is the one thing people notice is missing. That walk is
            // `grid_apply`'s already, so this is a mapping and not a second copy of it: the same
            // door a menu item uses, which is what keeps the keymap replaceable.
            grid_command_t command = grid_command_t::none;
            switch (how)
            {
            case grid_commit_t::enter:
                command = grid_command_t::commit_down;
                break;
            case grid_commit_t::shift_enter:
                command = grid_command_t::commit_up;
                break;
            case grid_commit_t::tab:
                command = grid_command_t::next_cell;
                break;
            case grid_commit_t::shift_tab:
                command = grid_command_t::previous_cell;
                break;
            default:
                return; // a press put the caret where it wanted it, and losing the keyboard moves nothing
            }
            uint32_t was_row = grid->active_row;
            uint32_t was_column = grid->active_column;
            if (!grid_apply(grid, command, navigation))
            {
                return;
            }
            uint32_t row = grid->active_row, column = grid->active_column;
            _grid_merge_advance(*grid, merges, was_row, was_column, &row, &column);
            if (row != grid->active_row || column != grid->active_column)
            {
                grid_set_active(grid, row, column);
                grid_select(grid, {row, row + 1, column, column + 1});
            }
            grid->_reveal = true;
            grid->_reveal_row = grid->active_row;
            grid->_reveal_column = grid->active_column;
            grid->_reveal_margin = true;
        }

        // ---- the editor's own state ------------------------------------------------------------

        uint64_t _grid_editor_id(uint64_t grid_id, uint32_t row, uint32_t column)
        {
            return child_id(child_id(grid_id, "editor", (uint64_t)row + 1), "cell", (uint64_t)column + 1);
        }

        static void _edit_release(void *value, void *user_data)
        {
            PYCO_UNUSED(user_data);
            _grid_edit_state_t *state = (_grid_edit_state_t *)value;
            if (state->text && state->allocator)
            {
                free(state->allocator, state->text, state->capacity);
            }
        }

        static state_kind_t _edit_kind(context_t context)
        {
            // `while_declared`, so moving the session to another cell releases the old buffer by
            // the ordinary rule and nothing has to remember to. The hook is what the store asks of
            // a value owning something it cannot see - without it the buffer leaks every time the
            // person edits a different cell.
            return register_state(context, "ui.grid.edit", sizeof(_grid_edit_state_t), alignof(_grid_edit_state_t),
                                  state_lifetime_t::while_declared, _edit_release, nullptr);
        }

        // The cell's **edit** text, which is not its display text. The pull hands over what is on
        // screen - "$1,234.00", "14 Sept 2026", "#DIV/0!" - and what goes into an editor is what
        // underlies it. Getting this wrong is how a grid turns $1,234.00 into the literal string
        // "$1,234.00" the first time somebody double-clicks a cell, and it is invisible until
        // somebody does.
        static string_t _edit_source(const grid_options_t &options, uint32_t row, uint32_t column)
        {
            string_t out = {};
            if (options.edit_text)
            {
                options.edit_text(options.user_data, row, column, &out);
                return out;
            }
            if (!options.cell)
            {
                return out;
            }
            grid_cell_t cell = {};
            options.cell(options.user_data, row, column, &cell);
            return cell.text;
        }

        // Where a **double click** puts the caret. The byte is only meaningful when what was
        // clicked on is what goes into the editor: a cell showing "$1,234.00" whose value is
        // "1234" has no honest mapping between the two, and guessing one puts the caret in the
        // middle of a number the person never saw. So the hit test is asked only when the grid
        // has no `edit_text` door - where the display text *is* the value - and every formatted
        // grid opens at the end, which is what F2 does and what a person can correct in one key.
        static uint32_t _caret_for_pointer(const _grid_frame_t *frame, string_t source)
        {
            grid_t *grid = frame->grid;
            if (grid->_edit_start != grid_edit_start_t::pointer || frame->options.edit_text)
            {
                return 0; // 0 means "the end" to the editing element
            }
            // **Laid out at the size the drawing uses**, scale and all, and the point put into
            // the same units: a paragraph shaped at the point size answers about a different set
            // of advances than the one on screen - hinting and the sub-pixel phases are not a
            // scale factor - so the two agree at scale 1 and drift by a character or so on a
            // Retina display. Measured through the same geometry the drawing uses, which is the
            // rule `grid_autofit_column` already follows for the same reason.
            pyco::text::text_style_t style = {frame->face, frame->font_size * frame->scale * frame->zoom};
            pyco::text::layout_options_t layout = {};
            pyco::text::paragraph_t paragraph =
                pyco::text::layout(frame->text, style, source, layout, allocator_temporary());
            // The point is measured from the cell's leading edge and the text is inset by the
            // cell padding, which is the same inset the drawing applies - the two disagreeing is
            // a caret one padding away from the glyph that was clicked.
            uint32_t offset =
                pyco::text::offset_at(paragraph, source, {(grid->_edit_point - frame->padding) * frame->scale, 0.0f});
            pyco::text::free_paragraph(&paragraph, allocator_temporary());
            return offset;
        }

        // ---- the range as text -----------------------------------------------------------------

        static void _append(char *out, uint32_t *length, uint32_t capacity, const char *bytes, uint32_t count)
        {
            for (uint32_t index = 0; index < count && *length + 1 < capacity; index++)
            {
                out[(*length)++] = bytes[index];
            }
        }

        // What one cell contributes to a range's text, asked the same way by the measuring pass
        // and the writing one - the two disagreeing would size the buffer for one answer and fill
        // it with another.
        static string_t _range_cell_text(const grid_options_t &options, uint32_t row, uint32_t column, bool values)
        {
            if (values)
            {
                return _edit_source(options, row, column);
            }
            if (!options.cell)
            {
                return {};
            }
            grid_cell_t cell = {};
            options.cell(options.user_data, row, column, &cell);
            return cell.text;
        }

        // The next entry of a range to take: the **visible** one, stepping over a hidden run
        // rather than through it. An axis whose count a `grid_view` has not resolved yet knows
        // about no index at all, and every index is then simply itself - which is what this is
        // asked before the first frame.
        static uint32_t _next_in_range(grid_axis_t *axis, uint32_t index)
        {
            return axis && index < axis->count ? _axis_visible_from(axis, index) : index;
        }

        char *grid_range_to_text(grid_t *grid, const grid_options_t &options, const grid_range_t &range, bool values,
                                 allocator_t *allocator)
        {
            grid_axis_t *rows = grid ? &grid->rows : nullptr;
            grid_axis_t *columns = grid ? &grid->columns : nullptr;
            uint32_t row_begin = range.row_begin;
            uint32_t row_end = range.row_end == GRID_ALL ? options.rows : range.row_end;
            uint32_t column_begin = range.column_begin;
            uint32_t column_end = range.column_end == GRID_ALL ? options.columns : range.column_end;
            if (row_end > options.rows)
            {
                row_end = options.rows;
            }
            if (column_end > options.columns)
            {
                column_end = options.columns;
            }
            // **Only the entries a person can see.** A hidden row or column is not on screen, so
            // it is not part of what was selected - copying A1:A1000 over a filter and pasting a
            // thousand rows when twelve were showing is the one answer nobody wants, and it is
            // what every spreadsheet means by copying a filtered range. It is also what keeps the
            // cost the *selection's* rather than the filter's, which for a whole-column range over
            // a filtered sheet is the difference between a copy and a hang.
            // Measured first and then written, so the answer is **one allocation** whatever the
            // block is - a grow-as-you-go buffer over a whole column is a reallocation per row.
            uint32_t needed = 1;
            for (uint32_t row = _next_in_range(rows, row_begin); row < row_end;
                 row = _next_in_range(rows, row + 1))
            {
                for (uint32_t column = _next_in_range(columns, column_begin); column < column_end;
                     column = _next_in_range(columns, column + 1))
                {
                    needed += _range_cell_text(options, row, column, values).length + 1; // the cell and its separator
                }
            }
            char *out = (char *)allocate(allocator, needed, 1);
            uint32_t length = 0;
            for (uint32_t row = _next_in_range(rows, row_begin); row < row_end;
                 row = _next_in_range(rows, row + 1))
            {
                bool first = true;
                for (uint32_t column = _next_in_range(columns, column_begin); column < column_end;
                     column = _next_in_range(columns, column + 1))
                {
                    if (!first)
                    {
                        _append(out, &length, needed, "\t", 1);
                    }
                    first = false;
                    string_t text = _range_cell_text(options, row, column, values);
                    _append(out, &length, needed, text.data, text.length);
                }
                // **A newline after every row including the last.** A block that ended without one
                // would paste into a spreadsheet as a block one row shorter than it is whenever it
                // is the last thing on the clipboard, and every application that writes this format
                // terminates its rows.
                _append(out, &length, needed, "\n", 1);
            }
            out[length] = 0;
            return out;
        }

        // The block's extent, counted without materialising anything: rows are newlines and
        // columns are the widest row's tab count plus one. A trailing newline does not add a row -
        // it terminates the last one, which is what `grid_range_to_text` writes.
        bool grid_text_begin(grid_text_cursor_t *cursor, string_t text, uint32_t *rows, uint32_t *columns)
        {
            if (!cursor)
            {
                return false;
            }
            *cursor = {};
            cursor->text = text;
            uint32_t row_count = 0;
            uint32_t widest = 0;
            uint32_t in_row = 1;
            bool any = false;
            for (uint32_t index = 0; index < text.length; index++)
            {
                any = true;
                if (text.data[index] == '\t')
                {
                    in_row++;
                }
                else if (text.data[index] == '\n')
                {
                    row_count++;
                    widest = in_row > widest ? in_row : widest;
                    in_row = 1;
                    any = index + 1 < text.length;
                }
            }
            if (any)
            {
                row_count++; // a last row with no newline after it
                widest = in_row > widest ? in_row : widest;
            }
            if (rows)
            {
                *rows = row_count;
            }
            if (columns)
            {
                *columns = widest;
            }
            return row_count != 0;
        }

        bool grid_text_next(grid_text_cursor_t *cursor, uint32_t *row, uint32_t *column, string_t *text)
        {
            if (!cursor || cursor->_offset > cursor->text.length)
            {
                return false;
            }
            if (cursor->_offset == cursor->text.length)
            {
                return false;
            }
            uint32_t begin = cursor->_offset;
            uint32_t index = begin;
            while (index < cursor->text.length && cursor->text.data[index] != '\t' && cursor->text.data[index] != '\n')
            {
                index++;
            }
            if (row)
            {
                *row = cursor->_row;
            }
            if (column)
            {
                *column = cursor->_column;
            }
            if (text)
            {
                *text = {cursor->text.data + begin, index - begin};
            }
            if (index < cursor->text.length && cursor->text.data[index] == '\n')
            {
                cursor->_row++;
                cursor->_column = 0;
            }
            else
            {
                cursor->_column++;
            }
            cursor->_offset = index < cursor->text.length ? index + 1 : cursor->text.length;
            return true;
        }

        // ---- the editor element -----------------------------------------------------------------

        // Which pane shows the editing cell, and where the cell is inside the **shell**. The
        // arithmetic is `_entry_at`'s read the other way round, from the same two numbers - the
        // band's origin and its scroll offset - so an editor cannot open next to the cell the hit
        // test would have found there.
        static bool _cell_box(const _grid_frame_t *frame, const _grid_layout_t &layout, uint32_t row, uint32_t column,
                              rectangle_t *pane_area, rectangle_t *cell)
        {
            grid_t *grid = frame->grid;
            const _grid_geometry_t &geometry = frame->geometry;
            for (uint32_t index = 0; index < geometry.panes.count; index++)
            {
                const _grid_pane_t &pane = geometry.panes.panes[index];
                const _grid_band_t &down = geometry.rows.bands[pane.row_band];
                const _grid_band_t &across = geometry.columns.bands[pane.column_band];
                if (down.kind == _grid_band_kind_t::header || across.kind == _grid_band_kind_t::header)
                {
                    continue;
                }
                if (row < down.begin || row >= down.end || column < across.begin || column >= across.end)
                {
                    continue;
                }
                float32_t zoom = geometry.zoom;
                float32_t width = grid_axis_size(grid->columns, column) * zoom;
                float32_t height = grid_axis_size(grid->rows, row) * zoom;
                float64_t left = (grid_axis_position(&grid->columns, column) - _band_origin(&grid->columns, across)) *
                                     (float64_t)zoom -
                                 layout.column_offsets[(uint32_t)across.slot];
                float64_t top =
                    (grid_axis_position(&grid->rows, row) - _band_origin(&grid->rows, down)) * (float64_t)zoom -
                    layout.row_offsets[(uint32_t)down.slot];
                *pane_area = pane.area;
                *cell = {(float32_t)left, (float32_t)top, width, height};
                return true;
            }
            return false;
        }

        void _grid_declare_editor(_grid_frame_t *frame, builder_t builder, const item_t &shell, const _grid_layout_t &layout,
                                  const grid_navigation_t &navigation, grid_event_t *event)
        {
            grid_t *grid = frame->grid;
            if (!grid->_editing)
            {
                return;
            }
            const grid_options_t &options = frame->options;
            // A read-only grid has no session at all: the four ways in are refused and any session
            // an app opened before setting the flag ends without reporting, because a commit it
            // never let the person make is not something to tell them about.
            if (options.read_only)
            {
                _end_without_editing(grid, event); // a lock applied mid-edit: reported, never silent
                return;
            }
            rectangle_t pane_area = {};
            rectangle_t cell = {};
            if (!_cell_box(frame, layout, grid->_edit_row, grid->_edit_column, &pane_area, &cell))
            {
                // The cell is in no pane that could show it - it was hidden, or the axis shrank
                // under a saved layout. There is nothing to type into, so the session ends rather
                // than persisting invisibly.
                _end_without_editing(grid, event);
                return;
            }

            uint64_t editor_id = _grid_editor_id(frame->id, grid->_edit_row, grid->_edit_column);
            context_t context = ui::context(builder);
            state_kind_t kind = _edit_kind(context);
            _grid_edit_state_t *state = (_grid_edit_state_t *)write_state(builder, editor_id, kind);
            if (!state)
            {
                _close_session(grid);
                return;
            }
            if (!state->seeded)
            {
                // **The buffer is sized to the value plus room to type**, so a long formula opens
                // whole rather than truncated, and a short cell still has the whole capacity to
                // grow into. One editor at a time, so this is the entire cost of the feature.
                string_t source = grid->_edit_start == grid_edit_start_t::replace
                                      ? string_t{grid->_edit_seed, (uint32_t)strlen(grid->_edit_seed)}
                                      : _edit_source(options, grid->_edit_row, grid->_edit_column);
                uint32_t wanted = source.length * 2 + GRID_EDIT_CAPACITY;
                // **The entry may already hold a buffer**, and overwriting the pointer leaks it.
                // A commit clears `seeded` and leaves the buffer for the sweep to release on the
                // first frame nobody declares the editor - which is the next one *unless a session
                // opens on the same cell in it*, and that is an ordinary gesture: editing a cell,
                // pressing it again and double-clicking it re-opens the very id that is still
                // declared. The release hook never ran, because the entry never expired.
                if (state->text && state->allocator)
                {
                    free(state->allocator, state->text, state->capacity); // ...with the allocator it came from
                    state->text = nullptr;
                    state->capacity = 0;
                }
                state->allocator = grid->allocator ? grid->allocator : allocator_default();
                state->text = (char *)allocate(state->allocator, wanted, 1);
                state->capacity = wanted;
                memcpy(state->text, source.data, source.length);
                state->text[source.length] = 0;
                state->seeded = true;
                state->took_keyboard = false;
                state->caret = _caret_for_pointer(frame, {state->text, source.length});
            }

            // **The wrapper**, one box over the editing cell's pane with `overflow = clip`. An
            // absolute child of the shell is clipped by the *shell*, so an editor whose row has
            // scrolled up would be drawn over the column headers - which is not a subtle defect,
            // it is a text field sitting on the header band. One element, and the only thing that
            // makes "clipped like a cell, alive like a session" both true.
            box_t wrapper = {};
            wrapper.id = "editor";
            // **Keyed by the row, with the cell box inside it keyed by the column, because that
            // is what makes `_grid_editor_id` name a real element.** A `while_declared` entry
            // survives only while its id is declared *as an element*, and the id here is built
            // with `child_id` from the shell's - so the two boxes have to be named and keyed to
            // match it exactly. Written under an id nothing carries, the entry is swept at every
            // `end`: the text re-seeds every frame (so the second character typed is the only one
            // that survives) and the buffer the commit reports is freed before the caller reads
            // it. Nothing reports that - a store write under an unnamed id is simply lost - and
            // it is the fourth time in this component that `ui::id` folding its scope has been
            // the bug.
            wrapper.key = (uint64_t)grid->_edit_row + 1;
            wrapper.position = position_t::absolute;
            wrapper.offset = {pane_area.x, pane_area.y};
            wrapper.width = fixed(pane_area.width);
            wrapper.height = fixed(pane_area.height);
            wrapper.overflow = overflow_t::clip;
            begin_box(builder, wrapper);

            // The cell's own box, which is the element `_grid_editor_id` names. Sized to the cell
            // and **not** to the spill, so an editor is handed the rectangle of the thing it is
            // editing; `overflow` is visible, so whatever goes inside may be wider than it is.
            box_t place = {};
            place.id = "cell";
            place.key = (uint64_t)grid->_edit_column + 1;
            place.position = position_t::absolute;
            place.offset = {cell.x, cell.y};
            place.width = fixed(cell.width);
            place.height = fixed(cell.height);
            begin_box(builder, place);

            grid_edit_result_t answer = {};
            if (options.cell_editor)
            {
                // The app's editor. It reports its own end, because the grid cannot reach inside
                // an editor it did not declare: a chord the editor consumes never routes out to
                // the shell, and a `code_field` consumes Enter by being multi-line.
                grid_edit_context_t edit = {};
                edit.row = grid->_edit_row;
                edit.column = grid->_edit_column;
                edit.area = {0.0f, 0.0f, cell.width, cell.height};
                edit.how = grid->_edit_start;
                edit.text = state->text;
                edit.capacity = state->capacity;
                edit.first_frame = grid->_edit_fresh;
                edit.user_data = options.user_data;
                options.cell_editor(options.user_data, builder, edit, &answer);
            }
            else
            {
                // The library's own. **The editor is wider than its column on purpose**: a value
                // that does not fit spills over the cells to its right as it does in every
                // spreadsheet, and the wrapper is what stops the spill at the pane's edge.
                float32_t room = pane_area.width - cell.x;
                float32_t wanted = cell.width * GRID_EDITOR_SPILL;
                float32_t width = wanted < room ? wanted : room;
                if (width < cell.width)
                {
                    width = cell.width;
                }
                box_t spill = {};
                spill.position = position_t::absolute;
                spill.offset = {0.0f, 0.0f};
                spill.width = fixed(width);
                spill.height = fixed(cell.height);
                // **The editor covers the cell it is editing.** The row pass has already drawn
                // that cell's own text, and an editor with no fill of its own is drawn *over* it -
                // two strings on top of each other, which is what a cell mid-edit looked like
                // until the golden page was first taken. So it paints the sheet's surface and
                // carries the active cell's outline, which is what every spreadsheet's in-cell
                // editor is: a box on the sheet, at the cell, wearing the caret's own color.
                spill.style.fill = solid(frame->tokens.surface);
                spill.style.border = solid(frame->tokens.active_outline);
                spill.style.border_width = points(GRID_ACTIVE_OUTLINE);
                begin_box(builder, spill);

                // **The arrows belong to whoever the edit was begun by.** An edit started by
                // *typing* is the mode a person is in when they are entering a value: an arrow
                // commits it and moves, exactly as Enter does. An edit started by F2, by a double
                // click or by `grid_begin_edit` is a person editing text, and the arrows move the
                // caret. That is Excel's rule and the one people have in their fingers.
                chord_t reserved[10] = {};
                uint32_t reserved_count = 0;
                reserved[reserved_count++] = {application::key_t::enter, 0};
                reserved[reserved_count++] = {application::key_t::enter, application::MODIFIER_SHIFT};
                reserved[reserved_count++] = {application::key_t::tab, 0};
                reserved[reserved_count++] = {application::key_t::tab, application::MODIFIER_SHIFT};
                reserved[reserved_count++] = {application::key_t::escape, 0};
                if (grid->_edit_start == grid_edit_start_t::replace)
                {
                    reserved[reserved_count++] = {application::key_t::left, 0};
                    reserved[reserved_count++] = {application::key_t::right, 0};
                    reserved[reserved_count++] = {application::key_t::up, 0};
                    reserved[reserved_count++] = {application::key_t::down, 0};
                }

                // **Alt+Enter is a newline in a cell**, which is what every spreadsheet spells it
                // and what the editor's own Enter cannot be, since the session takes that to
                // commit. The editing element is multi-line with its Enter taken away rather than
                // single-line with a newline smuggled in, and this is the chord that makes the
                // first half of that sentence mean anything.
                static const pyco::text::binding_t cell_newline[] = {
                    {application::key_t::enter, application::MODIFIER_ALT, pyco::text::edit_command_t::insert_newline},
                    {application::key_t::keypad_enter, application::MODIFIER_ALT, pyco::text::edit_command_t::insert_newline},
                };

                _editing_options_t editing = {};
                editing.extra_bindings = cell_newline;
                editing.extra_count = PYCO_COUNT_OF(cell_newline);
                editing.width = grow();
                editing.height = grow();
                // **Multi-line with its Enter taken away**, not single-line with a newline
                // smuggled in: a cell holds several lines, and Alt+Enter is deliberately *not*
                // reserved, so it reaches the element and inserts one.
                editing.multi_line = true;
                editing.select_all_on_focus = false;
                editing.initial_caret = state->caret;
                editing.maximum_length = state->capacity - 1;
                editing.reserved = reserved;
                editing.reserved_count = reserved_count;
                editing.role = role_t::text_field;
                _editing_result_t result = _editing(builder, "value", 0, state->text, state->capacity, editing);

                if (grid->_edit_fresh && !state->took_keyboard)
                {
                    // Asked **once**, not every frame: a request every frame would claim the
                    // keyboard back from whatever the person moved it to, which is the whole
                    // mechanism by which a press outside ends the session.
                    focus(builder, result.item.id, focus_reason_t::keyboard);
                    state->took_keyboard = true;
                }
                for (uint32_t index = 0; index < result.unhandled_count; index++)
                {
                    const key_event_t &key = result.unhandled[index];
                    bool shift = (key.modifiers & application::MODIFIER_SHIFT) != 0;
                    if (key.key == application::key_t::escape)
                    {
                        answer.cancel = true;
                    }
                    else if (key.key == application::key_t::enter)
                    {
                        answer.commit = true;
                        answer.how = shift ? grid_commit_t::shift_enter : grid_commit_t::enter;
                    }
                    else if (key.key == application::key_t::tab)
                    {
                        answer.commit = true;
                        answer.how = shift ? grid_commit_t::shift_tab : grid_commit_t::tab;
                    }
                    else if (grid->_edit_start == grid_edit_start_t::replace &&
                             (key.key == application::key_t::left || key.key == application::key_t::right ||
                              key.key == application::key_t::up || key.key == application::key_t::down))
                    {
                        // **Only for an edit begun by typing**, and the guard is not the same
                        // question as the reserved list. `unhandled` carries every chord the
                        // editing *refused* as well as every one it was told to hand back - and
                        // an arrow at the end of the text is refused, which is the ordinary case
                        // in an `in_place` edit, where the caret starts at the end. Without this
                        // the first Right after F2 commits the cell and walks right, which is the
                        // opposite of what F2 is for.
                        answer.commit = true;
                        answer.how = key.key == application::key_t::up     ? grid_commit_t::shift_enter
                                     : key.key == application::key_t::down ? grid_commit_t::enter
                                     : key.key == application::key_t::left ? grid_commit_t::shift_tab
                                                                           : grid_commit_t::tab;
                    }
                }
                // The keyboard left without a chord saying so - a press landed somewhere else.
                // That commits, and the caret does not move: the press is what says where it went.
                if (result.deactivated && !answer.commit && !answer.cancel)
                {
                    answer.commit = true;
                    // Which of the two it was is the press's to say. Both leave the caret where
                    // it already is - the press moved it, and a focus that wandered off moves
                    // nothing - so this changes no behaviour here and is the difference between
                    // "the person is still working in the grid" and "the grid lost the keyboard"
                    // for an app that has to decide whether to hand it back.
                    answer.how = frame->pressed_cell ? grid_commit_t::pointer : grid_commit_t::focus_lost;
                }
                end_box(builder); // the spill
            }
            end_box(builder); // the cell
            end_box(builder); // the wrapper

            // An end asked for from outside a frame, answered here so that the editor was still
            // declared this frame and its buffer is still readable.
            if (grid->_edit_end)
            {
                answer.commit = grid->_edit_end_commit;
                answer.cancel = !grid->_edit_end_commit;
                answer.how = grid->_edit_end_commit ? grid_commit_t::focus_lost : grid_commit_t::cancel;
            }
            grid->_edit_fresh = false;

            if (!answer.commit && !answer.cancel)
            {
                return;
            }
            event->edit_row = grid->_edit_row;
            event->edit_column = grid->_edit_column;
            if (answer.cancel)
            {
                event->edit_cancelled = true;
                event->commit = grid_commit_t::cancel;
            }
            else
            {
                event->edit_committed = true;
                event->commit = answer.how;
                // Valid for **this frame only**, and it points into the store's buffer, which the
                // release below hands back at `end`. An app that keeps the value copies it.
                event->edit_text = {state->text, (uint32_t)strlen(state->text)};
            }
            // **The buffer is not released here, and that is what makes `edit_text` readable.**
            // `release_state` is applied at `end`, and `end` runs the hook - so a caller reading
            // the event after its frame closed, which is every caller (`grid_view` returns the
            // event and the app acts on it), would be reading freed memory. The entry is left for
            // `while_declared` to sweep on the first frame nobody declares the editor, which is
            // the next one, so the text outlives the frame that reported it and no longer.
            //
            // What the release *was* for is still needed: a second edit of the same cell must
            // open on the cell's value and not on what was typed last time. That is `seeded`,
            // which costs nothing and says exactly that.
            state->seeded = false;
            state->took_keyboard = false;
            state->caret = 0;
            _close_session(grid);
            if (answer.commit)
            {
                _grid_after_commit(grid, event->commit, navigation, frame->merges);
            }
            // **The keyboard comes back to the shell**, or the grid is dead to its own arrows
            // until it is clicked again - which is not what Enter or Escape does in any
            // spreadsheet. The exception is the one the tree's rename already states: an editor
            // that was *deactivated* lost the keyboard because something else was pressed, and
            // that press is what says where it went, so the grid does not pull it back.
            if (event->commit != grid_commit_t::focus_lost)
            {
                focus(builder, shell.id, event->commit == grid_commit_t::pointer ? focus_reason_t::pointer : focus_reason_t::keyboard);
            }
        }
    } // namespace ui
} // namespace pyco
