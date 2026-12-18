// draw.cpp - one row of the code editor, and one cell of its gutter.
//
// A row draws itself into its own render buffer, in this order: the current-line wash, the
// selection bands of every caret, the indent guides, the text as one `add_text` with a run per
// token, the whitespace marks, the preedit's rule, and the carets over everything. One
// `add_text` and not one per color, because a line is one paragraph - which is what the line
// cache, the tab stops, the kerning across a color boundary and the caret arithmetic are all
// written against.
//
// The gutter's cell is the same idea on the left: a number, the app's markers, and the fold
// chevron. It is declared after every row and placed at the viewport's own left edge, so it
// draws over the text a horizontal scroll slides under it.

#include "internal.h"

namespace pyco
{
    namespace ui
    {
        static void _fill(render_buffer_t buffer, rectangle_t rectangle, color_t color)
        {
            if (color.a <= 0.0f)
            {
                return;
            }
            style_t style = {};
            style.fill = solid(color);
            add_rect(buffer, rectangle, style);
        }

        // A markup color a theme left unset (alpha 0) is its role's: a theme made
        // before markup had colors still tells a heading from its text.
        static color_t _or_role(color_t markup, color_t role) { return markup.a > 0.0f ? markup : role; }

        // The syntax group, by kind. A color the theme leaves unset ({}) draws in the text paint,
        // which is what makes a language that reports more kinds than a theme distinguishes
        // legible rather than wrong. Every kind is named here and the switch has no `default:`,
        // so a kind added to the enum is named by -Wswitch before it can draw as nothing.
        // Declared in internal.h because the minimap paints the same kinds the same way and
        // two copies of a table like this drift.
        color_t _code_token_color(const theme_t &tokens, pyco::text::token_kind_t kind)
        {
            using pyco::text::token_kind_t;
            switch (kind)
            {
            case token_kind_t::keyword:
                return tokens.syntax.keyword;
            case token_kind_t::type:
                return tokens.syntax.type;
            case token_kind_t::function:
                return tokens.syntax.function;
            case token_kind_t::variable:
            case token_kind_t::parameter:
                return tokens.syntax.variable;
            case token_kind_t::field:
            case token_kind_t::label:
                return tokens.syntax.field;
            case token_kind_t::constant:
                return tokens.syntax.constant;
            case token_kind_t::number:
                return tokens.syntax.number;
            case token_kind_t::string:
                return tokens.syntax.string;
            case token_kind_t::escape:
                return tokens.syntax.escape;
            case token_kind_t::comment:
            case token_kind_t::documentation:
                return tokens.syntax.comment;
            case token_kind_t::operator_token:
                return tokens.syntax.operator_token;
            case token_kind_t::punctuation:
            case token_kind_t::bracket:
                return tokens.syntax.punctuation;
            case token_kind_t::preprocessor:
                return tokens.syntax.preprocessor;
            case token_kind_t::attribute:
                return tokens.syntax.attribute;
            case token_kind_t::error:
                return tokens.syntax.error;
            case token_kind_t::heading:
                return _or_role(tokens.syntax.heading, tokens.syntax.keyword);
            case token_kind_t::emphasis:
                return _or_role(tokens.syntax.emphasis, tokens.syntax.type);
            case token_kind_t::strong:
                return _or_role(tokens.syntax.strong, tokens.syntax.constant);
            case token_kind_t::link:
                return _or_role(tokens.syntax.link, tokens.syntax.function);
            case token_kind_t::link_target:
                return _or_role(tokens.syntax.link_target, tokens.syntax.escape);
            case token_kind_t::code:
                return _or_role(tokens.syntax.code, tokens.syntax.string);
            case token_kind_t::quote:
                return _or_role(tokens.syntax.quote, tokens.syntax.comment);
            case token_kind_t::plain:
            case token_kind_t::count:
                return {};
            }
            return {};
        }

        // Whether two runs are painted the same. Field by field and only the two fields a run
        // here ever sets - never a memcmp, which would compare the padding of a struct an
        // aggregate initialiser is not required to fill in.
        static bool _same_paint(const paint_t &left, const paint_t &right)
        {
            return left.kind == right.kind && left.color.r == right.color.r && left.color.g == right.color.g && left.color.b == right.color.b && left.color.a == right.color.a;
        }

        // The severity's color: the same three a gutter mark uses, so a squiggle and the mark
        // beside it always say the same thing. Declared in internal.h for the same reason
        // `_code_token_color` is - the minimap's strip says it a third time, and three copies of
        // a table this small drift without anything reporting it.
        color_t _code_severity_color(const theme_t &tokens, pyco::text::severity_t severity)
        {
            switch (severity)
            {
            case pyco::text::severity_t::error:
                return tokens.error;
            case pyco::text::severity_t::warning:
                return tokens.warning;
            default:
                return tokens.text_muted;
            }
        }

        // One diagnostic as this line draws it: the byte range clipped to the line and shifted
        // past the preedit, which is what every other range on a row is.
        struct _line_mark_t
        {
            uint32_t begin, end;
            pyco::text::severity_t severity;
        };

        static uint32_t _line_marks(_code_frame_t *frame, uint32_t begin, uint32_t end, uint32_t preedit_at, uint32_t preedit_length, uint32_t drawn_length, _line_mark_t **out)
        {
            *out = nullptr;
            if (!frame->diagnostics || !frame->document->_state)
            {
                return 0;
            }
            const _code_document_t &state = *frame->document->_state;
            int32_t first = _code_diagnostic_first_at(state, begin);
            if (first < 0)
            {
                return 0;
            }
            const list_t<_code_diagnostic_t> &list = state.analysis.diagnostics;
            uint32_t count = 0;
            for (uint32_t index = (uint32_t)first; index < list.length && list.data[index].begin < end; index++)
            {
                count += list.data[index].end > begin ? 1 : 0;
            }
            if (!count)
            {
                return 0;
            }
            _line_mark_t *marks = allocate_array<_line_mark_t>(_code_scratch(), count);
            if (!marks)
            {
                set_error("ui: the room for %u diagnostic mark(s) on a row was refused: they are not drawn this frame", count); // drawn next frame
                return 0;
            }
            uint32_t written = 0;
            for (uint32_t index = (uint32_t)first; index < list.length && list.data[index].begin < end; index++)
            {
                const _code_diagnostic_t &diagnostic = list.data[index];
                if (diagnostic.end <= begin)
                {
                    continue;
                }
                uint32_t from = diagnostic.begin > begin ? diagnostic.begin - begin : 0;
                uint32_t to = minimum(diagnostic.end - begin, drawn_length);
                if (preedit_length)
                {
                    from = from > preedit_at ? from + preedit_length : from;
                    to = to > preedit_at ? to + preedit_length : to;
                }
                to = minimum(maximum(to, from + 1), drawn_length);
                marks[written++] = {from, to, diagnostic.severity};
            }
            *out = marks;
            return written;
        }

        // ---- the provider's layers over the lexer ---------------------------

        // The codepoint ending at `at`, and whether there is one in [from, at): the span's last
        // character, read from the text as it is now.
        static bool _codepoint_before(const pyco::text::buffer_t &buffer, uint32_t from, uint32_t at, uint32_t *codepoint)
        {
            if (at <= from)
            {
                return false;
            }
            uint32_t start = at - 1;
            while (start > from && at - start < 4 && ((uint8_t)pyco::text::buffer_at(buffer, start) & 0xc0u) == 0x80u)
            {
                start--; // back over the continuation bytes to the one that begins it
            }
            char bytes[4]; // read in place: a span's color asks nothing that can be refused
            uint32_t read = pyco::text::buffer_read(buffer, start, at, bytes, sizeof(bytes));
            pyco::text::decode({bytes, read}, 0, codepoint);
            return true;
        }

        // In chunks read in place, each decoded up to the last sequence it holds whole.
        static bool _all_word_characters(const pyco::text::buffer_t &buffer, uint32_t begin, uint32_t end)
        {
            char chunk[256];
            uint32_t at = begin;
            while (at < end)
            {
                uint32_t read = pyco::text::buffer_read(buffer, at, minimum(end, at + (uint32_t)sizeof(chunk)), chunk, sizeof(chunk));
                bool last = at + read == end;
                uint32_t local = 0;
                while (local < read && (last || read - local >= 4))
                {
                    uint32_t codepoint = 0;
                    local = pyco::text::decode({chunk, read}, local, &codepoint);
                    if (!pyco::text::is_word_character(codepoint))
                    {
                        return false;
                    }
                }
                if (!local)
                {
                    return false; // the range runs past the text's end
                }
                at += local;
            }
            return end > begin;
        }

