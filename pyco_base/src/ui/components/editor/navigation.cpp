// navigation.cpp - go to line, the navigation stack and bracket matching.
//
// Three things that are all about *where the caret is*. The stack is the view's, since
// a history of places is where a person has been, and its entries are marks the view owns, which
// every edit moves, so a jump whose target has been edited away is skipped rather than landing
// somewhere else. The
// bracket walk goes over the highlighter's tokens - a brace inside a string is not a brace - and
// is bounded each way, because the one thing a bracket can be is very far off.

#include "internal.h"

namespace pyco
{
    namespace ui
    {
        // ---- the navigation stack (the view's) ----------------------------------------------

        // A place in the stack: an anchor mark the view owns, watching the byte it sits on - so it is
        // removed with its text, and goes with the view.
        static pyco::text::mark_t _navigation_mark(code_document_t *document, code_view_t *view, uint32_t offset)
        {
            uint32_t length = pyco::text::buffer_length(document->editor.buffer);
            uint32_t at = minimum(offset, length);
            pyco::text::mark_description_t description = {};
            description.kind = pyco::text::mark_kind_t::anchor;
            description.offset = at;
            description.begin = at;
            description.end = minimum(at + 1, length);
            description.owner = view->carets;
            return pyco::text::add_mark(&document->editor, description);
        }

        void push_code_navigation(code_document_t *document, code_view_t *view, uint32_t offset)
        {
            if (!document || !view || !attach_code_view(document, view))
            {
                return;
            }
            if (!view->navigation.allocator)
            {
                list_init(&view->navigation, _code_state(*document)->allocator, 8); // attached above, which made it
            }
            // **The entry's room and its mark first**: the list's room for what stays plus this one, and the
            // mark, had before the forward entries go - refused, said, the stack as it was and no mark left behind.
            uint32_t staying = minimum(view->navigation.length, view->navigation_index);
            if (!list_reserve(&view->navigation, staying + 1))
            {
                set_error("ui: code_editor: the room for a navigation entry was refused: the stack is left as it was");
                return;
            }
            pyco::text::mark_t mark = _navigation_mark(document, view, offset);
            if (!mark.generation)
            {
                set_error("ui: code_editor: the room for a navigation entry's mark was refused: the stack is left as it was");
                return;
            }
            // Everything ahead of where the person stands goes, exactly as a browser's forward
            // list does when they follow a new link from halfway back.
            while (view->navigation.length > view->navigation_index)
            {
                pyco::text::remove_mark(&document->editor, *list_last(&view->navigation));
                list_pop(&view->navigation);
            }
            if (view->navigation.length && view->navigation.length >= NAVIGATION_ENTRIES)
            {
                pyco::text::remove_mark(&document->editor, view->navigation.data[0]);
                list_remove_ordered(&view->navigation, 0);
            }
            list_push_reserved(&view->navigation) = mark; // into the room had above
            view->navigation_index = view->navigation.length;
        }

        // The next entry either way whose anchor still names a position, with the view's caret
        // moved onto it. Going back from somewhere the stack does not name records that place
        // first, so forward comes back to it.
        static bool _navigate(code_document_t *document, code_view_t *view, bool back)
        {
            if (!document || !view)
            {
                return false;
            }
            if (!view->navigation.length || !pyco::text::carets_attached(document->editor, view->carets))
            {
                return false;
            }
            uint32_t head = pyco::text::editor_caret(document->editor, view->carets, 0).head;
            if (back && view->navigation_index == view->navigation.length)
            {
                list_push(&view->navigation, _navigation_mark(document, view, head));
            }
            uint32_t index = view->navigation_index;
            uint32_t offset = 0;
            while (back ? index > 0 : index + 1 < view->navigation.length)
            {
                index = back ? index - 1 : index + 1;
                if (pyco::text::mark_where(document->editor, view->navigation.data[index], &offset) && offset != head)
                {
                    view->navigation_index = index;
                    pyco::text::editor_set_selection(&document->editor, view->carets, offset, offset);
                    return true;
                }
            }
            return false; // every entry that way is gone, or is where the caret already is
        }

        bool code_navigate_back(code_document_t *document, code_view_t *view) { return _navigate(document, view, true); }

