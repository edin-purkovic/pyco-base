// block.cpp - the code block: code shown and not edited - a markdown fence in a rendered view, a snippet in
// a help pane.
//
// The code view's display-only sibling: its colors (`_code_token_color`), its grid and its token bound, with none of
// its document, highlighter, carets or provider. What it keeps between frames, behind its entry's pointer, is **its own
// copy of the text** and what identifies it, each line's start and its lexer's entry state - threaded from 0 through
// every line once when the text changes, so a block comment opened on line 1 colors line 3. What it lays out is the
// lines inside this frame's clip alone, each over at most the token bound's bytes, drawn from `box_t::placed` once the
// solve has said where the block stands - from the copy, never from the caller's text, which may be gone by then.

#include "internal.h"

#include <math.h>   // isfinite: a width given
#include <stdio.h>  // snprintf: a cut line's mark
#include <string.h> // strlen: the lines mark's cells, a selection over it

namespace pyco
{
    namespace ui
    {
        static uint32_t *g_code_block_laid;        // a case's counter of the lines laid out, or null
        static uint32_t *g_code_block_laid_glyphs; // ... and of their glyphs

        void _code_block_laid_set(uint32_t *lines, uint32_t *glyphs)
        {
            g_code_block_laid = lines;
            g_code_block_laid_glyphs = glyphs;
        }

        // ---- the kept state -------------------------------------------------------------------------

        // The copy and its lines given back: the cache is as made, empty.
        static void _code_block_contents_free(_code_block_cache_t *cache)
        {
            if (cache->text)
            {
                free(cache->allocator, cache->text, (size_t)cache->copied + 1);
            }
            if (cache->starts)
            {
                free(cache->allocator, cache->starts, sizeof(uint32_t) * ((size_t)cache->line_count + 1));
            }
            if (cache->entries)
            {
                free(cache->allocator, cache->entries, sizeof(uint32_t) * (size_t)maximum(cache->line_count, 1u));
            }
            cache->text = nullptr;
            cache->copied = 0;
            cache->starts = nullptr;
            cache->entries = nullptr;
            cache->line_count = 0;
            cache->more = 0;
        }

        static void _code_block_cache_free(_code_block_cache_t *cache)
        {
            if (!cache)
            {
                return;
            }
            _code_block_contents_free(cache);
            pyco::text::state_table_free(&cache->states);
            free(cache->allocator, cache, sizeof(*cache));
        }

        static void _code_block_release(void *value, void *user_data)
        {
            PYCO_UNUSED(user_data); // (value, user_data), in that order
            _code_block_cache_free(((_code_block_state_t *)value)->cache);
        }

        state_kind_t _code_block_kind(context_t owner)
        {
            return register_state(owner, "ui.code_block", sizeof(_code_block_state_t), alignof(_code_block_state_t), state_lifetime_t::while_declared, _code_block_release, nullptr);
        }

        // ---- the grid ---------------------------------------------------------------------------------

        // The style a block draws in and what it measures by: always on the grid. `face` {} is the builtin JetBrains
        // Mono - never the scope's, which inside prose is the prose's; the ui's theme and style carry no monospace face
        // of their own (theme_t holds colors and sizes; a style's {} face is the context's default, tree.cpp's
        // `default_face`), and the code view names this one (view.cpp's `_resolve`). A face that is not monospace is
        // refused, its handle in `refused`, and the default drawn instead.
        struct _code_block_style_t
        {
            pyco::text::text_style_t style; // pixels
            float32_t cell;                 // points: a cell's advance
            float32_t row;                  // points: a line's height
            uint32_t tab_width;             // cells
            uint64_t refused;               // the face the caller named that is not monospace; 0 = none
            float32_t width;                // points: the width it stands in; 0 = it grows (a refused width too)
            uint32_t refused_width;         // the bits of a width the caller gave that is negative or not finite; 0 = none
            float32_t padding[4];           // points: left, top, right, bottom
            uint32_t refused_padding;       // the bits of the first edge the caller gave that is negative or not finite; 0 = none
            bool unmeasured;                // the face measured no row or no cell: nothing laid out, its size 0
        };

        static _code_block_style_t _code_block_style(builder_t builder, const code_block_options_t &options)
        {
            _code_block_style_t resolved = {};
            pyco::text::context_t text = text_context(context(builder));
            float32_t pixels_per_point = scale(builder) > 0.0f ? scale(builder) : 1.0f;
            resolved.style.pixel_size = (options.font_size > 0.0f ? options.font_size : font_size(builder)) * pixels_per_point;
            resolved.tab_width = options.tab_width ? options.tab_width : 4u;
            resolved.style.tab_width = (float32_t)resolved.tab_width;
            resolved.style.grid = true;
            pyco::text::face_t face = options.face;
            if (handle_is_valid(face.handle) && !pyco::text::metrics(text, face, resolved.style.pixel_size).monospace)
            {
                resolved.refused = face.handle.value;
                face = {};
            }
            resolved.style.face = handle_is_valid(face.handle) ? face : pyco::text::builtin_face(text, pyco::text::font_t::jetbrains_mono);
            pyco::text::face_metrics_t metrics = pyco::text::metrics(text, resolved.style.face, resolved.style.pixel_size);
            resolved.cell = metrics.advance / pixels_per_point;
            resolved.row = (metrics.ascent + metrics.descent + metrics.line_gap) / pixels_per_point;
            // A face that measures nothing - its making refused, a size of 0 or not finite: no grid to lay the
            // lines on, so no size and nothing drawn, never a made-up row.
            resolved.unmeasured = !_code_measured(resolved.row) || !_code_measured(resolved.cell);
            // The width it stands in: negative or not finite is the caller's error, and the block grows; a
            // positive width narrower than a cell is a narrow column, legal, and it scrolls.
            if (options.width < 0.0f || !isfinite(options.width))
            {
                memcpy(&resolved.refused_width, &options.width, sizeof(resolved.refused_width));
            }
            else
            {
                resolved.width = options.width;
            }
            // Its padding, each edge to points - a hairline's pixels over the scale - and one negative or not finite
            // the caller's error, 0, as the width is.
            const length_t edges[4] = {options.padding.left, options.padding.top, options.padding.right, options.padding.bottom};
            for (uint32_t edge = 0; edge < 4; edge++)
            {
                if (!edges[edge].set)
                {
                    continue;
                }
                float32_t value = edges[edge].device_pixels ? edges[edge].value / pixels_per_point : edges[edge].value;
                if (value < 0.0f || !isfinite(value))
                {
                    if (!resolved.refused_padding)
                    {
                        memcpy(&resolved.refused_padding, &edges[edge].value, sizeof(resolved.refused_padding));
                    }
                    continue;
                }
                resolved.padding[edge] = value;
            }
            return resolved;
        }