        // One layer's spans that reach the line [begin, end) of the text as it is now, placed through
        // the layer's bridge, clipped to the line and in its drawn bytes. A search finds the first
        // that can: a span ending at or before where the line's start was, then, ends at or before
        // the line's start now - a bridge never carries a place back past where it came from - and
        // from there each in order, until one begins past the line.
        //
        // **The end rule** (VS Code's): text put in exactly at a span's end - the end's two sides
        // part - made of word characters only, after a span whose last character is one, is the
        // span's, read from the text as it is now. An identifier being typed keeps its color until
        // the provider says what it is; `foo.` or `foo ` does not lend the dot or the space its own.
        static uint32_t _layer_spans(const pyco::text::editor_t &editor, const _code_layer_read_t &layer, uint32_t begin, uint32_t end, uint32_t preedit_at, uint32_t preedit_length, uint32_t drawn_length,
                                     pyco::text::token_t *out, uint32_t capacity)
        {
            uint32_t then = 0;
            if (!pyco::text::bridge_unmap(editor, layer.bridge, begin, &then))
            {
                return 0;
            }
            uint32_t low = 0;
            uint32_t high = layer.count;
            while (low < high)
            {
                uint32_t middle = low + (high - low) / 2;
                if (layer.spans[middle].end <= then)
                {
                    low = middle + 1;
                }
                else
                {
                    high = middle;
                }
            }
            uint32_t written = 0;
            for (uint32_t index = low; index < layer.count && written < capacity; index++)
            {
                const pyco::text::token_span_t &span = layer.spans[index];
                uint32_t from = span.begin;
                uint32_t to = span.end;
                bool kept = pyco::text::bridge_map_range(editor, layer.bridge, &from, &to);
                if (from >= end && from > begin)
                {
                    break; // it begins past the line, and every one after it does too
                }
                if (!kept)
                {
                    // Deleted since, and so is every span up to the last byte then that was put where
                    // this one collapsed: each of those begins at or past that place and ends at or
                    // before it. One search past them, never a walk - a deletion of half the file
                    // leaves its spans on the one line it closed up on, every frame until the next
                    // publish.
                    uint32_t reach = 0;
                    if (pyco::text::bridge_last_at(editor, layer.bridge, to, pyco::text::map_side_t::before, &reach))
                    {
                        uint32_t skip = index + 1;
                        uint32_t top = layer.count;
                        while (skip < top)
                        {
                            uint32_t middle = skip + (top - skip) / 2;
                            if (layer.spans[middle].end <= reach)
                            {
                                skip = middle + 1;
                            }
                            else
                            {
                                top = middle;
                            }
                        }
                        index = skip - 1; // the loop steps to the first that may still reach the line
                    }
                    continue;
                }
                if (span.kind == pyco::text::token_kind_t::plain)
                {
                    continue; // no color of the layer's own: what is under it shows
                }
                uint32_t after = 0;
                uint32_t last = 0;
                if (pyco::text::bridge_map(editor, layer.bridge, span.end, pyco::text::map_side_t::after, &after) && after > to && _all_word_characters(editor.buffer, to, after) &&
                    _codepoint_before(editor.buffer, from, to, &last) && pyco::text::is_word_character(last))
                {
                    to = after;
                }
                if (to <= begin || from >= end)
                {
                    continue;
                }
                uint32_t lo = maximum(from, begin) - begin;
                uint32_t hi = minimum(to, end) - begin;
                if (preedit_length)
                {
                    lo = lo > preedit_at ? lo + preedit_length : lo;
                    hi = hi > preedit_at ? hi + preedit_length : hi;
                }
                hi = minimum(hi, drawn_length);
                if (hi > lo)
                {
                    out[written++] = {lo, hi, span.kind, span.modifiers};
                }
            }
            return written;
        }

        // `top` over `under`, per character: where a span of `top` lies its kind shows, splitting any
        // token of `under` it covers part of; everywhere else `under` stands. Both sorted and not
        // overlapping, and so is what comes out - VS Code's merge of its semantic tokens over its
        // grammar's.
        static uint32_t _overlay(const pyco::text::token_t *under, uint32_t under_count, const pyco::text::token_t *top, uint32_t top_count, pyco::text::token_t *out)
        {
            uint32_t written = 0;
            uint32_t index = 0;
            uint32_t resume = 0; // where what is left of under[index] begins: a span may have covered its front
            for (uint32_t span = 0; span < top_count; span++)
            {
                const pyco::text::token_t &over = top[span];
                while (index < under_count)
                {
                    uint32_t from = maximum(under[index].byte_begin, resume);
                    if (from >= under[index].byte_end)
                    {
                        index++;
                        continue;
                    }
                    if (from >= over.byte_begin)
                    {
                        break;
                    }
                    out[written++] = {from, minimum(under[index].byte_end, over.byte_begin), under[index].kind, under[index].modifiers};
                    if (under[index].byte_end > over.byte_begin)
                    {
                        break; // it goes on under the span
                    }
                    index++;
                }
                out[written++] = over;
                resume = over.byte_end;
                while (index < under_count && under[index].byte_end <= resume)
                {
                    index++;
                }
            }
            for (; index < under_count; index++)
            {
                uint32_t from = maximum(under[index].byte_begin, resume);
                if (from < under[index].byte_end)
                {
                    out[written++] = {from, under[index].byte_end, under[index].kind, under[index].modifiers};
                }
            }
            return written;
        }

        bool _code_color_stops(const code_document_t &document, uint32_t line, uint32_t *at)
        {
            const pyco::text::buffer_t &buffer = document.editor.buffer;
            if (!_code_brackets_lexical(document) || line >= pyco::text::buffer_line_count(buffer))
            {
                return false; // no lexer, nothing colored to stop
            }
            uint32_t begin = pyco::text::buffer_line_offset(buffer, line);
            uint32_t bound = pyco::text::highlighter_bound(document.highlighter);
            if (_code_line_text_end(buffer, line) - begin <= bound)
            {
                return false;
            }
            *at = begin + bound;
            return true;
        }

        uint32_t _code_layer_line(const code_document_t &document, const _code_layer_read_t &layer, uint32_t line, uint32_t bound, pyco::text::token_t *out, uint32_t capacity)
        {
            const pyco::text::buffer_t &buffer = document.editor.buffer;
            uint32_t lines = pyco::text::buffer_line_count(buffer);
            if (line >= lines)
            {
                return 0;
            }
            uint32_t begin = pyco::text::buffer_line_offset(buffer, line);
            uint32_t end = line + 1 < lines ? pyco::text::buffer_line_offset(buffer, line + 1) - 1 : pyco::text::buffer_length(buffer); // before its line feed
            end = end - begin > bound ? begin + bound : end;                                                                            // ... and no further than the bound
            return _layer_spans(document.editor, layer, begin, end, 0, 0, end - begin, out, capacity);
        }

        uint32_t _code_line_colors(_code_frame_t *frame, uint32_t begin, uint32_t end, const pyco::text::token_t *lexer, uint32_t lexer_count, uint32_t preedit_at, uint32_t preedit_length,
                                   uint32_t drawn_length, const pyco::text::token_t **out)
        {
            *out = lexer;
            if (!frame->layered)
            {
                return lexer_count;
            }
            const pyco::text::token_t *under = lexer;
            uint32_t count = lexer_count;
            pyco::text::token_t *placed = allocate_array<pyco::text::token_t>(_code_scratch(), (size_t)drawn_length + 1); // spans are not empty and do not overlap: one a byte at most
            if (!placed)
            {
                set_error("ui: the room for a row's provider colors was refused: the lexer's are drawn this frame");
                return lexer_count;
            }
            for (uint32_t layer = 0; layer < (uint32_t)pyco::text::token_layer_t::count; layer++) // the syntax, then the semantic over it
            {
                if (!frame->layers[layer].count)
                {
                    continue;
                }
                uint32_t spans = _layer_spans(frame->document->editor, frame->layers[layer], begin, end, preedit_at, preedit_length, drawn_length, placed, drawn_length + 1);
                if (!spans)
                {
                    continue;
                }
                pyco::text::token_t *merged = allocate_array<pyco::text::token_t>(_code_scratch(), (size_t)count + (size_t)spans * 2 + 1);
                if (!merged)
                {
                    set_error("ui: the room to lay a provider's colors over a row's was refused: the layers below are drawn this frame");
                    break;
                }
                count = _overlay(under, count, placed, spans, merged);
                under = merged;
            }
            *out = under;
            return count;
        }

