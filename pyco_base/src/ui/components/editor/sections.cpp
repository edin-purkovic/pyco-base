// sections.cpp - the app's own rows between the lines.
//
// A section is rows on a line, and that is the whole of the model: the line map goes on storing
// one total per line, so scrolling, the wheel, folding, the prefix sum and the viewport's cost
// are exactly what they already were, and what this file adds is the split of that total into
// `above + text + below` plus the box the app declares into.
//
// Two tables are resolved once a frame into the frame's arena - the sections placed (which line,
// how many rows, where in its side's stack) and the same set folded by line for the arithmetic -
// because an anchor has to be asked and a height has to be rounded, and a walk per row would be
// the one thing here that is not the viewport's cost.
//
// Nothing in a section is text: the caret never enters one, find never matches inside one, and a
// selection dragged across one takes the lines either side. What is *in* one is the app's and may
// do anything an app can do, including editing the document it hangs in.

#include "internal.h"
#include <string.h> // strcmp

namespace pyco
{
    namespace ui
    {
        // The rows a height in points is worth: rounded **up**, because a row is the view's unit
        // and half a row cannot be placed. The box handed over is the rounded one.
        static uint32_t _section_rows(float32_t height, float32_t row_points)
        {
            if (!(height > 0.0f) || !(row_points > 0.0f))
            {
                return 0;
            }
            float32_t rows = ceilf(height / row_points);
            return (uint32_t)maximum(rows, 1.0f);
        }

        // The line a section hangs on - the one rule every placed thing reads its line by - and
        // it has to be a line the buffer has: a section declared past the end is not placed.
        static bool _section_line(const code_document_t &document, const code_section_t &section, uint32_t line_count, uint32_t *line)
        {
            uint32_t at = 0;
            if (!_code_placed_line(document, section.line, section.anchor, &at) || at >= line_count)
            {
                return false;
            }
            *line = at;
            return true;
        }

        // What the view compares to know whether the map still counts the right rows. Over the
        // *folded* table, because that is what the map was given: two sections that swapped places
        // on one line change nothing the map has to be told about.
        static uint64_t _sections_hash(const _code_section_line_t *lines, uint32_t count)
        {
            uint64_t hash = 0;
            for (uint32_t index = 0; index < count; index++)
            {
                hash = hash_combine(hash, (uint64_t)lines[index].line);
                hash = hash_combine(hash, ((uint64_t)lines[index].above << 32) | (uint64_t)lines[index].below);
            }
            return hash ? hash : (count ? 1 : 0); // 0 means "nothing applied", which only an empty table is
        }

        // Refused, said and the frame marked refused: no section is placed this frame and none is applied, so
        // the map and the frame agree, the store keeps what the sections hold, and the next frame puts them back.
        static void _code_sections_refused(_code_frame_t *frame, uint32_t count)
        {
            set_error("ui: code_editor: the room to place %u section(s) was refused: none is placed this frame", count);
            mark_refused(frame->builder);
        }