        static float32_t _code_block_across(const _code_block_style_t &resolved) { return resolved.padding[0] + resolved.padding[2]; }
        static float32_t _code_block_down(const _code_block_style_t &resolved) { return resolved.padding[1] + resolved.padding[3]; }

        // **The room below the lines**: the bottom padding, or the track's where the track shows and is taller -
        // the track is drawn over the block's bottom edge, so it takes the padding's room first and never covers a line.
        static float32_t _code_block_below(builder_t builder, const _code_block_style_t &resolved, bool bar) { return maximum(resolved.padding[3], bar ? scrollbar_width(builder) : 0.0f); }

        // **The outer box's whole size where the block is given its width**: that width across, and the lines
        // down with a scrollbar's room where the solver will show the sideways track - asked of the solver's own rule, at
        // the scope's scale, with nothing read from the last solve. The one answer both doors give: `code_block_size`
        // measures it and `code_block` draws it, so a row measured ahead is the row drawn.
        // The padding inside it: the lines against the width less its sides, as the solver's viewport is the box
        // less its padding.
        static vector2_t _code_block_outer(builder_t builder, const _code_block_style_t &resolved, vector2_t lines)
        {
            float32_t pixels_per_point = scale(builder) > 0.0f ? scale(builder) : 1.0f;
            float32_t room = maximum(resolved.width - _code_block_across(resolved), 0.0f);
            bool bar = scroll_track_shows(lines.x * pixels_per_point, room * pixels_per_point);
            return {resolved.width, resolved.padding[1] + lines.y + _code_block_below(builder, resolved, bar)};
        }

        // A line's end before its break - "\n", or "\r\n", the buffer's rule - and where the next line begins. The text's
        // last line break closes its last line and opens none: a fence's lines each end in one.
        static uint32_t _code_block_line_end(string_t text, uint32_t begin, uint32_t *next)
        {
            const char *feed = begin < text.length ? (const char *)memchr(text.data + begin, '\n', text.length - begin) : nullptr;
            uint32_t end = feed ? (uint32_t)(feed - text.data) : text.length;
            *next = feed ? end + 1 : text.length;
            if (end > begin && text.data[end - 1] == '\r')
            {
                end--;
            }
            return end;
        }

        // The lines from `begin` to the text's end: none at its end, unless the text is empty - one empty line then.
        static uint32_t _code_block_lines_from(string_t text, uint32_t begin)
        {
            if (begin >= text.length)
            {
                return text.length == 0 ? 1u : 0u;
            }
            uint32_t lines = 0;
            while (begin < text.length)
            {
                _code_block_line_end(text, begin, &begin);
                lines++;
            }
            return lines;
        }

        // A line's cells on the grid, by layout's rule without a font: a grapheme's `grapheme_cells`, a tab to the next
        // stop of `tab_width` cells, a control character - a zero byte - none. An ASCII byte before another is a grapheme
        // of its own (only CR LF joins two, and no line holds a feed), so it is one cell, or none for a control, without
        // the segmenter.
        uint32_t _code_block_cells(string_t line, uint32_t tab_width)
        {
            uint32_t stop = tab_width ? tab_width : 4u;
            uint32_t cells = 0;
            uint32_t offset = 0;
            while (offset < line.length)
            {
                unsigned char byte = (unsigned char)line.data[offset];
                if (byte == '\t')
                {
                    cells = (cells / stop + 1) * stop;
                    offset++;
                    continue;
                }
                if (byte < 0x80 && (offset + 1 >= line.length || (unsigned char)line.data[offset + 1] < 0x80))
                {
                    cells += byte >= 0x20 && byte != 0x7f ? 1u : 0u;
                    offset++;
                    continue;
                }
                uint32_t next = offset;
                cells += pyco::text::grapheme_cells(line, offset, &next);
                offset = next > offset ? next : offset + 1;
            }
            return cells;
        }

        // **A line is drawn over at most TOKENIZE_LINE_BYTES of its bytes** - laid out, lexed and counted over the same -
        // cut back to a grapheme's start: the bounds hold the block's lines and bytes, and one line may be
        // all of them (a minified file in a fence), which would be a paragraph of millions of glyphs every frame it is
        // seen. The code view cuts a long line into rows for the same reason; here what is past the cut is said by a
        // muted mark at the line's end. One rule with the lexer's: what is lexed is what is drawn.
        static uint32_t _code_block_cut(string_t line)
        {
            uint32_t bound = pyco::text::TOKENIZE_LINE_BYTES;
            if (line.length <= bound)
            {
                return line.length;
            }
            // Asked of a window, never of the whole line: a cluster may run on for the rest of it (a letter and a megabyte
            // of combining marks), and `next_grapheme` would walk it all, each frame it is seen. The answer is the same: a
            // break at or before the bound is decided by the code points up to the one that starts there, which the window
            // holds whole (a code point is at most four bytes); a cluster running past the bound answers past it in the
            // window as in the line, and the cut is its start.
            string_t window = {line.data, minimum(line.length, bound + 4)};
            uint32_t before = pyco::text::previous_grapheme(window, bound);
            uint32_t after = pyco::text::next_grapheme(window, before);
            return after <= bound ? after : before; // the bound itself where it stands between two graphemes
        }