        bool code_navigate_forward(code_document_t *document, code_view_t *view) { return _navigate(document, view, false); }

        // ---- brackets --------------------------------------------------------------------------

        static int32_t _bracket_index(string_t brackets, char character, bool *opening)
        {
            for (uint32_t index = 0; index + 1 < brackets.length; index += 2)
            {
                if (brackets.data[index] == character)
                {
                    *opening = true;
                    return (int32_t)(index / 2);
                }
                if (brackets.data[index + 1] == character)
                {
                    *opening = false;
                    return (int32_t)(index / 2);
                }
            }
            return -1;
        }

        // One line's bracket tokens for the walk, in the frame's scratch: the lexer's where the
        // language has one, else the provider's syntax layer (`_code_bracket_tokens`). Never drives
        // the highlighter - a line it has not reached answers false, and the next frame asks again.
        static bool _bracket_line(_code_frame_t *frame, uint32_t line, const pyco::text::token_t **tokens, uint32_t *count)
        {
            *tokens = nullptr;
            *count = 0;
            if (line >= frame->line_count)
            {
                return false;
            }
            return _code_bracket_tokens(frame->document, line, tokens, count, false); // the document's scratch, valid until the walk asks the next line
        }

        // Whether the byte at `offset` is a bracket the language matches *and* the tokeniser calls
        // one - which is what keeps a brace inside a string or a comment out of it. A line the
        // highlighter has not reached yet answers false, and the next frame asks again.
        static bool _bracket_at(_code_frame_t *frame, uint32_t offset, char *character)
        {
            const pyco::text::buffer_t &buffer = frame->document->editor.buffer;
            if (offset >= pyco::text::buffer_length(buffer))
            {
                return false;
            }
            char byte = pyco::text::buffer_at(buffer, offset);
            bool opening = false;
            if (_bracket_index(_code_brackets_of(*frame->document), byte, &opening) < 0)
            {
                return false;
            }
            uint32_t line = pyco::text::buffer_line_of(buffer, offset);
            uint32_t begin = pyco::text::buffer_line_offset(buffer, line);
            const pyco::text::token_t *tokens = nullptr;
            uint32_t count = 0;
            if (!_bracket_line(frame, line, &tokens, &count))
            {
                return false;
            }
            // A bracket is a byte inside a token of kind `bracket` - the rule `_partner` counts by,
            // so a walk never starts at a byte it would not count. Inside a string, a comment or a
            // span a syntax layer gave nothing, it is not one.
            uint32_t local = offset - begin;
            for (uint32_t index = 0; index < count; index++)
            {
                if (local >= tokens[index].byte_begin && local < tokens[index].byte_end)
                {
                    if (tokens[index].kind != pyco::text::token_kind_t::bracket)
                    {
                        return false;
                    }
                    *character = byte;
                    return true;
                }
            }
            return false;
        }

        // The partner of the bracket at `from`, walked over the tokens of the lines either way and
        // bounded by ui::BRACKET_MATCH_LINES. Depth counts only the pair's own two characters, so
        // a `)` inside a `{}` block is not counted against the brace.
        static bool _partner(_code_frame_t *frame, uint32_t from, char character, uint32_t *partner)
        {
            const pyco::text::buffer_t &buffer = frame->document->editor.buffer;
            string_t brackets = _code_brackets_of(*frame->document);
            bool opening = false;
            int32_t pair = _bracket_index(brackets, character, &opening);
            if (pair < 0)
            {
                return false;
            }
            char open_character = brackets.data[pair * 2];
            char close_character = brackets.data[pair * 2 + 1];
            uint32_t line = pyco::text::buffer_line_of(buffer, from);
            uint32_t lines = pyco::text::buffer_line_count(buffer);
            uint32_t last = opening ? minimum(lines - 1, line + BRACKET_MATCH_LINES) : line - minimum(line, BRACKET_MATCH_LINES);
            int32_t depth = 0;
            for (uint32_t at = line;; at = opening ? at + 1 : at - 1)
            {
                uint32_t begin = pyco::text::buffer_line_offset(buffer, at);
                uint32_t end = at + 1 < lines ? pyco::text::buffer_line_offset(buffer, at + 1) : pyco::text::buffer_length(buffer);
                const pyco::text::token_t *tokens = nullptr;
                uint32_t count = 0;
                if (!_bracket_line(frame, at, &tokens, &count))
                {
                    return false; // the chain has not reached this line: ask again next frame
                }
                for (uint32_t index = 0; index < count; index++)
                {
                    const pyco::text::token_t &token = tokens[opening ? index : count - 1 - index];
                    if (token.kind != pyco::text::token_kind_t::bracket)
                    {
                        continue;
                    }
                    for (uint32_t byte = 0; byte < token.byte_end - token.byte_begin; byte++)
                    {
                        uint32_t local = opening ? token.byte_begin + byte : token.byte_end - 1 - byte;
                        uint32_t offset = begin + local;
                        if (offset >= end || (opening ? offset < from : offset > from))
                        {
                            continue;
                        }
                        char byte_character = pyco::text::buffer_at(buffer, offset);
                        depth += byte_character == open_character ? 1 : (byte_character == close_character ? -1 : 0);
                        if (depth == 0 && offset != from)
                        {
                            *partner = offset;
                            return true;
                        }
                    }
                }
                if (at == last)
                {
                    return false;
                }
            }
        }