        // What an app's range style draws with the text, in the drawn bytes of the
        // row: its underline, its strike-through and its glyphs' color, gathered as the row walks its
        // grounds.
        struct _code_line_style_t
        {
            uint32_t from, to;
            code_underline_t underline;
            paint_t underline_paint;
            paint_t strikethrough;
            paint_t foreground;
        };

        static text_decoration_t _underline_decoration(code_underline_t underline)
        {
            switch (underline)
            {
            case code_underline_t::straight:
                return text_decoration_t::underline;
            case code_underline_t::wavy:
                return text_decoration_t::squiggle;
            case code_underline_t::dotted:
                return text_decoration_t::dotted;
            case code_underline_t::none:
                break;
            }
            return text_decoration_t::none;
        }

        // The line's tokens as paint runs, with the provider's kinds over them and the
        // diagnostics' squiggles and the app's lines under and through them. One list and not four, because `add_text` takes one:
        // runs may not overlap, so a colored word with a squiggle under it is a single run
        // carrying both, and the boundaries are swept rather than layered.
        //
        // Only the lines the highlighter has reached have the lexer's tokens - the rest are drawn in
        // the text paint until the frontier arrives, which is what makes a jump to the end of a
        // million lines cost a bounded amount per frame - but neither a squiggle nor a provider's
        // layer waits for the frontier: they are the provider's answers and they are placed already.
        //
        // **One underline and one strike-through a run**. The underline is the
        // first of these that holds: a diagnostic's squiggle - what is wrong with a name outranks
        // everything said about it - then the Command-held word's link, which is the person's own
        // gesture and lasts only while it is held, then an app's range style, the later source over
        // the earlier. Two underlines are never drawn: they sit on the same line of the face, and two
        // there read as one smudge, not as two statements. The strike-through is the app's where a
        // style gives one, else a deprecated token's, in the token's own color.
        static uint32_t _line_runs(_code_frame_t *frame, const _code_row_t &row, uint32_t begin, uint32_t end, uint32_t preedit_at, uint32_t preedit_length, uint32_t drawn_length,
                                   const _code_line_style_t *styles, uint32_t style_count, text_run_t **runs)
        {
            // A whole line's tokens are its cache entry's; a cut line's row has its own slice of them.
            uint32_t token_count = 0;
            const pyco::text::token_t *tokens = !row.row && row.last ? pyco::text::cached_line_tokens(*frame->state->lines, row.line, &token_count)
                                                                     : pyco::text::cached_row_tokens(*frame->state->lines, row.line, row.begin, &token_count);
            if (frame->disabled)
            {
                token_count = 0; // a disabled view draws in one dimmed paint: colors would read as enabled
            }
            else
            {
                token_count = _code_line_colors(frame, begin, end, tokens, tokens ? token_count : 0, preedit_at, preedit_length, drawn_length, &tokens);
            }
            _line_mark_t *marks = nullptr;
            uint32_t mark_count = _line_marks(frame, begin, end, preedit_at, preedit_length, drawn_length, &marks);
            // The Command-held word, if it is on this line: an underline in `link`, drawn as a run
            // like a squiggle is, so a word that carries both carries them in one run.
            bool linked = frame->link_end > frame->link_begin && frame->link_begin >= begin && frame->link_end <= end;
            uint32_t link_from = linked ? frame->link_begin - begin : 0;
            uint32_t link_to = linked ? frame->link_end - begin : 0;
            if (linked && preedit_length)
            {
                link_from = link_from > preedit_at ? link_from + preedit_length : link_from;
                link_to = link_to > preedit_at ? link_to + preedit_length : link_to;
            }

            if (!token_count && !mark_count && !linked && !style_count)
            {
                return 0;
            }

            text_run_t *written = allocate_array<text_run_t>(_code_scratch(), (size_t)token_count * 2 + (size_t)mark_count * 2 + (size_t)style_count * 2 + 2);
            if (!written)
            {
                set_error("ui: the room for a row's runs was refused: it is drawn in one paint this frame");
                return 0;
            }
            uint32_t written_count = 0;
            uint32_t position = 0;
            uint32_t token_index = 0;
            while (position < drawn_length)
            {
                while (token_index < token_count && tokens[token_index].byte_end <= position)
                {
                    token_index++;
                }
                uint32_t next = drawn_length;
                color_t color = {};
                bool deprecated = false;
                if (token_index < token_count && tokens[token_index].byte_begin <= position)
                {
                    color = _code_token_color(*frame->tokens, tokens[token_index].kind);
                    deprecated = (tokens[token_index].modifiers & pyco::text::TOKEN_MODIFIER_DEPRECATED) != 0;
                    next = minimum(next, tokens[token_index].byte_end);
                }
                else if (token_index < token_count)
                {
                    next = minimum(next, tokens[token_index].byte_begin);
                }
                bool under = linked && link_from <= position && position < link_to;
                if (linked && link_from > position)
                {
                    next = minimum(next, link_from);
                }
                else if (under)
                {
                    next = minimum(next, link_to);
                }
                bool marked = false;
                pyco::text::severity_t severity = pyco::text::severity_t::hint;
                for (uint32_t index = 0; index < mark_count; index++)
                {
                    if (marks[index].begin <= position && position < marks[index].end)
                    {
                        severity = marked ? (pyco::text::severity_t)minimum((uint32_t)severity, (uint32_t)marks[index].severity) : marks[index].severity;
                        marked = true;
                        next = minimum(next, marks[index].end);
                    }
                    else if (marks[index].begin > position)
                    {
                        next = minimum(next, marks[index].begin);
                    }
                }
                // The app's lines and glyph color: the later source's over the earlier, each slot on its own.
                text_decoration_t styled = text_decoration_t::none;
                paint_t styled_paint = {};
                paint_t struck = {};
                paint_t foreground = {};
                for (uint32_t index = 0; index < style_count; index++)
                {
                    if (styles[index].from <= position && position < styles[index].to)
                    {
                        if (styles[index].underline != code_underline_t::none)
                        {
                            styled = _underline_decoration(styles[index].underline);
                            styled_paint = styles[index].underline_paint;
                        }
                        struck = styles[index].strikethrough.kind != paint_kind_t::unset ? styles[index].strikethrough : struck;
                        foreground = styles[index].foreground.kind != paint_kind_t::unset ? styles[index].foreground : foreground;
                        next = minimum(next, styles[index].to);
                    }
                    else if (styles[index].from > position)
                    {
                        next = minimum(next, styles[index].from);
                    }
                }
                // The glyphs' paint: the link's while Command is held over the word, else the app's own
                // color, else the token kind's - none in a disabled view, whose one dimmed paint says
                // it takes nothing.
                paint_t glyphs = color.a > 0.0f ? solid(color) : paint_t{};
                if (foreground.kind != paint_kind_t::unset && !frame->disabled)
                {
                    glyphs = foreground;
                }
                if (struck.kind == paint_kind_t::unset && deprecated)
                {
                    struck = glyphs.kind != paint_kind_t::unset ? glyphs : frame->text_paint;
                }
                next = maximum(next, position + 1);
                bool lined = styled != text_decoration_t::none || struck.kind != paint_kind_t::unset;
                if (glyphs.kind != paint_kind_t::unset || marked || under || lined)
                {
                    text_run_t run = {};
                    run.byte_begin = position;
                    run.byte_end = next;
                    run.paint = under ? solid(frame->tokens->link) : glyphs;
                    run.decoration = marked ? text_decoration_t::squiggle : (under ? text_decoration_t::underline : styled);
                    run.decoration_paint = marked ? solid(_code_severity_color(*frame->tokens, severity)) : (under ? solid(frame->tokens->link) : styled_paint);
                    run.strikethrough_paint = struck;
                    // A run that says exactly what the one before it says is that run: the sweep
                    // splits at every boundary, and two neighbours that agree are one word.
                    const text_run_t *previous = written_count ? &written[written_count - 1] : nullptr;
                    if (previous && previous->byte_end == position && previous->decoration == run.decoration && _same_paint(previous->paint, run.paint) &&
                        _same_paint(previous->decoration_paint, run.decoration_paint) && _same_paint(previous->strikethrough_paint, run.strikethrough_paint))
                    {
                        written[written_count - 1].byte_end = next;
                    }
                    else
                    {
                        written[written_count++] = run;
                    }
                }
                position = next;
            }
            *runs = written;
            return written_count;
        }