        // The mark after a cut line: its bytes past the cut, said - one ASCII cell a byte of it.
        static uint32_t _code_block_mark(uint32_t rest, char *buffer, uint32_t capacity)
        {
            int32_t written = snprintf(buffer, capacity, " %u more byte%s", rest, rest == 1 ? "" : "s");
            return written > 0 ? minimum((uint32_t)written, capacity - 1) : 0u;
        }

        // A line's cells as drawn: its cut's, and its mark's - what the block's width is made of, and where the draw puts
        // the mark, so the two cannot disagree.
        static uint32_t _code_block_line_cells(string_t line, uint32_t tab_width)
        {
            uint32_t cut = _code_block_cut(line);
            uint32_t cells = _code_block_cells({line.data, cut}, tab_width);
            if (cut < line.length)
            {
                char mark[48];
                cells += _code_block_mark(line.length - cut, mark, sizeof(mark));
            }
            return cells;
        }

        // A kept line's end in the copy, before its break: from the next line's start, never a search.
        static uint32_t _code_block_stop(const _code_block_cache_t *cache, uint32_t line)
        {
            uint32_t start = cache->starts[line];
            uint32_t end = cache->starts[line + 1];
            if (end > start && cache->text[end - 1] == '\n')
            {
                end--;
            }
            if (end > start && cache->text[end - 1] == '\r')
            {
                end--;
            }
            return end;
        }

        // What of the text the block keeps: whole lines up to whichever bound comes first, lines or bytes - their bytes
        // (`copied`, up to the last kept line's break), their count and the widest one's cells - and the lines past them,
        // counted and nothing more.
        struct _code_block_shape_t
        {
            uint32_t line_count, more, widest_cells, copied;
        };

        static _code_block_shape_t _code_block_shape(string_t text, uint32_t tab_width)
        {
            _code_block_shape_t shape = {};
            uint32_t begin = 0;
            while (begin < text.length && shape.line_count < CODE_BLOCK_MAXIMUM_LINES)
            {
                uint32_t next = 0;
                uint32_t end = _code_block_line_end(text, begin, &next);
                if (next > CODE_BLOCK_MAXIMUM_BYTES)
                {
                    break; // a line the byte bound cuts: it and the rest are past it, as past the line bound
                }
                shape.widest_cells = maximum(shape.widest_cells, _code_block_line_cells({text.data + begin, end - begin}, tab_width));
                shape.line_count++;
                begin = next;
            }
            if (text.length == 0)
            {
                shape.line_count = 1; // an empty text is one empty line
            }
            shape.copied = begin;
            shape.more = text.length ? _code_block_lines_from(text, begin) : 0;
            return shape;
        }

        // The cache made whole for this text, in one pass beside the copy: each line's start, and the lexer over every
        // line once to thread the states - a line past the token bound read not at all, its exit state its entry state
        // (the highlighter's rule). Everything is asked for before the old contents go, so a refusal - said - leaves the
        // cache as it was, and the caller writes nothing.
        static bool _code_block_cache_make(_code_block_cache_t *cache, string_t text, const _code_block_shape_t &shape, const pyco::text::language_t *language)
        {
            allocator_t *allocator = cache->allocator;
            uint32_t line_count = shape.line_count;
            char *copy = (char *)allocate(allocator, (size_t)shape.copied + 1);
            uint32_t *starts = allocate_array<uint32_t>(allocator, (size_t)line_count + 1);
            uint32_t *entries = allocate_array<uint32_t>(allocator, maximum(line_count, 1u));
            bool lexed = language && language->tokenize;
            size_t token_room = (size_t)pyco::text::TOKENIZE_LINE_BYTES + 1;
            pyco::text::token_t *tokens = lexed ? allocate_array<pyco::text::token_t>(allocator_temporary(), token_room) : nullptr;
            if (!copy || !starts || !entries || (lexed && !tokens))
            {
                set_error("ui: the room for a code block's copy of %u bytes in %u lines was refused: it is not drawn this frame", shape.copied, line_count);
                if (copy)
                {
                    free(allocator, copy, (size_t)shape.copied + 1);
                }
                if (starts)
                {
                    free(allocator, starts, sizeof(uint32_t) * ((size_t)line_count + 1));
                }
                if (entries)
                {
                    free(allocator, entries, sizeof(uint32_t) * (size_t)maximum(line_count, 1u));
                }
                if (tokens)
                {
                    free(allocator_temporary(), tokens, sizeof(pyco::text::token_t) * token_room);
                }
                return false;
            }
            _code_block_contents_free(cache);
            pyco::text::state_table_clear(&cache->states); // the ids the old states named mean nothing under the new
            if (shape.copied)
            {
                memcpy(copy, text.data, shape.copied);
            }
            copy[shape.copied] = 0;
            string_t kept = {copy, shape.copied};
            uint32_t begin = 0;
            uint32_t state = 0;
            for (uint32_t line = 0; line < line_count; line++)
            {
                uint32_t next = 0;
                uint32_t end = _code_block_line_end(kept, begin, &next);
                starts[line] = begin;
                entries[line] = state;
                if (lexed && end - begin <= pyco::text::TOKENIZE_LINE_BYTES)
                {
                    uint32_t count = 0;
                    state = language->tokenize(language->tokenize_user_data, {kept.data + begin, end - begin}, state, tokens, (uint32_t)token_room, &count, &cache->states);
                }
                begin = next;
            }
            starts[line_count] = shape.copied;
            if (tokens)
            {
                free(allocator_temporary(), tokens, sizeof(pyco::text::token_t) * token_room);
            }
            cache->text = copy;
            cache->copied = shape.copied;
            cache->line_count = line_count;
            cache->more = shape.more;
            cache->starts = starts;
            cache->entries = entries;
            return true;
        }