        void _code_sections_resolve(_code_frame_t *frame, allocator_t *arena)
        {
            frame->sections = nullptr;
            frame->section_count = 0;
            frame->section_lines = nullptr;
            frame->section_line_count = 0;
            frame->section_hash = 0;
            const code_editor_options_t &options = frame->options;
            if (!options.sections || !options.section_count || !frame->line_count)
            {
                return;
            }
            _code_section_placed_t *placed = allocate_array<_code_section_placed_t>(arena, options.section_count);
            if (!placed)
            {
                _code_sections_refused(frame, options.section_count);
                return;
            }
            uint32_t count = 0;
            for (uint32_t index = 0; index < options.section_count; index++)
            {
                const code_section_t &section = options.sections[index];
                uint32_t line = 0;
                uint32_t rows = _section_rows(section.height, frame->row_points);
                // Its id is its identity - the elements in it, the store's entries under them and
                // the name `reveal_code_section` finds it by all hang off it - so a section with
                // none is not placed rather than placed under a name it shares with every other
                // nameless one, which the core would then report as a duplicate on the second.
                if (!section.id || !section.id[0] || !rows || !_section_line(*frame->document, section, frame->line_count, &line))
                {
                    continue;
                }
                // A section on a line a fold hides goes with it: the line has no rows at all, and
                // a pane hanging off the middle of a shut block is not a thing to place.
                if (code_line_hidden(frame->document, frame->view, line))
                {
                    continue;
                }
                placed[count++] = {line, index, rows, 0, section.side};
            }
            if (!count)
            {
                return;
            }
            // Sorted by line, and within a line by side then declaration order - an insertion
            // sort, because this is a handful of entries and an app declares them in the order it
            // wants them stacked.
            for (uint32_t index = 1; index < count; index++)
            {
                _code_section_placed_t held = placed[index];
                uint32_t at = index;
                while (at > 0 && (placed[at - 1].line > held.line || (placed[at - 1].line == held.line && (uint32_t)placed[at - 1].side > (uint32_t)held.side)))
                {
                    placed[at] = placed[at - 1];
                    at--;
                }
                placed[at] = held;
            }
            // The offsets within each side's stack, and the per-line fold. The offset is kept
            // rather than an absolute row because a line's text rows change *during* the solve -
            // a wrapped line learns its height as it scrolls into view - so a below section's row
            // is worked out from the map when it is placed, never here.
            _code_section_line_t *lines = allocate_array<_code_section_line_t>(arena, count);
            if (!lines)
            {
                _code_sections_refused(frame, count);
                return;
            }
            uint32_t line_count = 0;
            for (uint32_t index = 0; index < count; index++)
            {
                _code_section_placed_t &section = placed[index];
                if (!line_count || lines[line_count - 1].line != section.line)
                {
                    lines[line_count++] = {section.line, 0, 0};
                }
                _code_section_line_t &entry = lines[line_count - 1];
                if (section.side == code_section_side_t::above)
                {
                    section.row = entry.above;
                    entry.above += section.rows;
                }
                else
                {
                    section.row = entry.below;
                    entry.below += section.rows;
                }
            }
            uint64_t hash = _sections_hash(lines, line_count);
            frame->sections = placed;
            frame->section_count = count;
            frame->section_lines = lines;
            frame->section_line_count = line_count;
            frame->section_hash = hash;
            return;
        }

        // The table is sorted, so the question every row walk asks is a binary search rather than
        // a scan: a view with a peek pane open pays one lookup per line it draws.
        static const _code_section_line_t *_section_line_in(const _code_section_line_t *lines, uint32_t count, uint32_t line)
        {
            uint32_t low = 0;
            uint32_t high = count;
            while (low < high)
            {
                uint32_t middle = low + (high - low) / 2;
                if (lines[middle].line == line)
                {
                    return &lines[middle];
                }
                if (lines[middle].line < line)
                {
                    low = middle + 1;
                }
                else
                {
                    high = middle;
                }
            }
            return nullptr;
        }

        static const _code_section_line_t *_section_line_at(const _code_frame_t &frame, uint32_t line) { return _section_line_in(frame.section_lines, frame.section_line_count, line); }

        uint32_t _code_section_rows(const _code_frame_t &frame, uint32_t line, uint32_t *above)
        {
            if (above)
            {
                *above = 0;
            }
            if (!frame.section_line_count)
            {
                return 0;
            }
            const _code_section_line_t *entry = _section_line_at(frame, line);
            if (!entry)
            {
                return 0;
            }
            if (above)
            {
                *above = entry->above;
            }
            return entry->above + entry->below;
        }

        uint32_t _code_text_rows(const _code_frame_t &frame, uint32_t line)
        {
            uint32_t total = _line_map_rows(frame.state->map, line);
            if (!total)
            {
                return 0; // hidden by a fold: no text rows, and no sections either
            }
            uint32_t sections = _code_section_rows(frame, line, nullptr);
            return sections < total ? total - sections : 1; // a visible line always draws at least its own row
        }