        // A dot for a space and an arrow for a tab, at the cluster the byte sits in. Drawn from
        // the paragraph's own caret rectangles, so a tab's arrow is exactly as wide as the stop
        // it advanced to, whatever the tab width was.
        static void _draw_whitespace(_code_frame_t *frame, render_buffer_t buffer, const pyco::text::paragraph_t &paragraph, string_t text)
        {
            color_t color = frame->tokens->editor.whitespace.a > 0.0f ? frame->tokens->editor.whitespace : frame->tokens->text_disabled;
            float32_t scale = frame->scale;
            for (uint32_t at = 0; at < text.length; at++)
            {
                if (text.data[at] != ' ' && text.data[at] != '\t')
                {
                    continue;
                }
                rectangle_t from = pyco::text::caret_rectangle(paragraph, at);
                rectangle_t to = pyco::text::caret_rectangle(paragraph, at + 1);
                float32_t top = from.y / scale;
                float32_t height = from.height / scale;
                if (text.data[at] == ' ')
                {
                    float32_t dot = maximum(1.0f, frame->row_points * 0.08f);
                    _fill(buffer, {(from.x + to.x) * 0.5f / scale - dot * 0.5f, top + height * 0.5f - dot * 0.5f, dot, dot}, color);
                    continue;
                }
                float32_t left = from.x / scale + 1.0f;
                float32_t right = maximum(left + 2.0f, to.x / scale - 1.0f);
                float32_t middle = top + height * 0.5f;
                float32_t head = maximum(2.0f, frame->row_points * 0.15f);
                vector2_t arrow[] = {{left, middle}, {right, middle}, {right - head, middle - head}, {right, middle}, {right - head, middle + head}};
                stroke_t stroke = {};
                stroke.width = pixels(1);
                stroke.paint = solid(color);
                add_stroke(buffer, arrow, PYCO_COUNT_OF(arrow), stroke);
            }
        }

        // A hairline at every indent stop the line's own leading whitespace crosses. Its own,
        // rather than the block's: a guide that continued through a blank line would need the
        // lines around it, which is a walk of the document for a decoration.
        // One line's leading whitespace as columns, and whether that is all it has.
        static uint32_t _indent_of(const pyco::text::buffer_t &buffer, uint32_t line, uint32_t tab_width, bool *blank)
        {
            uint32_t at = pyco::text::buffer_line_offset(buffer, line);
            uint32_t end = line + 1 < pyco::text::buffer_line_count(buffer) ? pyco::text::buffer_line_offset(buffer, line + 1) : pyco::text::buffer_length(buffer);
            uint32_t columns = 0;
            while (at < end)
            {
                char character = pyco::text::buffer_at(buffer, at);
                if (character == ' ')
                {
                    columns++;
                }
                else if (character == '\t')
                {
                    columns += tab_width - columns % tab_width;
                }
                else
                {
                    break;
                }
                at++;
            }
            char rest = at < end ? pyco::text::buffer_at(buffer, at) : '\n';
            *blank = rest == '\n' || rest == '\r';
            return columns;
        }

        uint32_t _code_guide_columns(const pyco::text::buffer_t &buffer, uint32_t line, uint32_t tab_width)
        {
            bool blank = false;
            uint32_t columns = _indent_of(buffer, line, tab_width, &blank);
            if (!blank)
            {
                return columns;
            }
            // A blank line has no indentation of its own, and drawing none breaks every guide the
            // block above it was drawing. The next line that has one says what the block is.
            uint32_t lines = pyco::text::buffer_line_count(buffer);
            uint32_t limit = minimum(lines, line + 1 + CODE_GUIDE_LOOK_AHEAD);
            for (uint32_t below = line + 1; below < limit; below++)
            {
                bool empty = false;
                uint32_t indent = _indent_of(buffer, below, tab_width, &empty);
                if (!empty)
                {
                    return indent;
                }
            }
            return 0;
        }

        static void _draw_indent_guides(_code_frame_t *frame, render_buffer_t buffer, uint32_t line, float32_t height)
        {
            color_t color = frame->tokens->editor.indent_guide.a > 0.0f ? frame->tokens->editor.indent_guide : frame->tokens->divider;
            // A guide at every level, a level the document's width; a tab counts its own width to get there.
            const pyco::text::indentation_t &indentation = frame->document->indentation;
            uint32_t columns = _code_guide_columns(frame->document->editor.buffer, line, indentation.tab_width);
            float32_t advance = frame->digit_pixels / frame->scale;
            for (uint32_t column = indentation.width; column < columns; column += indentation.width)
            {
                _fill(buffer, {(float32_t)column * advance, 0.0f, maximum(1.0f / frame->scale, 0.5f), height}, color);
            }
        }

        // One ground of a row: the whole row, a band under a byte range of what
        // the row draws, or a box round one. `past_break` is the selection's: the newline after the
        // row is selected too.
        enum class _code_ground_kind_t : uint32_t
        {
            row = 0,
            band,
            box,
        };
        struct _code_ground_t
        {
            uint32_t from, to; // drawn bytes of the row, the preedit spliced in
            paint_t paint;
            _code_ground_kind_t kind;
            bool past_break;
        };

        // Another's caret set, if it can be drawn in this view: attached to the document's editor, not
        // the view's own, and given a paint.
        bool _code_remote_drawn(const _code_frame_t &frame, const code_remote_caret_t &other)
        {
            pyco::text::caret_set_t own = frame.view->carets;
            return other.paint.kind != paint_kind_t::unset && pyco::text::carets_attached(frame.document->editor, other.set) &&
                   !(other.set.index == own.index && other.set.generation == own.generation);
        }

        // A paint at a share of its opacity: a solid's color, or a pair's two ends.
        static paint_t _faded(paint_t paint, float32_t opacity)
        {
            paint.color.a *= opacity;
            paint.color_end.a *= opacity;
            return paint;
        }

        // The first match that reaches `begin`: they are in order and do not overlap, so it is the first
        // beginning at or after it - or the one before, where that one runs across it. A match a cut
        // line's row begins inside is that row's too.
        static uint32_t _first_match_reaching(const list_t<_code_match_t> &matches, uint32_t begin)
        {
            int32_t first = _code_match_first_at(matches, begin);
            uint32_t index = first < 0 ? matches.length : (uint32_t)first;
            while (index && matches.data[index - 1].end > begin)
            {
                index--;
            }
            return index;
        }

        // A byte of the line as the row draws it: past the preedit, that many bytes further along.
        static uint32_t _drawn(uint32_t local, uint32_t preedit_at, uint32_t preedit_length) { return preedit_length && local > preedit_at ? local + preedit_length : local; }