        // ---- drawing -----------------------------------------------------------------------------------

        // What the canvas's `placed` call draws from, in the frame's memory: the cache, whose copy and counts it reads
        // at the draw - never the caller's text, nor a count its call saw.
        struct _code_block_draw_t
        {
            _code_block_cache_t *cache;
            pyco::text::text_style_t style;
            float32_t row;                         // points
            float32_t cell;                        // points
            uint32_t selected_begin, selected_end; // the caller's range, made safe (`_code_block_range`): equal = none
            color_t selection;
            code_block_mark_t *marks; // the caller's, copied into the frame's memory and made safe as the selection is
            uint32_t mark_count;
            uint64_t block; // the block's own box: what a line mark's ground runs to the edges of
        };

        // ---- a selection the app owns ----------------------------------------------------

        // A byte of the text moved back to its code point's start: past the text, the text's end; inside a code point,
        // at most three continuation bytes back - never a read past the text.
        static uint32_t _code_block_point_start(string_t text, uint32_t offset)
        {
            offset = minimum(offset, text.length);
            for (uint32_t step = 0; step < 3 && offset > 0 && offset < text.length && ((unsigned char)text.data[offset] & 0xC0) == 0x80; step++)
            {
                offset--;
            }
            return offset;
        }

        // The column a byte of a kept line stands at, as drawn: the cells of what is before it, cut at the line's cut.
        // Past the cut - in the bytes " N more bytes" stands for - a range's begin is the mark's first cell and its end
        // the mark's last, so a selection there is drawn over the mark.
        static uint32_t _code_block_column(string_t whole, uint32_t cut, uint32_t at, uint32_t tab_width, bool end)
        {
            if (at <= cut)
            {
                return _code_block_cells({whole.data, at}, tab_width);
            }
            uint32_t cut_cells = _code_block_cells({whole.data, cut}, tab_width);
            if (!end)
            {
                return cut_cells;
            }
            char mark[48];
            return cut_cells + _code_block_mark(whole.length - cut, mark, sizeof(mark));
        }

        // The byte under a column of a kept line, by the grid's rule (`_code_block_cells`'s walk): the grapheme whose cells
        // hold it - a tab's cells its own, a control character none - and, past what is drawn of the line (its end, or
        // the cut and its mark), the line's true end.
        static uint32_t _code_block_byte_at(string_t whole, uint32_t tab_width, uint32_t column)
        {
            uint32_t cut = _code_block_cut(whole);
            string_t drawn = {whole.data, cut};
            uint32_t stop = tab_width ? tab_width : 4u;
            uint32_t cells = 0;
            uint32_t offset = 0;
            while (offset < cut)
            {
                unsigned char byte = (unsigned char)drawn.data[offset];
                uint32_t next = offset + 1;
                uint32_t after = cells;
                if (byte == '\t')
                {
                    after = (cells / stop + 1) * stop;
                }
                else if (byte < 0x80 && (offset + 1 >= cut || (unsigned char)drawn.data[offset + 1] < 0x80))
                {
                    after = cells + (byte >= 0x20 && byte != 0x7f ? 1u : 0u);
                }
                else
                {
                    next = offset;
                    after = cells + pyco::text::grapheme_cells(drawn, offset, &next);
                    next = next > offset ? next : offset + 1;
                }
                if (column < after)
                {
                    return offset;
                }
                cells = after;
                offset = next;
            }
            return whole.length;
        }

        // A range's fill on one kept line, under its text - the selection's, and a mark's band: the columns of the range's
        // part on this line, and a cell more where the range runs on past the line's text (its break). Nothing where the
        // range misses the line.
        static void _code_block_fill_line(render_buffer_t buffer, const _code_block_draw_t *draw, uint32_t line, string_t whole, uint32_t cut, uint32_t begin, uint32_t end, const paint_t &paint)
        {
            const _code_block_cache_t *cache = draw->cache;
            uint32_t start = cache->starts[line];
            uint32_t next = cache->starts[line + 1];
            if (begin >= end || end <= start || begin >= next)
            {
                return;
            }
            uint32_t text_end = start + whole.length;
            uint32_t from = _code_block_column(whole, cut, minimum(maximum(begin, start), text_end) - start, cache->tab_width, false);
            uint32_t to = end > text_end ? _code_block_column(whole, cut, whole.length, cache->tab_width, true) + 1u : _code_block_column(whole, cut, end - start, cache->tab_width, true);
            if (to > from)
            {
                style_t style = {};
                style.fill = paint;
                add_rect(buffer, {(float32_t)from * draw->cell, (float32_t)line * draw->row, (float32_t)(to - from) * draw->cell, draw->row}, style);
            }
        }

        // The marks on one kept line, in the order given (`code_block_mark_t`): a line mark the row across `width`, a
        // band mark under its bytes.
        static void _code_block_mark_line(render_buffer_t buffer, const _code_block_draw_t *draw, uint32_t line, string_t whole, uint32_t cut, float32_t from, float32_t to)
        {
            const _code_block_cache_t *cache = draw->cache;
            uint32_t start = cache->starts[line];
            uint32_t next = cache->starts[line + 1];
            for (uint32_t index = 0; index < draw->mark_count; index++)
            {
                const code_block_mark_t &mark = draw->marks[index];
                if (!mark.lines)
                {
                    _code_block_fill_line(buffer, draw, line, whole, cut, mark.begin, mark.end, mark.paint);
                    continue;
                }
                if (mark.begin >= mark.end || mark.end <= start || mark.begin >= next)
                {
                    continue;
                }
                style_t style = {};
                style.fill = mark.paint;
                add_rect(buffer, {from, (float32_t)line * draw->row, to - from, draw->row}, style);
            }
        }