        uint32_t _code_text_row_in(const _line_map_t &map, const _code_section_line_t *sections, uint32_t section_count, uint32_t line)
        {
            const _code_section_line_t *entry = _section_line_in(sections, section_count, line);
            return _line_map_row_of(map, line) + (entry ? entry->above : 0);
        }

        uint32_t _code_text_row(const _code_frame_t &frame, uint32_t line) { return _code_text_row_in(frame.state->map, frame.section_lines, frame.section_line_count, line); }

        bool _code_row_is_text(const _code_frame_t &frame, uint32_t line, uint32_t within, uint32_t *text_within)
        {
            uint32_t above = 0;
            _code_section_rows(frame, line, &above);
            uint32_t text = _code_text_rows(frame, line);
            if (within < above)
            {
                if (text_within)
                {
                    *text_within = 0;
                }
                return false;
            }
            uint32_t local = within - above;
            if (text && local < text)
            {
                if (text_within)
                {
                    *text_within = local;
                }
                return true;
            }
            if (text_within)
            {
                *text_within = text ? text - 1 : 0;
            }
            return false;
        }

        void _code_sections_apply(_code_frame_t *frame)
        {
            _code_view_state_t *state = frame->state;
            if (state->section_hash == frame->section_hash)
            {
                return; // the same sections in the same places: the map already counts them
            }
            // The union of the lines that had sections and the lines that have them, each total
            // rewritten as "the text rows it had, plus the sections it has now". A line's text
            // rows are recovered from the map by taking off what this view last added to it,
            // which is the whole reason the applied table is kept.
            uint32_t old_index = 0;
            uint32_t index = 0;
            while (old_index < state->sections.length || index < frame->section_line_count)
            {
                uint32_t old_line = old_index < state->sections.length ? state->sections.data[old_index].line : UINT32_MAX;
                uint32_t line = index < frame->section_line_count ? frame->section_lines[index].line : UINT32_MAX;
                uint32_t at = minimum(old_line, line);
                uint32_t was = 0;
                uint32_t now = 0;
                if (old_line == at)
                {
                    was = state->sections.data[old_index].above + state->sections.data[old_index].below;
                    old_index++;
                }
                if (line == at)
                {
                    now = frame->section_lines[index].above + frame->section_lines[index].below;
                    index++;
                }
                if (at >= frame->line_count)
                {
                    continue;
                }
                uint32_t total = _line_map_rows(state->map, at);
                if (!total)
                {
                    continue; // a fold hid it since; `_apply_folds` owns that line and it carries no section
                }
                uint32_t text = was < total ? total - was : 1;
                _line_map_set_rows(&state->map, at, text + now);
            }
            list_clear(&state->sections);
            for (uint32_t copy = 0; copy < frame->section_line_count; copy++)
            {
                list_push(&state->sections, frame->section_lines[copy]);
            }
            state->section_hash = frame->section_hash;
        }

        // The applied table is a **shadow of the map** and has to be spliced exactly as the map
        // is, or the next apply subtracts rows from a line that no longer carries them. The map's
        // splice rewrites the lines the edit wrote back to one row each and shifts everything
        // below by what the edit added: so an entry inside that rewritten range has already lost
        // its section rows and is dropped, and an entry below it moves with its line.
        void _code_sections_splice(_code_view_state_t *state, uint32_t line, uint32_t removed, uint32_t inserted)
        {
            uint32_t kept = 0;
            for (uint32_t index = 0; index < state->sections.length; index++)
            {
                _code_section_line_t entry = state->sections.data[index];
                if (entry.line <= line + removed)
                {
                    continue; // in the range the splice reset - an entry at its end shifts exactly onto the last reset line
                }
                entry.line = entry.line + inserted - removed;
                state->sections.data[kept++] = entry;
            }
            state->sections.length = kept;
            state->section_hash = _sections_hash(state->sections.data, state->sections.length);
        }