        // The list in its order: every fill first, in the order it was put down, then every box - an
        // outline, never narrower than two points (the bracket box's floor), so a box round a hairline
        // glyph still reads as a box. A range that draws no width at all has no band and no box.
        static void _draw_grounds(render_buffer_t buffer, const pyco::text::paragraph_t &paragraph, const list_t<_code_ground_t> &grounds, float32_t width, float32_t height, float32_t scale)
        {
            rectangle_t *bands = allocate_array<rectangle_t>(_code_scratch(), (size_t)paragraph.line_count + 1);
            if (!bands)
            {
                set_error("ui: the room for a row's bands was refused: its grounds are not drawn this frame");
                return;
            }
            for (uint32_t index = 0; index < grounds.length; index++)
            {
                const _code_ground_t &ground = grounds.data[index];
                if (ground.kind == _code_ground_kind_t::row)
                {
                    add_rect(buffer, {0.0f, 0.0f, width, height}, {.fill = ground.paint});
                    continue;
                }
                if (ground.kind != _code_ground_kind_t::band)
                {
                    continue;
                }
                uint32_t count = _text_bands(paragraph, ground.from, ground.to, 0.0f, scale, false, ground.past_break, bands);
                for (uint32_t band = 0; band < count; band++)
                {
                    add_rect(buffer, bands[band], {.fill = ground.paint});
                }
            }
            for (uint32_t index = 0; index < grounds.length; index++)
            {
                const _code_ground_t &ground = grounds.data[index];
                if (ground.kind != _code_ground_kind_t::box)
                {
                    continue;
                }
                uint32_t count = _text_bands(paragraph, ground.from, ground.to, 0.0f, scale, false, false, bands);
                for (uint32_t band = 0; band < count; band++)
                {
                    style_t outline = {};
                    outline.border = ground.paint;
                    outline.border_width = pixels(1);
                    add_rect(buffer, {bands[band].x, bands[band].y, maximum(bands[band].width, 2.0f), bands[band].height}, outline);
                }
            }
        }