        static rectangle_t _code_block_intersect(rectangle_t left, rectangle_t right)
        {
            float32_t x = maximum(left.x, right.x);
            float32_t y = maximum(left.y, right.y);
            float32_t far_x = minimum(left.x + left.width, right.x + right.width);
            float32_t far_y = minimum(left.y + left.height, right.y + right.height);
            return {x, y, maximum(far_x - x, 0.0f), maximum(far_y - y, 0.0f)};
        }

        // One line's paint runs: a run a token whose kind the theme colors; a kind it leaves unset is the text's paint.
        // `line` is the cut (`_code_block_cut`), never past the token bound: the cut is the bound's one rule.
        static uint32_t _code_block_runs(const theme_t &tokens, string_t line, const pyco::text::language_t *language, uint32_t entry, pyco::text::state_table_t *states, text_run_t **runs)
        {
            *runs = nullptr;
            string_t lexed = line;
            if (!language || !language->tokenize || !lexed.length)
            {
                return 0;
            }
            pyco::text::token_t *found = allocate_array<pyco::text::token_t>(allocator_temporary(), (size_t)lexed.length + 1);
            text_run_t *written = allocate_array<text_run_t>(allocator_temporary(), (size_t)lexed.length + 1);
            if (!found || !written)
            {
                set_error("ui: the room for a code block line's %u tokens was refused: it is drawn plain this frame", lexed.length + 1);
                return 0;
            }
            uint32_t count = 0;
            language->tokenize(language->tokenize_user_data, lexed, entry, found, lexed.length + 1, &count, states);
            uint32_t written_count = 0;
            for (uint32_t index = 0; index < count; index++)
            {
                color_t color = _code_token_color(tokens, found[index].kind);
                if (color.a <= 0.0f || found[index].byte_end <= found[index].byte_begin)
                {
                    continue;
                }
                text_run_t &run = written[written_count++];
                run = {};
                run.byte_begin = found[index].byte_begin;
                run.byte_end = found[index].byte_end;
                run.paint = solid(color);
            }
            *runs = written;
            return written_count;
        }

        // Once the frame is solved: the lines inside this frame's clip, each laid out on the grid and drawn with its
        // tokens' colors - and nothing else of the block is laid out.
        static void _code_block_draw(void *user_data, builder_t builder, element_t element)
        {
            const _code_block_draw_t *draw = (const _code_block_draw_t *)user_data;
            const _code_block_cache_t *cache = draw->cache;
            element_result_t placed = element_result(builder, element_id(builder, element));
            if (!placed.present || !(placed.scale > 0.0f) || !(draw->row > 0.0f))
            {
                return;
            }
            rectangle_t seen = _code_block_intersect(placed.clip, placed.rectangle);
            if (seen.height <= 0.0f || seen.width <= 0.0f)
            {
                return; // scrolled out of its view: nothing laid out
            }
            uint32_t rows = cache->line_count + (cache->more ? 1u : 0u);
            float32_t top = (seen.y - placed.rectangle.y) / placed.scale;
            float32_t bottom = (seen.y + seen.height - placed.rectangle.y) / placed.scale;
            uint32_t first = (uint32_t)minimum(floorf(maximum(top, 0.0f) / draw->row), (float32_t)rows);
            uint32_t past = (uint32_t)minimum(ceilf(maximum(bottom, 0.0f) / draw->row), (float32_t)rows);
            const theme_t &tokens = theme(builder);
            render_buffer_t buffer = element_render(builder, element);
            pyco::text::context_t text = text_context(context(builder));
            allocator_t *scratch = allocator_temporary();
            // A line mark's ground: across the block's whole box - its padding both sides and the room past the widest line -
            // in the lines' points, so a changed line reads to the block's edges, never stopping at the padding
            // or the widest line; and across the lines' own box where that runs further, scrolled. The block's box is this
            // frame's solve, asked inside it; where it is not, the box shown, as before.
            element_result_t whole_box = element_result(builder, draw->block);
            rectangle_t edges = whole_box.present ? whole_box.rectangle : placed.clip;
            float32_t from = minimum(edges.x - placed.rectangle.x, 0.0f) / placed.scale;
            float32_t wide = maximum(placed.rectangle.width, edges.x + edges.width - placed.rectangle.x) / placed.scale;
            for (uint32_t line = first; line < minimum(past, cache->line_count); line++)
            {
                string_t whole = {cache->text + cache->starts[line], _code_block_stop(cache, line) - cache->starts[line]};
                uint32_t cut = _code_block_cut(whole);
                string_t bytes = {whole.data, cut}; // what is laid out, lexed and drawn: never past the bound
                _code_block_mark_line(buffer, draw, line, whole, cut, from, wide);
                _code_block_fill_line(buffer, draw, line, whole, cut, draw->selected_begin, draw->selected_end, solid(draw->selection));
                pyco::text::paragraph_t paragraph = pyco::text::layout(text, draw->style, bytes, {}, scratch);
                if (g_code_block_laid)
                {
                    (*g_code_block_laid)++;
                }
                if (g_code_block_laid_glyphs)
                {
                    *g_code_block_laid_glyphs += paragraph.glyph_count;
                }
                if (!paragraph.lines)
                {
                    continue; // refused, said by layout: that line is not drawn
                }
                text_run_t *runs = nullptr;
                // the cache's table: a lexer may intern what it meets again, the same bytes the same id
                uint32_t run_count = _code_block_runs(tokens, bytes, cache->language, cache->entries[line], &draw->cache->states, &runs);
                add_text(buffer, paragraph, {0.0f, (float32_t)line * draw->row}, solid(tokens.text), runs, run_count);
                pyco::text::free_paragraph(&paragraph, scratch);
                if (cut < whole.length)
                {
                    char said[48];
                    uint32_t length = _code_block_mark(whole.length - cut, said, sizeof(said));
                    uint32_t cut_cells = _code_block_cells(bytes, cache->tab_width);
                    pyco::text::paragraph_t mark = pyco::text::layout(text, draw->style, {said, length}, {}, scratch);
                    if (mark.lines)
                    {
                        add_text(buffer, mark, {(float32_t)cut_cells * draw->cell, (float32_t)line * draw->row}, solid(tokens.text_muted));
                    }
                    pyco::text::free_paragraph(&mark, scratch);
                }
            }
            if (cache->more && past > cache->line_count)
            {
                const char *said = format(builder, "%u more line%s", cache->more, cache->more == 1 ? "" : "s");
                for (uint32_t index = 0; index < draw->mark_count; index++)
                {
                    const code_block_mark_t &mark = draw->marks[index];
                    if (mark.begin < mark.end && mark.end > cache->copied && mark.begin < cache->length)
                    {
                        style_t style = {}; // a mark reaching past the kept lines: on the row that stands for them, as the selection is
                        style.fill = mark.paint;
                        float32_t left = mark.lines ? from : 0.0f;
                        add_rect(buffer, {left, (float32_t)cache->line_count * draw->row, (mark.lines ? wide : (float32_t)strlen(said) * draw->cell) - left, draw->row}, style);
                    }
                }
                if (draw->selected_begin < draw->selected_end && draw->selected_end > cache->copied && draw->selected_begin < cache->length)
                {
                    style_t style = {}; // a range reaching past the kept lines: over the mark that stands for them
                    style.fill = solid(draw->selection);
                    add_rect(buffer, {0.0f, (float32_t)cache->line_count * draw->row, (float32_t)strlen(said) * draw->cell, draw->row}, style);
                }
                pyco::text::paragraph_t paragraph = pyco::text::layout(text, draw->style, string(said), {}, scratch);
                if (paragraph.lines)
                {
                    add_text(buffer, paragraph, {0.0f, (float32_t)cache->line_count * draw->row}, solid(tokens.text_muted));
                }
                pyco::text::free_paragraph(&paragraph, scratch);
            }
        }