        bool _code_brackets(_code_frame_t *frame, uint32_t *open_offset, uint32_t *close_offset)
        {
            const pyco::text::editor_t &editor = frame->document->editor;
            pyco::text::caret_set_t carets = frame->view->carets;
            uint32_t head = pyco::text::editor_caret(editor, carets, 0).head;
            char character = 0;
            uint32_t at = head;
            // The one *before* the caret first: a caret between two brackets belongs to the one it
            // has just passed, which is what every editor does after typing a closer.
            if (!(head && _bracket_at(frame, head - 1, &character) && (at = head - 1, true)) && !_bracket_at(frame, head, &character))
            {
                return false;
            }
            uint32_t partner = 0;
            if (!_partner(frame, at, character, &partner))
            {
                return false;
            }
            *open_offset = minimum(at, partner);
            *close_offset = maximum(at, partner);
            return true;
        }

        // ---- go to line -------------------------------------------------------------------------

        void _code_go_to_popup(_code_frame_t *frame)
        {
            builder_t builder = frame->builder;
            code_find_t *find = &frame->view->find;
            uint32_t lines = frame->line_count;
            if (find->go_to_open)
            {
                open_popup(builder, "goto");
                find->go_to_open = false;
                find->_go_to_focus = true;
                find->go_to_line = pyco::text::buffer_line_of(frame->document->editor.buffer, pyco::text::editor_caret(frame->document->editor, frame->view->carets, 0).head) + 1;
            }
            if (!begin_popup(builder, "goto", popup_kind_t::panel))
            {
                return;
            }
            begin_box(builder, {.id = "row", .direction = direction_t::row, .gap = points(6.0f), .padding = edges(8.0f, 6.0f), .align_y = alignment_t::center});
            text_muted(builder, format(builder, "Go to line (1 - %u)", lines));
            int32_t line = (int32_t)find->go_to_line;
            uint64_t value_id = child_id(id(builder, "##line"), "value");
            field_event_t typed = number_field(builder, "##line", &line, {.minimum = 1.0, .maximum = (float64_t)lines, .step = 1.0, .width = 90.0f});
            find->go_to_line = (uint32_t)clamp(line, 1, (int32_t)lines);
            if (find->_go_to_focus)
            {
                focus(builder, value_id); // the popup's own field takes the keyboard and keeps it
                find->_go_to_focus = false;
            }
            if (typed.committed)
            {
                uint32_t offset = pyco::text::buffer_line_offset(frame->document->editor.buffer, find->go_to_line - 1);
                uint32_t from = pyco::text::editor_caret(frame->document->editor, frame->view->carets, 0).head;
                push_code_navigation(frame->document, frame->view, from);
                pyco::text::editor_set_selection(&frame->document->editor, frame->view->carets, offset, offset);
                _code_jumped(frame, from, offset);
                close_popup(builder);
                focus(builder, frame->id);
            }
            if (typed.cancelled)
            {
                close_popup(builder);
                focus(builder, frame->id);
            }
            end_box(builder);
            end_popup(builder);
        }
    } // namespace ui
} // namespace pyco