        // The row a line is drawn as - the whole line, or one of a cut line's byte-rows
        // - in its own paragraph, whose offsets are the row's from `row.begin`. Everything about the
        // line as a place - the caret's line, a wash - is drawn on each of its rows; what is about its
        // first characters (the indent guides) on its first, and what stands after its text (the fold
        // plate, the newline a selection takes) on its last.
        void _code_draw_row(_code_frame_t *frame, builder_t builder, render_buffer_t buffer, const _code_row_t &row, const pyco::text::paragraph_t &paragraph, float32_t width)
        {
            const pyco::text::editor_t &editor = frame->document->editor;
            pyco::text::caret_set_t carets = frame->view->carets;
            const theme_t &tokens = *frame->tokens;
            float32_t scale = frame->scale;
            float32_t height = paragraph.size.y / scale;
            uint32_t line = row.line;
            uint32_t begin = row.begin;
            uint32_t end = row.end;
            // The newline after the line, which a selection running past it takes - on the row whose drawn
            // bytes reach it: a cut line's earlier rows end at their text, so no range runs past one.
            bool past_break = line + 1 < frame->line_count;

            // The preedit is spliced into what is drawn and is not in the buffer, so every offset
            // past it in this row is that many bytes further along. It is the row's where it begins
            // in it - at a row's start that row's, at the line's end the last row's - as `cached_row`
            // splices it.
            uint32_t preedit_at = 0;
            uint32_t preedit_length = 0;
            pyco::text::composition_t composition = pyco::text::editor_composition(editor, carets);
            if (composition.active && composition.offset >= begin && (composition.offset < row.text_end || (row.last && pyco::text::buffer_line_of(editor.buffer, composition.offset) == line)))
            {
                preedit_at = composition.offset - begin;
                preedit_length = composition.text.length;
            }
            uint32_t drawn_length = end - begin + preedit_length;

            // **The row's grounds, one list in one order**: what is painted under
            // the glyphs, from the quietest to the loudest - the caret's line, the app's line washes,
            // the app's range backgrounds (its sources, in the order listed), the selection, the word
            // highlight and the find matches - then every box, which is an outline and so is drawn
            // after every fill, where no fill can hide it. A selection must still read as selected
            // over anything an app paints, and a find match over a selection.
            list_t<_code_ground_t> grounds = {};
            list_init(&grounds, _code_scratch(), 16);
            list_t<_code_line_style_t> line_styles = {}; // ... and the lines the same styles draw with the text
            list_init(&line_styles, _code_scratch(), 4);
            bool grounds_whole = true; // a push refused: none of the row's grounds is drawn this frame, rather than some
            bool styles_whole = true;
            if (!frame->options.no_current_line && line == frame->caret_line && pyco::text::editor_caret_count(editor, carets) == 1 && !pyco::text::editor_has_selection(editor, carets) &&
                tokens.editor.current_line.a > 0.0f)
            {
                grounds_whole = list_push(&grounds, _code_ground_t{0, 0, solid(tokens.editor.current_line), _code_ground_kind_t::row, false}) != nullptr && grounds_whole;
            }
            // The app's own washes: what a pane hanging off a line points at, a diff hunk's body, a
            // conflict's half. A span is one entry however many lines it covers, and several on one line
            // compose in the order they were declared - the whole row each time, because a wash is about
            // the line as a place and one that stopped at the last glyph would read as a selection.
            for (uint32_t index = 0; index < frame->options.wash_count; index++)
            {
                const code_line_wash_t &wash = frame->options.washes[index];
                uint32_t first = 0;
                if (wash.paint.kind == paint_kind_t::unset || !_code_placed_line(*frame->document, wash.line, wash.anchor, &first) || line < first || line >= first + maximum(wash.lines, 1u))
                {
                    continue;
                }
                grounds_whole = list_push(&grounds, _code_ground_t{0, 0, wash.paint, _code_ground_kind_t::row, false}) != nullptr && grounds_whole;
            }
            // The app's range styles, each source's ranges that reach this line by a search, in the
            // order the view lists the sources: a background is a band under the glyphs, a box an
            // outline round them.
            for (uint32_t source = 0; source < frame->options.style_source_count; source++)
            {
                _code_style_walk_t walk = {};
                if (!_code_styles_begin(*frame->document, frame->options.style_sources[source], begin, end, &walk))
                {
                    continue;
                }
                uint32_t from = 0;
                uint32_t to = 0;
                const code_range_style_t *style = nullptr;
                while (_code_styles_next(*frame->document, &walk, &from, &to, &style))
                {
                    uint32_t local_from = _drawn(from > begin ? from - begin : 0, preedit_at, preedit_length);
                    uint32_t local_to = minimum(_drawn(minimum(to - begin, end - begin), preedit_at, preedit_length), drawn_length);
                    if (style->background.kind != paint_kind_t::unset)
                    {
                        grounds_whole = list_push(&grounds, _code_ground_t{local_from, local_to, style->background, _code_ground_kind_t::band, false}) != nullptr && grounds_whole;
                    }
                    if (style->box.kind != paint_kind_t::unset)
                    {
                        grounds_whole = list_push(&grounds, _code_ground_t{local_from, local_to, style->box, _code_ground_kind_t::box, false}) != nullptr && grounds_whole;
                    }
                    if (style->underline != code_underline_t::none || style->strikethrough.kind != paint_kind_t::unset || style->foreground.kind != paint_kind_t::unset)
                    {
                        styles_whole = list_push(&line_styles, _code_line_style_t{.from = local_from, .to = local_to, .underline = style->underline, .underline_paint = style->underline_paint, .strikethrough = style->strikethrough, .foreground = style->foreground}) != nullptr && styles_whole;
                    }
                }
            }
            // **Find in selection's range**, while the strip is open: the quietest of what find draws - a match's
            // color at a fraction - over the app's grounds and under the selections and the matches, so it reads as "the
            // search is here" and never as a match.
            uint32_t scope_begin = 0;
            uint32_t scope_end = 0;
            if (frame->view->find.open && _code_find_scope(*frame, &scope_begin, &scope_end) && scope_end > begin && scope_begin < end + (past_break ? 1u : 0u) &&
                tokens.editor.find_match.a > 0.0f)
            {
                color_t scope = tokens.editor.find_match;
                scope.a *= CODE_FIND_SCOPE_OPACITY;
                uint32_t local_from = _drawn(scope_begin > begin ? scope_begin - begin : 0, preedit_at, preedit_length);
                uint32_t local_to = _drawn(minimum(scope_end - begin, drawn_length), preedit_at, preedit_length);
                grounds_whole = list_push(&grounds, _code_ground_t{local_from, local_to, solid(scope), _code_ground_kind_t::band, past_break}) != nullptr && grounds_whole;
            }
            // Others' selections: over the app's grounds, which say something about the
            // text, and under the person's own selection, which another's must never hide.
            for (uint32_t remote = 0; remote < frame->options.remote_caret_count; remote++)
            {
                const code_remote_caret_t &other = frame->options.remote_carets[remote];
                if (!_code_remote_drawn(*frame, other))
                {
                    continue;
                }
                paint_t faded = _faded(other.paint, CODE_REMOTE_SELECTION_OPACITY);
                for (uint32_t index = 0; index < pyco::text::editor_caret_count(editor, other.set); index++)
                {
                    pyco::text::caret_t caret = pyco::text::editor_caret(editor, other.set, index);
                    uint32_t from = minimum(caret.anchor, caret.head);
                    uint32_t to = maximum(caret.anchor, caret.head);
                    if (from == to || to <= begin || from >= end)
                    {
                        continue;
                    }
                    uint32_t local_from = _drawn(from > begin ? from - begin : 0, preedit_at, preedit_length);
                    uint32_t local_to = _drawn(minimum(to - begin, drawn_length), preedit_at, preedit_length);
                    grounds_whole = list_push(&grounds, _code_ground_t{local_from, local_to, faded, _code_ground_kind_t::band, past_break}) != nullptr && grounds_whole;
                }
            }
            // The selection: `selection` where typing lands in this view, the inactive one everywhere
            // else, since a view keeps its selections without the keyboard. The newline
            // after this line is selected too whenever the range runs past what the row draws, and a
            // line that is the last of the buffer has none to select.
            color_t selection = _selection_color(builder, frame->focused);
            for (uint32_t index = 0; index < pyco::text::editor_caret_count(editor, carets); index++)
            {
                pyco::text::caret_t caret = pyco::text::editor_caret(editor, carets, index);
                uint32_t from = minimum(caret.anchor, caret.head);
                uint32_t to = maximum(caret.anchor, caret.head);
                if (from == to || to <= begin || from >= end)
                {
                    continue;
                }
                uint32_t local_from = _drawn(from > begin ? from - begin : 0, preedit_at, preedit_length);
                uint32_t local_to = _drawn(minimum(to - begin, drawn_length), preedit_at, preedit_length);
                grounds_whole = list_push(&grounds, _code_ground_t{local_from, local_to, solid(selection), _code_ground_kind_t::band, past_break}) != nullptr && grounds_whole;
            }
            // The other occurrences of the word the caret is in: on the screen almost always, so it
            // is the quietest of the three a person's own work puts here, and a find match or a
            // selection drawn over it has to win.
            const _code_occurrences_t &occurrences = *frame->state->occurrences;
            if (occurrences.matches.length && occurrences.word[0] && tokens.editor.word_highlight.a > 0.0f)
            {
                for (uint32_t match = _first_match_reaching(occurrences.matches, begin); match < occurrences.matches.length && occurrences.matches.data[match].begin < end; match++)
                {
                    const _code_match_t &range = occurrences.matches.data[match];
                    uint32_t from = _drawn(range.begin > begin ? range.begin - begin : 0, preedit_at, preedit_length);
                    uint32_t to = _drawn(minimum(range.end - begin, drawn_length), preedit_at, preedit_length);
                    grounds_whole = list_push(&grounds, _code_ground_t{from, to, solid(tokens.editor.word_highlight), _code_ground_kind_t::band, false}) != nullptr && grounds_whole;
                }
            }
            // The find matches on this line, the one the person is on in its own color - **while the strip is open**, as
            // the minimap's marks: a closed strip leaves no wash on the text. Its query is kept for find next and previous,
            // whose match the selection shows.
            const code_find_t &find = frame->view->find;
            const _code_find_walk_t &walk = *frame->state->find_walk;
            if (find.open && walk.matches.length && find.query[0])
            {
                int32_t current = _code_find_current(*frame->document, *frame->view, walk);
                for (uint32_t match = _first_match_reaching(walk.matches, begin); match < walk.matches.length && walk.matches.data[match].begin < end; match++)
                {
                    const _code_match_t &range = walk.matches.data[match];
                    color_t color = (int32_t)match == current ? tokens.editor.find_current : tokens.editor.find_match;
                    uint32_t from = _drawn(range.begin > begin ? range.begin - begin : 0, preedit_at, preedit_length);
                    uint32_t to = _drawn(minimum(range.end - begin, drawn_length), preedit_at, preedit_length);
                    grounds_whole = list_push(&grounds, _code_ground_t{from, to, solid(color), _code_ground_kind_t::band, false}) != nullptr && grounds_whole;
                }
            }
            // The pair around the caret: a box round each of its two characters.
            if (frame->bracket_found)
            {
                paint_t outline = solid(tokens.editor.bracket_match.a > 0.0f ? tokens.editor.bracket_match : tokens.surface_active);
                for (uint32_t side = 0; side < 2; side++)
                {
                    uint32_t at = side ? frame->bracket_close : frame->bracket_open;
                    if (at >= begin && at < end)
                    {
                        uint32_t local = _drawn(at - begin, preedit_at, preedit_length);
                        grounds_whole = list_push(&grounds, _code_ground_t{local, local + 1, outline, _code_ground_kind_t::box, false}) != nullptr && grounds_whole;
                    }
                }
            }
            if (grounds_whole)
            {
                _draw_grounds(buffer, paragraph, grounds, width, height, scale);
            }
            else
            {
                set_error("ui: the room for a row's grounds was refused: they are not drawn this frame");
            }
            list_free(&grounds);

            string_t text = {};
            if (frame->options.indent_guides || frame->whitespace)
            {
                // The row's own bytes, for the two decorations that are about the characters
                // rather than about the glyphs: the cache's paragraph does not carry them.
                text = pyco::text::buffer_text(editor.buffer, begin, row.text_end, _code_scratch());
                if (frame->options.indent_guides && !row.row)
                {
                    _draw_indent_guides(frame, buffer, line, height); // the line's indentation, at its start
                }
            }

            text_run_t *runs = nullptr;
            if (!styles_whole)
            {
                set_error("ui: the room for a row's range styles was refused: their lines are not drawn this frame");
            }
            uint32_t run_count = _line_runs(frame, row, begin, end, preedit_at, preedit_length, drawn_length, line_styles.data, styles_whole ? line_styles.length : 0, &runs);
            list_free(&line_styles);
            add_text(buffer, paragraph, {0.0f, 0.0f}, frame->text_paint, runs, run_count);

            if (frame->whitespace && text.length)
            {
                _draw_whitespace(frame, buffer, paragraph, text);
            }
            // **Where the color stops**: a hairline at the token bound's byte, on the
            // row it falls in - once a line, quiet, the hover over what follows saying why.
            uint32_t stops = 0;
            if (_code_color_stops(*frame->document, line, &stops) && stops >= begin && stops < row.text_end)
            {
                rectangle_t at = pyco::text::caret_rectangle(paragraph, _drawn(stops - begin, preedit_at, preedit_length));
                color_t muted = tokens.text_muted;
                muted.a *= 0.5f;
                _fill(buffer, {at.x / scale, 0.0f, 1.0f / scale, height}, muted);
            }
            if (frame->folding && row.last && code_folded(frame->document, frame->view, line))
            {
                // What says the lines are hidden rather than gone. Without it a folded block is a
                // line that opens something and a line that carries on afterwards, with nothing
                // between them to explain the gap - which is exactly what it looks like. A double
                // click on it opens the block again, and that press asks `_code_fold_mark` for the
                // same rectangle this draws.
                pyco::text::paragraph_t mark = {};
                rectangle_t plate_box = _code_fold_mark(frame, paragraph, height, &mark);
                style_t plate = {};
                plate.fill = solid(_fade(tokens.text_muted, 0.16f));
                plate.corner_radius = corners(2.0f);
                add_rect(buffer, plate_box, plate);
                add_text(buffer, mark, {plate_box.x + (plate_box.width - mark.size.x / scale) * 0.5f, 0.0f}, solid(tokens.text_muted));
            }
            if (preedit_length)
            {
                _draw_text_bands(buffer, paragraph, preedit_at, preedit_at + preedit_length, 0.0f, scale, tokens.text_muted, true);
            }
            // Others' carets, **steady**: drawn whatever has the keyboard and whatever the time, so asking
            // for no frame - they move when the text or their sets do, which already asks for one.
            for (uint32_t remote = 0; remote < frame->options.remote_caret_count; remote++)
            {
                const code_remote_caret_t &other = frame->options.remote_carets[remote];
                if (!_code_remote_drawn(*frame, other))
                {
                    continue;
                }
                for (uint32_t index = 0; index < pyco::text::editor_caret_count(editor, other.set); index++)
                {
                    uint32_t head = pyco::text::editor_caret(editor, other.set, index).head;
                    if (!_code_row_holds(row, head, frame->line_count))
                    {
                        continue;
                    }
                    rectangle_t position = pyco::text::caret_rectangle(paragraph, minimum(_drawn(head - begin, preedit_at, preedit_length), drawn_length));
                    add_rect(buffer, {position.x / scale, position.y / scale, CARET_WIDTH, position.height / scale}, {.fill = other.paint});
                }
            }
            if (frame->drop_shown)
            {
                // A text drag is held over the view: where its text would go is the one caret
                // drawn, steady, whether or not the view has the keyboard - and none of the
                // view's own, which would be other places nothing is about to land. Steady, it
                // asks for no frame.
                uint32_t at = minimum(frame->drop_offset, pyco::text::buffer_length(editor.buffer));
                if (_code_row_holds(row, at, frame->line_count))
                {
                    uint32_t local = at - begin;
                    if (preedit_length && local > preedit_at)
                    {
                        local += preedit_length;
                    }
                    rectangle_t position = pyco::text::caret_rectangle(paragraph, minimum(local, drawn_length));
                    style_t bar = {};
                    bar.fill = frame->text_paint;
                    add_rect(buffer, {position.x / scale, position.y / scale, CARET_WIDTH, position.height / scale}, bar);
                }
                return;
            }
            if (frame->read_only || !frame->focused)
            {
                return;
            }
            // Whether the carets show is asked at the first one on this row, so a view whose
            // carets are all scrolled out of it asks for no flip it would not draw.
            bool asked = false;
            for (uint32_t index = 0; index < pyco::text::editor_caret_count(editor, carets); index++)
            {
                pyco::text::caret_t caret = pyco::text::editor_caret(editor, carets, index);
                uint32_t head = caret.head;
                // The row is asked of where the caret is in the buffer - inside a preedit, where the
                // preedit is - and the place inside the preedit added after.
                uint32_t inside = 0;
                if (composition.active && index == 0 && composition.text.length)
                {
                    head = composition.offset;
                    inside = minimum(composition.caret, composition.text.length);
                }
                if (!_code_row_holds(row, head, frame->line_count))
                {
                    continue;
                }
                if (!asked)
                {
                    asked = true;
                    if (!_caret_drawn(builder, frame->state->blink_at, frame->options.source))
                    {
                        return;
                    }
                }
                uint32_t local = head - begin;
                if (preedit_length && local > preedit_at)
                {
                    local += preedit_length;
                }
                local += inside;
                rectangle_t position = pyco::text::caret_rectangle(paragraph, minimum(local, drawn_length));
                style_t bar = {};
                bar.fill = frame->text_paint;
                add_rect(buffer, {position.x / scale, position.y / scale, CARET_WIDTH, position.height / scale}, bar);
            }
        }