        // ---- the doors -----------------------------------------------------------------------------------

        // The block's state brought up to this text. Its copy is rebuilt in place where the text, its tab width or its
        // language moved - compared against what the cache says it copied, beside the copy - and the entry is written only
        // where it is new or says something once. Null where a room was refused - the cache's, said, or the write's,
        // which abandons the frame - and the block is not drawn this frame.
        static const _code_block_state_t *_code_block_kept(builder_t builder, uint64_t block, string_t text, const code_block_options_t &options, const _code_block_style_t &resolved)
        {
            context_t owner = context(builder);
            state_kind_t kind = _code_block_kind(owner);
            const _code_block_state_t *kept = (const _code_block_state_t *)state(builder, block, kind);
            // **Wherever a cache would be made, the write comes first** - no entry, or one standing with no
            // cache (a frame whose cache room was refused after its write): a cache is made only from what the write
            // copy holds, and a second declaration of the id in this frame is handed the first's copy - the cache it
            // made in it - where the snapshot still says none. With a cache, it is rebuilt in place, so a second
            // declaration reading the snapshot reads what the first rebuilt.
            _code_block_state_t *written = nullptr;
            if (!kept || !kept->cache)
            {
                written = (_code_block_state_t *)write_state(builder, block, kind);
                if (!written)
                {
                    return nullptr; // said, and the frame abandoned: nothing made
                }
                kept = written;
            }
            _code_block_cache_t *cache = kept->cache;
            uint64_t hash = options.version ? 0 : hash_wyhash_64(text.data, text.length);
            // The text the copy holds: the caller's version taken at its word; else its hash and length.
            bool same_text = cache && cache->version == options.version && (options.version || (cache->hash == hash && cache->length == text.length));
            bool same = same_text && cache->tab_width == resolved.tab_width && cache->language == options.language;
            if (resolved.refused && kept->refused_face != resolved.refused)
            {
                // said where it first differs: the entry keeps the face, and a block at rest writes nothing
                set_error("ui: code_block: face %llu is not monospace: drawn in JetBrains Mono", (unsigned long long)resolved.refused);
            }
            if (resolved.refused_width && kept->refused_width != resolved.refused_width)
            {
                // said where it first differs: the entry keeps the width's bits, and a block at rest writes nothing
                set_error("ui: code_block: a width of %g points is negative or not finite: the block grows", (double)options.width);
            }
            if (resolved.refused_padding && kept->refused_padding != resolved.refused_padding)
            {
                // said where it first differs: the entry keeps the edge's bits, and a block at rest writes nothing
                float32_t refused = 0.0f;
                memcpy(&refused, &resolved.refused_padding, sizeof(refused));
                set_error("ui: code_block: a padding edge of %g is negative or not finite: it is 0", (double)refused);
            }
            if (resolved.unmeasured && !kept->unmeasured)
            {
                // said where it first differs: the entry keeps it, and a block that stays unmeasured writes nothing
                set_error("ui: code_block: the face measures a row of %g points and a cell of %g: nothing is drawn until it measures", (double)resolved.row, (double)resolved.cell);
            }
            bool stale = same && options.version && text.length != cache->length;
            if (stale && kept->stale_length != text.length)
            {
                // the caller's version stood still while its text moved: the copy is drawn - safe, and wrong - and said once
                set_error("ui: code_block: a text of %u bytes under version %llu, copied at %u bytes: the version moves with the text", text.length, (unsigned long long)options.version, cache->length);
            }
            bool made = false;
            if (!same)
            {
                if (!cache)
                {
                    cache = allocate_struct<_code_block_cache_t>(allocator(owner));
                    if (!cache)
                    {
                        set_error("ui: the room for a code block's state was refused: it is not drawn this frame");
                        return nullptr;
                    }
                    cache->allocator = allocator(owner);
                    cache->states.allocator = cache->allocator;
                    made = true;
                }
                _code_block_shape_t shape = _code_block_shape(text, resolved.tab_width);
                if (!_code_block_cache_make(cache, text, shape, options.language))
                {
                    if (made)
                    {
                        _code_block_cache_free(cache);
                    }
                    return nullptr; // an old cache stands as it was, its identity with it
                }
                // the identity written with the copy, never apart from it
                cache->hash = hash;
                cache->version = options.version;
                cache->length = text.length;
                cache->tab_width = resolved.tab_width;
                cache->language = options.language;
                cache->widest_cells = shape.widest_cells;
            }
            uint32_t stale_length = stale ? text.length : 0u;
            if (!made && kept->refused_face == resolved.refused && kept->stale_length == stale_length && kept->refused_width == resolved.refused_width && kept->refused_padding == resolved.refused_padding && kept->unmeasured == resolved.unmeasured)
            {
                return kept; // nothing the entry says moved: nothing written, no frame asked - the copy, if rebuilt, drawn this frame
            }
            written = written ? written : (_code_block_state_t *)write_state(builder, block, kind);
            if (!written)
            {
                if (made)
                {
                    _code_block_cache_free(cache);
                }
                return nullptr; // said, and the frame abandoned; an existing cache is whole and names its own copy
            }
            written->cache = cache;
            written->refused_face = resolved.refused;
            written->stale_length = stale_length;
            written->refused_width = resolved.refused_width;
            written->refused_padding = resolved.refused_padding;
            written->unmeasured = resolved.unmeasured;
            return written;
        }