        void _code_sections_forget(_code_view_state_t *state)
        {
            list_clear(&state->sections);
            state->section_hash = 0;
        }

        // The absolute row a placed section starts at. A below section sits after the line's text,
        // whose height the solve may have corrected this very frame, so it is asked of the map
        // here rather than remembered.
        static uint32_t _section_row(const _code_frame_t &frame, const _code_section_placed_t &section)
        {
            uint32_t first = _line_map_row_of(frame.state->map, section.line);
            if (section.side == code_section_side_t::above)
            {
                return first + section.row;
            }
            uint32_t above = 0;
            _code_section_rows(frame, section.line, &above);
            return first + above + _code_text_rows(frame, section.line) + section.row;
        }

        bool _code_section_row_of(const _code_frame_t &frame, const char *name, uint32_t *row, uint32_t *rows)
        {
            if (!name || !name[0])
            {
                return false;
            }
            for (uint32_t index = 0; index < frame.section_count; index++)
            {
                const code_section_t &section = frame.options.sections[frame.sections[index].index];
                if (!section.id || strcmp(section.id, name) != 0)
                {
                    continue;
                }
                if (row)
                {
                    *row = _section_row(frame, frame.sections[index]);
                }
                if (rows)
                {
                    *rows = frame.sections[index].rows;
                }
                return true;
            }
            return false;
        }

        void _code_sections_declare(_code_frame_t *frame, builder_t builder, const viewport_t &viewport, uint32_t first_line, uint32_t last_line)
        {
            float32_t row = frame->row_points;
            if (!frame->section_count || !(row > 0.0f))
            {
                return;
            }
            // From the gutter's right edge to where the text ends on the right, and it does not
            // move under a horizontal scroll: a section is interface, not text, and content that
            // slid sideways under a fixed gutter would be unusable. The gutter is declared after
            // the rows and draws over them, so a section that stopped short of it would leave a
            // strip of the view's own ground; starting at its edge is what makes the pane meet it.
            // **It ends where the rows do**, short of the view's own track: a view
            // nested in the pane draws its track beside the outer one's, never on it.
            float32_t left = frame->gutter_points;
            float32_t width = maximum(_code_text_right(*frame, (float32_t)viewport.size.x) - left, 1.0f);
            for (uint32_t index = 0; index < frame->section_count; index++)
            {
                const _code_section_placed_t &placed = frame->sections[index];
                if (placed.line < first_line || placed.line > last_line)
                {
                    continue;
                }
                const code_section_t &section = frame->options.sections[placed.index];
                float64_t y = (float64_t)_section_row(*frame, placed) * (float64_t)row;
                float32_t height = (float32_t)placed.rows * row;
                if (y + (float64_t)height <= viewport.offset_y || y >= viewport.offset_y + (float64_t)viewport.size.y)
                {
                    continue; // its line is visible but it is not: an app is asked for what is on screen and nothing else
                }
                box_t shell = {};
                shell.id = "section";
                shell.key = hash_text(section.id); // never null: a section without one was not placed
                shell.width = fixed(width);
                shell.height = fixed(height);
                shell.position = position_t::absolute;
                shell.offset = {left, (float32_t)(y - viewport.offset_y)};
                shell.overflow = overflow_t::clip; // the rows around it are `visible` for a caret and a squiggle; what the app draws is its own business and stays inside
                begin_box(builder, shell);
                if (section.declare)
                {
                    // Handed back with `line` **resolved**: a section that follows an anchor has
                    // no line of its own to read, and "which line am I on" is the first thing a
                    // pane asks - a peek's title, a diff's hunk, an accept's range all start there.
                    code_section_t resolved = section;
                    resolved.line = placed.line;
                    section.declare(section.user_data, builder, resolved, {0.0f, 0.0f, width, height});
                }
                end_box(builder);
            }
        }
    } // namespace ui
} // namespace pyco