        // The plate the ellipsis of a folded line sits on, half a digit past the end of the line's
        // text and a digit wider than the glyph. Asked by the row that draws it and by the press
        // that opens the block again, so the two cannot drift apart; `glyph` hands the laid-out
        // mark back to the drawing rather than making it lay the same character out twice.
        rectangle_t _code_fold_mark(_code_frame_t *frame, const pyco::text::paragraph_t &paragraph, float32_t height, pyco::text::paragraph_t *glyph)
        {
            pyco::text::layout_options_t layout = {};
            pyco::text::paragraph_t mark = pyco::text::layout(frame->text, frame->style, string("\xe2\x80\xa6"), layout, _code_scratch()); // U+2026
            if (glyph)
            {
                *glyph = mark;
            }
            float32_t digit = frame->digit_pixels / frame->scale;
            float32_t left = paragraph.size.x / frame->scale + digit * 0.5f;
            return {left, 1.0f, mark.size.x / frame->scale + digit, height - 2.0f};
        }

        // The kind's own color, so an app that declares a breakpoint without a paint gets the
        // one every editor draws it in rather than nothing at all.
        static color_t _marker_color(const theme_t &tokens, code_marker_kind_t kind)
        {
            switch (kind)
            {
            case code_marker_kind_t::breakpoint:
            case code_marker_kind_t::error:
                return tokens.error;
            case code_marker_kind_t::warning:
                return tokens.warning;
            case code_marker_kind_t::bookmark:
            case code_marker_kind_t::information:
                return tokens.accent;
            default:
                return tokens.text_muted;
            }
        }

        // One line's change mark: a bar down the lane for a line that is there, and a wedge at
        // its top edge for lines that are **not** - a removal has no line of its own to color,
        // and a bar would claim the line below it was the thing that went.
        static void _draw_change(render_buffer_t buffer, const _code_change_place_t &change, rectangle_t area, const theme_t &tokens)
        {
            paint_t paint = _code_change_paint(tokens, change);
            if (paint.kind == paint_kind_t::unset)
            {
                return;
            }
            if (change.kind == code_change_t::removed)
            {
                // A wedge pointing into the text at the line's top edge, drawn into the lane and
                // half a wedge tall either side of it - what is gone sits *between* two lines.
                float32_t size = area.width * 1.7f;
                shapes::path_t wedge = {};
                shapes::path_init(&wedge, _code_scratch());
                shapes::move_to(&wedge, {area.x, area.y - size * 0.6f});
                shapes::line_to(&wedge, {area.x + size, area.y});
                shapes::line_to(&wedge, {area.x, area.y + size * 0.6f});
                shapes::close(&wedge);
                add_path(buffer, wedge, paint);
                shapes::path_free(&wedge);
                return;
            }
            style_t bar = {};
            bar.fill = paint;
            bar.corner_radius = corners(area.width * 0.5f);
            add_rect(buffer, area, bar);
        }

        // A lane's words laid out in the **view's** face and truncated to the lane - so an app writing a blame column hands
        // over a string and nothing else. A line's own, in its row, and a run's standing at the lane's top (sticky) alike.
        void _code_draw_lane_text(_code_frame_t *frame, render_buffer_t buffer, const code_gutter_lane_t &lane, const char *text, rectangle_t area, bool underline)
        {
            if (!text || !text[0])
            {
                return;
            }
            // The text sits inside the lane, never hard against either edge - the gutter's own
            // numbers are inset from its edges for the same reason, and the inset is the view's
            // for the same reason the face is: an app writing a lane hands over a string and says
            // nothing about text geometry at all. Both edges, so a trailing alignment is inset
            // from the column beside it exactly as a leading one is.
            rectangle_t inside = {area.x + CODE_LANE_TEXT_PADDING, area.y, maximum(area.width - CODE_LANE_TEXT_PADDING * 2.0f, 0.0f), area.height};
            pyco::text::layout_options_t options = {};
            options.width = inside.width * frame->scale;
            options.constrained = true;                     // a lane narrower than its two paddings has no room, and no room is a width
            options.truncate = pyco::text::truncate_t::end; // a lane is a column, and a name that ran past it into the code would be worse than a short one
            pyco::text::paragraph_t paragraph = pyco::text::layout(frame->text, frame->style, string(text), options, _code_scratch());
            float32_t drawn = paragraph.size.x / frame->scale;
            float32_t alignment = clamp(lane.text_alignment, 0.0f, 1.0f);
            paint_t paint = lane.text_paint.kind != paint_kind_t::unset ? lane.text_paint : solid(frame->tokens->text_muted);
            // Under the pointer on an interactive lane, the face's own underline: its position and thickness, in the
            // paragraph's units, so it is a point of the face at any scale.
            add_text(buffer, paragraph, {inside.x + (inside.width - drawn) * alignment, inside.y}, paint, underline ? text_decoration_t::underline : text_decoration_t::none);
        }

        uint32_t _code_lane_run(const code_gutter_lane_t &lane, uint32_t line)
        {
            uint32_t first = lane.run(lane.user_data, line);
            return first <= line ? first : line; // past `line` is no run's first line: it stands alone
        }