        static vector2_t _code_block_extent(const _code_block_style_t &resolved, uint32_t widest_cells, uint32_t line_count, uint32_t more)
        {
            if (resolved.unmeasured)
            {
                return {}; // no grid: no size, never a size of NaN handed to the solver
            }
            return {(float32_t)widest_cells * resolved.cell, (float32_t)(line_count + (more ? 1u : 0u)) * resolved.row};
        }

        void code_block(builder_t builder, string_t text, const code_block_options_t &options, source_t source)
        {
            if (!text.data)
            {
                text = {"", 0};
            }
            _code_block_style_t resolved = _code_block_style(builder, options);
            const char *name = options.id ? options.id : "code block";
            uint64_t block = id(builder, name, options.key);
            const _code_block_state_t *kept = _code_block_kept(builder, block, text, options, resolved);
            if (!kept)
            {
                request_frame(builder); // refused, said: asked again the next frame, as an abandoned frame is
            }
            if (resolved.unmeasured)
            {
                // said once by the entry, whose write asks the next frame; the draw and `code_block_offset_at` ask the grid
                // themselves, and lay out and answer nothing on it
                mark_refused(builder);
            }
            vector2_t size = {};
            if (kept)
            {
                size = _code_block_extent(resolved, kept->cache->widest_cells, kept->cache->line_count, kept->cache->more);
            }
            else
            {
                _code_block_shape_t shape = _code_block_shape(text, resolved.tab_width); // refused: its room kept, nothing drawn
                size = _code_block_extent(resolved, shape.widest_cells, shape.line_count, shape.more);
            }
            // The scrollbar's room below the lines, where the solver shows the sideways track: drawn over the container's own
            // edge, it would cover the last line. Given its width, decided now; grown, the box learns its width
            // only at the solve, so from what the solve said last frame - each through the solver's own rule.
            box_t outer = {};
            outer.id = name;
            outer.key = options.key;
            if (resolved.width > 0.0f)
            {
                vector2_t whole = _code_block_outer(builder, resolved, size);
                outer.width = fixed(whole.x);
                outer.height = fixed(whole.y);
            }
            else
            {
                element_result_t last = element_result(builder, block);
                bool wide = last.present && scroll_track_shows(last.content_extent.x, last.viewport.x);
                outer.width = grow();
                outer.height = fixed(resolved.padding[1] + size.y + _code_block_below(builder, resolved, wide));
            }
            // The padding is the box's own: the solver's viewport is the box less it, its clip the box, so the lines
            // scroll through it to the edge and the track stands on the edge, as in every scroll box. The bottom's room is in
            // the height above, the track's taken from it, so it is not the box's padding.
            outer.padding = {points(resolved.padding[0]), points(resolved.padding[1]), points(resolved.padding[2]), points(0.0f)};
            outer.overflow = overflow_t::scroll_x;
            outer.scroll_while_declared = true; // its offset goes with it, as the code view's does
            outer.scrollbars = true;
            outer.source = source;
            begin_box(builder, outer, source);
            box_t lines = {};
            lines.id = "lines";
            lines.width = fixed(size.x);
            lines.height = fixed(size.y);
            lines.source = source;
            if (kept)
            {
                _code_block_draw_t *draw = allocate_struct<_code_block_draw_t>(frame_allocator(builder));
                if (draw)
                {
                    draw->cache = kept->cache;
                    draw->style = resolved.style;
                    draw->row = resolved.row;
                    draw->cell = resolved.cell;
                    kept->cache->row = resolved.row; // what a point is answered by: the grid it is drawn on
                    kept->cache->cell = resolved.cell;
                    kept->cache->padding_left = resolved.padding[0]; // ... and where it stands
                    kept->cache->padding_top = resolved.padding[1];
                    draw->block = block;
                    // The caller's range, never trusted: clamped to the text, each end at its code point's start,
                    // an end before its begin none.
                    uint32_t begin = _code_block_point_start(text, options.selected_begin);
                    uint32_t end = _code_block_point_start(text, options.selected_end);
                    draw->selected_begin = begin < end ? begin : 0u;
                    draw->selected_end = begin < end ? end : 0u;
                    const theme_t &tokens = theme(builder);
                    draw->selection = options.selection_inactive && tokens.selection_inactive.a > 0.0f ? tokens.selection_inactive : tokens.selection;
                    // The caller's marks, copied for the frame and never trusted - each as the selection is - and a paint
                    // left unset none.
                    if (options.marks && options.mark_count)
                    {
                        draw->marks = allocate_array<code_block_mark_t>(frame_allocator(builder), options.mark_count);
                        if (!draw->marks)
                        {
                            set_error("ui: the room for a code block's %u marks was refused: they are not drawn this frame", options.mark_count);
                            mark_refused(builder);
                        }
                        for (uint32_t index = 0; draw->marks && index < options.mark_count; index++)
                        {
                            code_block_mark_t mark = options.marks[index];
                            uint32_t mark_begin = _code_block_point_start(text, mark.begin);
                            uint32_t mark_end = _code_block_point_start(text, mark.end);
                            if (mark_begin >= mark_end || mark.paint.kind == paint_kind_t::unset)
                            {
                                continue;
                            }
                            mark.begin = mark_begin;
                            mark.end = mark_end;
                            draw->marks[draw->mark_count++] = mark;
                        }
                    }
                    lines.placed = {_code_block_draw, draw};
                }
                else
                {
                    set_error("ui: the room for a code block's drawing was refused: it is not drawn this frame");
                }
            }
            box(builder, lines, source);
            end_box(builder);
        }

        bool code_block_offset_at(builder_t builder, const char *name, uint64_t key, vector2_t point, uint32_t *offset)
        {
            if (offset)
            {
                *offset = 0;
            }
            uint64_t block = id(builder, name ? name : "code block", key);
            element_result_t placed = element_result(builder, block);
            const _code_block_state_t *kept = (const _code_block_state_t *)state(builder, block, _code_block_kind(context(builder)));
            const _code_block_cache_t *cache = kept ? kept->cache : nullptr;
            if (!placed.present || !cache || !(placed.scale > 0.0f) || !(cache->row > 0.0f) || !(cache->cell > 0.0f) || !offset)
            {
                return false; // not solved the frame before, or nothing kept: never a stale shape's answer
            }
            uint32_t rows = cache->line_count + (cache->more ? 1u : 0u);
            if (!rows)
            {
                return true; // no text: its only byte is 0
            }
            // `pointer(builder)`'s space - the scope's points from the window's origin - into the block's pixels, then
            // its content's points: the sideways scroll added, the scale the solve placed it at. **The point is the app's
            // and never trusted**: an infinite or a far one is clamped as any point outside the box is, and a coordinate
            // that is not a number fails every comparison below, which reads it as the far edge on its axis (the box's
            // right edge, the last row) - never a cast of it: the column is made from `inside_x`, clamped to the box's
            // width first. The snapshot's `cache` is rebuilt in place and freed only with the state, so it is never stale.
            float32_t pixels_x = point.x * scale(builder);
            float32_t pixels_y = point.y * scale(builder);
            float32_t inside_x = minimum(pixels_x - placed.rectangle.x, placed.rectangle.width);              // right of the box: its shown edge
            float32_t y = (pixels_y - placed.rectangle.y) / placed.scale - cache->padding_top;                // the padding stepped over
            uint32_t row = y <= 0.0f ? 0u : (uint32_t)minimum(floorf(y / cache->row), (float32_t)(rows - 1)); // above the box the first line, below it the last
            if (row >= cache->line_count)
            {
                *offset = cache->length; // the "N more lines" row: the text's true end
                return true;
            }
            uint32_t start = cache->starts[row];
            string_t whole = {cache->text + start, _code_block_stop(cache, row) - start};
            if (inside_x < 0.0f)
            {
                *offset = start; // left of the box: the line's first byte, its scrolled-out part included
                return true;
            }
            float32_t x = inside_x / placed.scale - cache->padding_left + (float32_t)scroll_offset(builder, block).x;
            uint32_t column = (uint32_t)minimum(floorf(maximum(x, 0.0f) / cache->cell), (float32_t)UINT32_MAX);
            *offset = start + _code_block_byte_at(whole, cache->tab_width, column);
            return true;
        }

        vector2_t code_block_size(builder_t builder, string_t text, const code_block_options_t &options)
        {
            if (!text.data)
            {
                text = {"", 0};
            }
            _code_block_style_t resolved = _code_block_style(builder, options);
            uint64_t block = id(builder, options.id ? options.id : "code block", options.key);
            const _code_block_state_t *kept = (const _code_block_state_t *)state(builder, block, _code_block_kind(context(builder)));
            const _code_block_cache_t *cache = kept ? kept->cache : nullptr;
            vector2_t lines = {};
            if (cache && options.version && cache->version == options.version && cache->tab_width == resolved.tab_width)
            {
                lines = _code_block_extent(resolved, cache->widest_cells, cache->line_count, cache->more); // the caller's word for the text: nothing read
            }
            else
            {
                _code_block_shape_t shape = _code_block_shape(text, resolved.tab_width);
                lines = _code_block_extent(resolved, shape.widest_cells, shape.line_count, shape.more);
            }
            if (resolved.width > 0.0f)
            {
                return _code_block_outer(builder, resolved, lines);
            }
            return {lines.x + _code_block_across(resolved), lines.y + _code_block_down(resolved)}; // grown: the padding round the lines, no track
        }
    } // namespace ui
} // namespace pyco