        // What one of the app's lanes puts on this line: its own drawing, and then its words. A lane of runs has words on a
        // run's first line alone, and none there while they stand at the lane's top (`sticky`, UINT32_MAX for none).
        static void _draw_app_lane(_code_frame_t *frame, render_buffer_t buffer, uint32_t line, const code_gutter_lane_t &lane, rectangle_t area, uint32_t sticky, bool hovered)
        {
            if (lane.draw)
            {
                lane.draw(lane.user_data, buffer, line, area);
            }
            if (!lane.text || (lane.run && (line == sticky || _code_lane_run(lane, line) != line)))
            {
                return;
            }
            _code_draw_lane_text(frame, buffer, lane, lane.text(lane.user_data, line), area, hovered && lane.interactive);
        }

        // The hook of a line that goes on, where a continuation row's number would be: down from the
        // row above and across to the text, an arrowhead at its end - a stroke rather than a glyph, so
        // the gutter needs no face of its own for it.
        void _code_draw_wrap_mark(_code_frame_t *frame, render_buffer_t buffer, float32_t height)
        {
            _gutter_layout_t layout = {};
            _gutter_layout(*frame, frame->options, &layout);
            const _gutter_lane_t *numbers = _gutter_lane_of(layout, _gutter_lane_kind_t::numbers);
            if (!numbers || numbers->width <= 0.0f)
            {
                return;
            }
            float32_t size = frame->row_points * 0.3f;
            float32_t right = numbers->x + numbers->width;
            float32_t left = right - size * 2.0f;
            float32_t middle = height * 0.5f;
            float32_t head = size * 0.5f;
            vector2_t hook[] = {{left, middle - size}, {left, middle}, {right, middle}};
            vector2_t arrow[] = {{right - head, middle - head}, {right, middle}, {right - head, middle + head}};
            stroke_t stroke = {};
            stroke.width = points(1.0f);
            stroke.cap = shapes::cap_t::round;
            stroke.join = shapes::join_t::round;
            color_t color = frame->tokens->editor.line_number.a > 0.0f ? frame->tokens->editor.line_number : frame->tokens->text_muted;
            stroke.paint = solid(color);
            add_stroke(buffer, hook, PYCO_COUNT_OF(hook), stroke);
            add_stroke(buffer, arrow, PYCO_COUNT_OF(arrow), stroke);
        }

        void _code_draw_gutter(_code_frame_t *frame, render_buffer_t buffer, uint32_t line, float32_t width, float32_t height, bool fold_marker, bool folded,
                               const uint32_t *sticky)
        {
            PYCO_UNUSED(width);
            const theme_t &tokens = *frame->tokens;
            const code_editor_options_t &options = frame->options;
            _gutter_layout_t layout = {};
            _gutter_layout(*frame, options, &layout);
            for (uint32_t index = 0; index < layout.count; index++)
            {
                const _gutter_lane_t &lane = layout.lanes[index];
                rectangle_t area = {lane.x, 0.0f, lane.width, height};
                // This line's zone of this lane under the pointer, by this frame's resolve (`_gutter_report`).
                bool hovered = frame->state->gutter_hover_lane == index + 1 && frame->state->gutter_hover_line == line + 1;
                switch (lane.kind)
                {
                case _gutter_lane_kind_t::markers:
                {
                    // The provider's mark first, under whatever the app declares on the same
                    // line: one per line and it says the worst thing on it, which is what a
                    // gutter is for. A triangle for an error and a square for a warning, so the
                    // column reads without color - the two shapes every editor uses, and the
                    // only ones a dot cannot be mistaken for.
                    pyco::text::diagnostic_t worst = {};
                    if (frame->diagnostics && code_line_diagnostic(*frame->document, line, &worst))
                    {
                        color_t color = _code_severity_color(tokens, worst.severity);
                        float32_t size = frame->row_points * 0.5f;
                        float32_t left = area.x + (area.width - size) * 0.5f;
                        float32_t top = (height - size) * 0.5f;
                        if (worst.severity == pyco::text::severity_t::error)
                        {
                            vector2_t triangle[] = {{left + size * 0.5f, top}, {left + size, top + size}, {left, top + size}, {left + size * 0.5f, top}};
                            stroke_t stroke = {};
                            stroke.width = points(1.25f);
                            stroke.join = shapes::join_t::round;
                            stroke.paint = solid(color);
                            add_stroke(buffer, triangle, PYCO_COUNT_OF(triangle), stroke);
                        }
                        else
                        {
                            style_t plate = {};
                            plate.fill = solid(_fade(color, 0.85f));
                            plate.corner_radius = corners(1.0f);
                            add_rect(buffer, {left, top, size, size}, plate);
                        }
                    }
                    for (uint32_t at = 0; at < options.marker_count; at++)
                    {
                        const code_marker_t &marker = options.markers[at];
                        uint32_t on = 0;
                        if (!_code_placed_line(*frame->document, marker.line, marker.anchor, &on) || on != line)
                        {
                            continue;
                        }
                        paint_t paint = marker.paint.kind != paint_kind_t::unset ? marker.paint : solid(_marker_color(tokens, marker.kind));
                        float32_t size = frame->row_points * 0.7f;
                        vector2_t position = {area.x + (area.width - size) * 0.5f, (height - size) * 0.5f};
                        if (marker.figures)
                        {
                            add_icon(buffer, *marker.figures, marker.icon, position, size, paint);
                            continue;
                        }
                        style_t dot = {};
                        dot.fill = paint;
                        dot.corner_radius = pill();
                        add_rect(buffer, {position.x, position.y, size, size}, dot);
                    }
                    break;
                }
                case _gutter_lane_kind_t::numbers:
                {
                    bool current = line == frame->caret_line;
                    color_t color = current ? (tokens.editor.line_number_active.a > 0.0f ? tokens.editor.line_number_active : tokens.text)
                                            : (tokens.editor.line_number.a > 0.0f ? tokens.editor.line_number : tokens.text_muted);
                    const char *number = format(frame->builder, "%u", line + 1);
                    pyco::text::layout_options_t text_options = {};
                    pyco::text::paragraph_t paragraph = pyco::text::layout(frame->text, frame->style, string(number), text_options, _code_scratch());
                    // A number an app acts on, under the pointer: underlined, as a link is - the face's own line.
                    bool underlined = options.numbers_interactive && hovered;
                    add_text(buffer, paragraph, {area.x + area.width - paragraph.size.x / frame->scale, 0.0f}, solid(color),
                             underlined ? text_decoration_t::underline : text_decoration_t::none);
                    break;
                }
                case _gutter_lane_kind_t::change:
                {
                    // The line's change, by a search of each listed source for this one line: the first
                    // that covers it wins.
                    _code_change_place_t change = {};
                    if (_code_change_on(*frame->document, options.change_sources, options.change_source_count, line, &change))
                    {
                        _draw_change(buffer, change, area, tokens);
                    }
                    break;
                }
                case _gutter_lane_kind_t::folds:
                {
                    if (!fold_marker)
                    {
                        break;
                    }
                    // The chevron: down when the block is open, right when it is folded - the two
                    // shapes every editor draws, as three points of a stroke rather than an icon,
                    // so the gutter needs no icon set of its own.
                    color_t color = tokens.text_muted;
                    float32_t size = frame->row_points * 0.22f;
                    float32_t centre_x = area.x + area.width * 0.5f;
                    float32_t centre_y = height * 0.5f;
                    vector2_t open[] = {{centre_x - size, centre_y - size * 0.6f}, {centre_x, centre_y + size * 0.6f}, {centre_x + size, centre_y - size * 0.6f}};
                    vector2_t shut[] = {{centre_x - size * 0.6f, centre_y - size}, {centre_x + size * 0.6f, centre_y}, {centre_x - size * 0.6f, centre_y + size}};
                    stroke_t stroke = {};
                    stroke.width = points(1.25f);
                    stroke.cap = shapes::cap_t::round;
                    stroke.join = shapes::join_t::round;
                    stroke.paint = solid(color);
                    add_stroke(buffer, folded ? shut : open, 3, stroke);
                    break;
                }
                case _gutter_lane_kind_t::app:
                    _draw_app_lane(frame, buffer, line, options.lanes[lane.index], area, sticky ? sticky[index] : UINT32_MAX, hovered);
                    break;
                }
            }
        }
    } // namespace ui
} // namespace pyco
