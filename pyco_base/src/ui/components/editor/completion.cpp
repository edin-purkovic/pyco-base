// completion.cpp - the code editor's completion popup.
//
// The list is a floating layer that **leaves the keyboard in the view**, which is the combo
// field's rule and for the same reason: the thing being typed into is the editor, and a row that
// took focus would take it away. So the rows are not tab stops, the arrows are read off the
// view's own keys before the text keymap sees them, and the popup is driven entirely from
// outside itself.
//
// Where the items come from is two places and one order. The provider answers for the caret; the
// language may also ask for the identifiers already in the file, from a window of lines around
// the caret rather than from the document - a name declared three lines up is what a person is
// most often completing, and the other end of a million-line file has nothing to do with it.
// Both are then scored by the same fuzzy scorer the combo field's matcher agrees with, so
// "does it match" and "how well" are one question asked twice.

#include "internal.h"
#include <stdio.h>  // snprintf
#include <string.h> // memcpy, memchr, strchr

namespace pyco
{
    namespace ui
    {
        constexpr float32_t COMPLETION_KIND_SIZE = 8.0f;   // points: the colored square that says what a row is
        constexpr float32_t COMPLETION_ROW_PADDING = 8.0f; // points either side of a row
        constexpr float32_t COMPLETION_GAP = 8.0f;         // between the square, the label and the detail
        constexpr float32_t COMPLETION_MINIMUM = 160.0f;   // points: a list narrower than this reads as a fragment
        constexpr uint32_t COMPLETION_MATCH_SPANS = 32;    // matched runs lit per row; past it the rest is drawn plain
        constexpr const char *COMPLETION_LAYER = "completion";

        // What one row is, once it has been scored. The strings point into the frame's temporary
        // arena - the provider's answer was written there and the document's words are copied
        // there - so the whole list dies with the frame, which is the only lifetime it needs.
        struct _completion_item_t
        {
            string_t label, detail, insert;
            pyco::text::completion_kind_t kind;
            int32_t score;
            int32_t bias;
            text::match_span_t matched[COMPLETION_MATCH_SPANS];
            uint32_t matched_count;
            // B7: what a provider's item carries beyond its label (text::completion_t), checked at intake.
            string_t filter, sort, commit, documentation;
            bool has_edit;
            pyco::text::replacement_t edit;
            bool edit_placed;              // `edit` placed now and holding the caret on its line: [edit_begin, edit_end)
            uint32_t edit_begin, edit_end; // ... in the text as it is now
            uint64_t version;              // the version `edit` is in
            const pyco::text::replacement_t *additional;
            uint32_t additional_count;
            uint64_t additional_version; // the version `additional` is in: the item's, or its late answer's
            uint64_t resolve_key;
        };

        // The kind's color is the color that kind of token is *drawn* in, so the list and the
        // code agree without a second vocabulary and without an icon set. A kind the theme does
        // not distinguish is muted, which is what a plain word from the document is.
        static color_t _kind_color(const theme_t &tokens, pyco::text::completion_kind_t kind)
        {
            switch (kind)
            {
            case pyco::text::completion_kind_t::keyword:
                return tokens.syntax.keyword;
            case pyco::text::completion_kind_t::type:
                return tokens.syntax.type;
            case pyco::text::completion_kind_t::function:
            case pyco::text::completion_kind_t::method:
                return tokens.syntax.function;
            case pyco::text::completion_kind_t::variable:
                return tokens.syntax.variable;
            case pyco::text::completion_kind_t::field:
                return tokens.syntax.field;
            case pyco::text::completion_kind_t::constant:
                return tokens.syntax.constant;
            case pyco::text::completion_kind_t::module:
            case pyco::text::completion_kind_t::file:
                return tokens.syntax.preprocessor;
            default:
                return tokens.text_muted;
            }
        }

        static bool _identifier_byte(char character)
        {
            return (character >= 'a' && character <= 'z') || (character >= 'A' && character <= 'Z') || (character >= '0' && character <= '9') || character == '_';
        }

        // The identifier the caret is at the end of, as a byte range of the buffer. `word_at`
        // answers for a *byte*, and the caret sits between two of them - so the run that ends at
        // the caret is the one being typed, which is exactly the case `word_at` is written for.
        // A caret standing on whitespace or on punctuation has no prefix and an empty range.
        bool _code_completion_prefix(const code_document_t &document, uint32_t caret, uint32_t *begin, uint32_t *end)
        {
            // Read in place, backward a window at a time from the caret: the name being typed, never
            // a copy of the line it is on.
            const pyco::text::buffer_t &buffer = document.editor.buffer;
            uint32_t line = pyco::text::buffer_line_of(buffer, caret);
            uint32_t line_begin = pyco::text::buffer_line_offset(buffer, line);
            uint32_t line_end = line + 1 < pyco::text::buffer_line_count(buffer) ? pyco::text::buffer_line_offset(buffer, line + 1) : pyco::text::buffer_length(buffer);
            if (line_end > line_begin && pyco::text::buffer_at(buffer, line_end - 1) == '\n') // without its ending, as buffer_line takes it
            {
                line_end--;
            }
            if (line_end > line_begin && pyco::text::buffer_at(buffer, line_end - 1) == '\r')
            {
                line_end--;
            }
            if (caret <= line_begin || caret > line_end || !_identifier_byte(pyco::text::buffer_at(buffer, caret - 1)))
            {
                *begin = caret;
                *end = caret;
                return false;
            }
            char window[256];
            uint32_t from = caret;
            while (from > line_begin)
            {
                uint32_t take = minimum((uint32_t)sizeof(window), from - line_begin);
                pyco::text::buffer_read(buffer, from - take, from, window, (uint32_t)sizeof(window));
                uint32_t index = take;
                while (index && _identifier_byte(window[index - 1]))
                {
                    index--;
                }
                from -= take - index;
                if (index)
                {
                    break; // stopped inside the window: the name begins here
                }
            }
            *begin = from;
            *end = caret;
            return true;
        }

        // ---- the items ---------------------------------------------------------------------

        static bool _already_listed(const _completion_item_t *items, uint32_t count, string_t label)
        {
            for (uint32_t index = 0; index < count; index++)
            {
                if (items[index].label.length == label.length && memcmp(items[index].label.data, label.data, label.length) == 0)
                {
                    return true;
                }
            }
            return false;
        }

        // The identifiers of the lines around the caret. Bounded by ui::COMPLETION_WORD_LINES
        // either way, and by COMPLETION_WORD_BYTES - a line of megabytes around the
        // caret is read no further - which is what makes this the viewport's cost rather than the
        // document's; a word the bytes' edge cuts is not offered, since it is a piece of one. The
        // word being typed is skipped, since completing a word with itself is nothing.
        // False when the window's bytes were refused (said where): a list without them is not the list.
        static bool _document_words(_code_frame_t *frame, string_t prefix, uint32_t prefix_begin, uint32_t prefix_end, _completion_item_t *items, uint32_t capacity,
                                    uint32_t *count)
        {
            const pyco::text::buffer_t &buffer = frame->document->editor.buffer;
            uint32_t lines = pyco::text::buffer_line_count(buffer);
            uint32_t first = frame->caret_line > COMPLETION_WORD_LINES ? frame->caret_line - COMPLETION_WORD_LINES : 0;
            uint32_t last = minimum(lines, frame->caret_line + COMPLETION_WORD_LINES + 1);
            uint32_t window_begin = maximum(pyco::text::buffer_line_offset(buffer, first), prefix_end > COMPLETION_WORD_BYTES ? prefix_end - COMPLETION_WORD_BYTES : 0u);
            uint32_t window_end = minimum(last < lines ? pyco::text::buffer_line_offset(buffer, last) : pyco::text::buffer_length(buffer), prefix_end + COMPLETION_WORD_BYTES);
            if (window_end <= window_begin)
            {
                return true;
            }
            string_t text = pyco::text::buffer_text(buffer, window_begin, window_end, _code_scratch()); // line endings are no word's bytes: one span reads as the lines do
            if (!text.data)
            {
                return false;
            }
            uint32_t at = 0;
            if (window_begin > 0 && _identifier_byte(pyco::text::buffer_at(buffer, window_begin - 1)))
            {
                while (at < text.length && _identifier_byte(text.data[at]))
                {
                    at++; // the window's edge cut a word: its piece is not one
                }
            }
            uint32_t limit = text.length;
            if (window_end < pyco::text::buffer_length(buffer) && _identifier_byte(pyco::text::buffer_at(buffer, window_end)))
            {
                while (limit > at && _identifier_byte(text.data[limit - 1]))
                {
                    limit--; // ... and at its far edge
                }
            }
            while (at < limit && *count < capacity)
            {
                if (!_identifier_byte(text.data[at]) || (text.data[at] >= '0' && text.data[at] <= '9'))
                {
                    at++; // a word that starts with a digit is a number, not a name
                    continue;
                }
                uint32_t end = at;
                while (end < limit && _identifier_byte(text.data[end]))
                {
                    end++;
                }
                string_t word = {text.data + at, end - at};
                // Neither the run being typed nor another copy of the word that has been typed
                // so far: an exact copy would score highest and sort first, and accepting it
                // changes nothing - a first row that does nothing is worse than no row.
                bool itself = window_begin + at == prefix_begin && window_begin + end >= prefix_end;
                bool same = word.length == prefix.length && memcmp(word.data, prefix.data, word.length) == 0;
                if (!itself && !same && word.length > 1 && !_already_listed(items, *count, word))
                {
                    _completion_item_t item = {};
                    item.label = word;
                    item.insert = word;
                    item.kind = pyco::text::completion_kind_t::text;
                    items[(*count)++] = item;
                }
                at = end;
            }
            return true;
        }

        // Two strings by their bytes, a prefix before what extends it: <0, 0 or >0.
        static int32_t _bytes_order(string_t left, string_t right)
        {
            uint32_t shared = minimum(left.length, right.length);
            int32_t order = shared ? memcmp(left.data, right.data, shared) : 0;
            if (order != 0)
            {
                return order;
            }
            return left.length < right.length ? -1 : (left.length > right.length ? 1 : 0);
        }

        // Score, drop what does not match, and order: the score first, then the provider's own
        // bias among equals, then its sort text (the label where it gave none) by bytes, then the
        // label - so a list is stable and two runs of the same query are the same list.
        static bool _before(const _completion_item_t &left, const _completion_item_t &right)
        {
            if (left.score != right.score)
            {
                return left.score > right.score;
            }
            if (left.bias != right.bias)
            {
                return left.bias > right.bias;
            }
            int32_t order = _bytes_order(left.sort.length ? left.sort : left.label, right.sort.length ? right.sort : right.label);
            if (order != 0)
            {
                return order < 0;
            }
            return _bytes_order(left.label, right.label) < 0;
        }

        // ---- a provider's item, checked (B7) -------------------------------------------------

        static bool _text_within(string_t text, uint32_t bound)
        {
            return text.length <= bound && (text.data || !text.length);
        }

        static bool _ranges_overlap(const pyco::text::replacement_t &left, const pyco::text::replacement_t &right)
        {
            if (left.begin == left.end && right.begin == right.end)
            {
                return left.begin == right.begin; // two insertions at one point: which goes first is no one's to say
            }
            return left.begin < right.end && right.begin < left.end; // an insertion inside a replaced range overlaps it too
        }

        // The edits an item makes elsewhere, each within its bounds and none overlapping another or `edit`.
        static bool _additional_within(const pyco::text::replacement_t *additional, uint32_t count, const pyco::text::replacement_t *edit)
        {
            if (count > COMPLETION_ADDITIONAL_EDITS || (count && !additional))
            {
                return false;
            }
            for (uint32_t index = 0; index < count; index++)
            {
                const pyco::text::replacement_t &one = additional[index];
                if (one.begin > one.end || !_text_within(one.text, COMPLETION_TEXT_BYTES) || (edit && _ranges_overlap(one, *edit)))
                {
                    return false;
                }
                for (uint32_t other = 0; other < index; other++)
                {
                    if (_ranges_overlap(one, additional[other]))
                    {
                        return false;
                    }
                }
            }
            return true;
        }

        // An item within every ceiling, or false: it is left out, never cut (text::completion_t).
        static bool _item_within(const pyco::text::completion_t &item)
        {
            if (!_text_within(item.label, COMPLETION_TEXT_BYTES) || !_text_within(item.detail, COMPLETION_TEXT_BYTES) || !_text_within(item.insert, COMPLETION_TEXT_BYTES) ||
                !_text_within(item.filter, COMPLETION_TEXT_BYTES) || !_text_within(item.sort, COMPLETION_TEXT_BYTES) ||
                !_text_within(item.documentation, COMPLETION_DOCUMENTATION_BYTES) || !_text_within(item.commit, COMPLETION_COMMIT_BYTES))
            {
                return false;
            }
            for (uint32_t index = 0; index < item.commit.length; index++)
            {
                if (item.commit.data[index] < 0x21 || item.commit.data[index] > 0x7e)
                {
                    return false; // printable ASCII: a space or a byte of a codepoint is not a key's character
                }
            }
            if (item.has_edit && (item.edit.begin > item.edit.end || !_text_within(item.edit.text, COMPLETION_TEXT_BYTES)))
            {
                return false;
            }
            return _additional_within(item.additional, item.additional_count, item.has_edit ? &item.edit : nullptr);
        }

        // The item's own edit placed now: taken where it holds the caret on the caret's line. False when, placed,
        // it spans a line break - the item is then left out (text::completion_t).
        static bool _edit_place(const code_document_t &document, _completion_item_t *item, uint32_t caret)
        {
            if (!item->has_edit)
            {
                return true;
            }
            uint32_t begin = item->edit.begin;
            uint32_t end = item->edit.end;
            if (!_code_answer_range(document, item->version, false, &begin, &end))
            {
                return true; // its version gone: `edit.text` replaces the word typed
            }
            const pyco::text::buffer_t &buffer = document.editor.buffer;
            uint32_t line = pyco::text::buffer_line_of(buffer, caret);
            if (pyco::text::buffer_line_of(buffer, begin) != pyco::text::buffer_line_of(buffer, end) || (begin <= caret && caret <= end && pyco::text::buffer_line_of(buffer, begin) != line))
            {
                return false;
            }
            item->edit_placed = begin <= caret && caret <= end;
            item->edit_begin = begin;
            item->edit_end = end;
            return true;
        }

        static uint32_t _code_completion_items(_code_frame_t *frame, string_t prefix, uint32_t prefix_begin, _completion_item_t **out, bool *refused, uint32_t *left_out)
        {
            allocator_t *scratch = _code_scratch();
            _completion_item_t *items = allocate_array<_completion_item_t>(scratch, MAXIMUM_COMPLETIONS);
            uint32_t count = 0;

            pyco::text::completion_t *answered = items ? allocate_array<pyco::text::completion_t>(scratch, MAXIMUM_COMPLETIONS) : nullptr;
            if (!answered)
            {
                set_error("ui: the room for a completion list was refused: it is not listed this frame");
                *refused = true;
                return 0;
            }
            uint64_t version = 0;
            uint32_t caret = prefix_begin + prefix.length;
            uint32_t answered_count = _code_completions_at(*frame->document, caret, prefix, answered, MAXIMUM_COMPLETIONS, scratch, &version);
            for (uint32_t index = 0; index < answered_count && count < MAXIMUM_COMPLETIONS; index++)
            {
                const pyco::text::completion_t &one = answered[index];
                if (!one.label.length)
                {
                    continue;
                }
                if (!_item_within(one))
                {
                    (*left_out)++;
                    continue;
                }
                _completion_item_t item = {};
                item.label = one.label;
                item.detail = one.detail;
                item.insert = one.insert.length ? one.insert : one.label;
                item.kind = one.kind;
                item.bias = one.sort_bias;
                item.filter = one.filter;
                item.sort = one.sort;
                item.commit = one.commit;
                item.documentation = one.documentation;
                item.has_edit = one.has_edit;
                item.edit = one.edit;
                item.version = version;
                item.additional = one.additional;
                item.additional_count = one.additional_count;
                item.additional_version = version;
                item.resolve_key = one.resolve_key;
                if (!_edit_place(*frame->document, &item, caret))
                {
                    (*left_out)++;
                    continue;
                }
                items[count++] = item;
            }
            const pyco::text::language_t *language = frame->document->language ? frame->document->language : pyco::text::language_plain();
            if (language->words_from_document)
            {
                if (!_document_words(frame, prefix, prefix_begin, prefix_begin + prefix.length, items, MAXIMUM_COMPLETIONS, &count))
                {
                    *refused = true;
                    return 0;
                }
            }

            uint32_t kept = 0;
            for (uint32_t index = 0; index < count; index++)
            {
                _completion_item_t *item = &items[index];
                bool filtered = item->filter.length != 0;
                int32_t score = text::fuzzy_score(filtered ? item->filter : item->label, prefix, 0, filtered ? nullptr : item->matched, filtered ? 0 : COMPLETION_MATCH_SPANS,
                                                  filtered ? nullptr : &item->matched_count);
                if (score == text::FUZZY_NO_MATCH)
                {
                    continue;
                }
                if (filtered && text::fuzzy_score(item->label, prefix, 0, item->matched, COMPLETION_MATCH_SPANS, &item->matched_count) == text::FUZZY_NO_MATCH)
                {
                    item->matched_count = 0; // the filter's bytes are not the label's: nothing of it is lit
                }
                item->score = score;
                items[kept++] = *item;
            }
            for (uint32_t index = 1; index < kept; index++)
            {
                _completion_item_t item = items[index];
                uint32_t slot = index;
                while (slot && _before(item, items[slot - 1]))
                {
                    items[slot] = items[slot - 1];
                    slot--;
                }
                items[slot] = item;
            }
            *out = items;
            return kept;
        }

        // ---- the popup -----------------------------------------------------------------------

        // One row, drawn rather than assembled: a colored square for the kind, the label with the
        // characters the prefix matched lit in `accent`, and the detail muted on the right. It is
        // one `add_text` with runs for the same reason a code row is - the line is one paragraph -
        // and it is drawn here rather than built out of text leaves because the matched characters
        // are byte ranges of one string and a leaf per range would break its shaping.
        static void _draw_row(_code_frame_t *frame, render_buffer_t buffer, const _completion_item_t &item, float32_t width, float32_t height, bool highlighted)
        {
            const theme_t &tokens = *frame->tokens;
            float32_t scale = frame->scale;
            if (highlighted)
            {
                style_t fill = {};
                fill.fill = solid(tokens.surface_active);
                fill.corner_radius = corners(2.0f);
                add_rect(buffer, {1.0f, 0.0f, width - 2.0f, height}, fill);
            }
            style_t square = {};
            square.fill = solid(_kind_color(tokens, item.kind));
            square.corner_radius = corners(2.0f);
            add_rect(buffer, {COMPLETION_ROW_PADDING, (height - COMPLETION_KIND_SIZE) * 0.5f, COMPLETION_KIND_SIZE, COMPLETION_KIND_SIZE}, square);

            pyco::text::layout_options_t options = {};
            allocator_t *scratch = _code_scratch();
            pyco::text::paragraph_t label = pyco::text::layout(frame->text, frame->style, item.label, options, scratch);
            text_run_t *runs = item.matched_count ? allocate_array<text_run_t>(scratch, item.matched_count) : nullptr;
            uint32_t run_count = runs ? item.matched_count : 0;
            if (item.matched_count && !runs)
            {
                set_error("ui: the room for a completion's matched letters was refused: they are not lit this frame");
            }
            for (uint32_t index = 0; index < run_count; index++)
            {
                runs[index].byte_begin = item.matched[index].begin;
                runs[index].byte_end = item.matched[index].end;
                runs[index].paint = solid(tokens.accent);
            }
            float32_t left = COMPLETION_ROW_PADDING + COMPLETION_KIND_SIZE + COMPLETION_GAP;
            float32_t baseline = (height - label.size.y / scale) * 0.5f;
            add_text(buffer, label, {left, baseline}, solid(tokens.text), runs, run_count);
            if (item.detail.length)
            {
                pyco::text::paragraph_t detail = pyco::text::layout(frame->text, frame->style, item.detail, options, scratch);
                float32_t detail_width = detail.size.x / scale;
                add_text(buffer, detail, {maximum(left + label.size.x / scale + COMPLETION_GAP, width - COMPLETION_ROW_PADDING - detail_width), baseline},
                         solid(tokens.text_muted));
            }
        }

        static float32_t _row_width(_code_frame_t *frame, const _completion_item_t &item)
        {
            float32_t label = pyco::text::measure(frame->text, frame->style, item.label).x / frame->scale;
            float32_t detail = item.detail.length ? pyco::text::measure(frame->text, frame->style, item.detail).x / frame->scale + COMPLETION_GAP : 0.0f;
            return COMPLETION_ROW_PADDING * 2.0f + COMPLETION_KIND_SIZE + COMPLETION_GAP + label + detail;
        }

        // **Accepting** (B7): the word typed - or the item's own `edit`, placed - replaced, and its additional edits
        // made, as **one proposal**: rebased at the present version and applied all or nothing as one undo step
        // (`proposal_apply`). An additional edit is taken only where nothing touched its range since its version, so
        // one that was touched drops the whole item: half an `#include` is worse than none. `proposal_apply` writes
        // through `editor_replace`, which no pair rule watches - a completion whose insertion ends in `(` must not
        // have a `)` written after it, because the person did not type one - and the caret is then put after the
        // item's text, where a person who chose it goes on typing.
        static edit_status_t _accept(_code_frame_t *frame, const _completion_item_t &item, uint32_t prefix_begin, uint32_t prefix_end)
        {
            pyco::text::editor_t *editor = &frame->document->editor;
            pyco::text::proposed_edit_t main = {};
            main.begin = item.edit_placed ? item.edit_begin : prefix_begin;
            main.end = item.edit_placed ? item.edit_end : prefix_end;
            main.text = item.has_edit ? item.edit.text : item.insert;
            pyco::text::proposal_t proposal = {};
            proposal.version = editor->buffer.version;
            list_init(&proposal.edits, _code_scratch(), 1 + item.additional_count);
            if (!list_push(&proposal.edits, main))
            {
                set_error("ui: the room for a completion's edits was refused: it is not accepted");
                return edit_status_t::refused;
            }
            int64_t shift = 0; // what the edits in front of the item's text add or take
            for (uint32_t index = 0; index < item.additional_count; index++)
            {
                pyco::text::proposed_edit_t other = {};
                other.begin = item.additional[index].begin;
                other.end = item.additional[index].end;
                other.text = item.additional[index].text;
                if (!_code_answer_range(*frame->document, item.additional_version, true, &other.begin, &other.end))
                {
                    return edit_status_t::conflicted; // touched since, or its version gone: nothing is written
                }
                if (other.end <= main.begin && !(other.begin == main.begin && main.begin == main.end))
                {
                    shift += (int64_t)other.text.length - (int64_t)(other.end - other.begin);
                }
                if (!list_push(&proposal.edits, other))
                {
                    set_error("ui: the room for a completion's edits was refused: it is not accepted");
                    return edit_status_t::refused;
                }
            }
            pyco::text::proposal_status_t status = pyco::text::proposal_rebase(editor->buffer, &proposal);
            if (status == pyco::text::proposal_status_t::refused)
            {
                return edit_status_t::refused;
            }
            if (status != pyco::text::proposal_status_t::applicable && status != pyco::text::proposal_status_t::moved)
            {
                return edit_status_t::conflicted; // two of its edits overlapping, once placed
            }
            // What is replaced is selected first, as typing over it would have it: the undo step records it as its
            // carets before, so an undo gives the word back selected - and the selection then collapses after the
            // item's text below.
            pyco::text::editor_set_selection(editor, frame->view->carets, main.begin, main.end);
            if (!pyco::text::proposal_apply(editor, frame->view->carets, proposal))
            {
                pyco::text::editor_set_selection(editor, frame->view->carets, prefix_end, prefix_end); // the caret where it was
                return edit_status_t::refused;
            }
            uint32_t after = (uint32_t)((int64_t)main.begin + shift + (int64_t)main.text.length);
            pyco::text::editor_set_selection(editor, frame->view->carets, after, after);
            return edit_status_t::applied;
        }

        // The highlighted row completed late (`language_provider_t::resolve`): what its answer says, where it is
        // within the item's ceilings, replaces the row's own; one past them is left out and counted.
        static void _resolve(_code_frame_t *frame, _completion_item_t *item, uint32_t *left_out)
        {
            pyco::text::completion_t answer = {};
            uint64_t version = 0;
            if (!item->resolve_key || !_code_resolve(*frame->document, item->resolve_key, &answer, &version, _code_scratch()))
            {
                return;
            }
            if (!_text_within(answer.detail, COMPLETION_TEXT_BYTES) || !_text_within(answer.documentation, COMPLETION_DOCUMENTATION_BYTES) ||
                !_additional_within(answer.additional, answer.additional_count, nullptr))
            {
                (*left_out)++;
                return;
            }
            if (answer.detail.length)
            {
                item->detail = answer.detail;
            }
            if (answer.documentation.length)
            {
                item->documentation = answer.documentation;
            }
            if (answer.additional_count)
            {
                item->additional = answer.additional;
                item->additional_count = answer.additional_count;
                item->additional_version = version; // checked against the item's own edit as it is applied: overlapping, nothing is
            }
        }

        bool _code_completion_commits(const _code_frame_t &frame, const char *typed)
        {
            const _code_completion_t &completion = frame.state->completion;
            return typed && typed[0] && completion.open && frame.completion_count && completion.highlight >= 0 && strchr(completion.commit, typed[0]) != nullptr;
        }

        void _code_completion_close(_code_view_state_t *state)
        {
            state->completion.open = false;
            state->completion.shown = false;
            state->completion.anchored = false;
            state->completion.highlight = -1;
            state->completion.revealed = -1;
            state->completion.typed_run = 0; // closing ends the run: the next letter alone does not bring the list straight back
            state->completion.commit[0] = 0;
        }

        // What the typed text does to the popup, read before the keys and before anything is
        // declared: a trigger character opens it, two identifier characters in a row open it, and
        // anything else that is not part of a word closes it.
        void _code_completion_typed(_code_frame_t *frame, const char *typed)
        {
            _code_completion_t *completion = &frame->state->completion;
            if (!typed || !typed[0] || frame->read_only)
            {
                return;
            }
            const pyco::text::language_t *language = frame->document->language ? frame->document->language : pyco::text::language_plain();
            // Signature help has triggers of its own - `(` and `,` in every C-shaped language -
            // and they are read here rather than in a second pass over the same characters.
            if (!frame->options.no_hover && language->signature_triggers)
            {
                for (const char *character = typed; *character; character++)
                {
                    frame->state->signature_open = frame->state->signature_open || strchr(language->signature_triggers, *character) != nullptr;
                }
            }
            if (frame->options.no_completion)
            {
                return;
            }
            const char *triggers = language->completion_triggers;
            for (const char *character = typed; *character; character++)
            {
                if (triggers && strchr(triggers, *character))
                {
                    completion->open = true;
                    completion->typed_run = 0;
                    completion->highlight = -1;
                    continue;
                }
                if (_identifier_byte(*character))
                {
                    completion->typed_run++;
                    // PycoEditor's rule, and the reason completion arrives without a chord: the
                    // second identifier character of a run opens the list. One would open it on
                    // every letter of prose; three is too late to be of use.
                    if (completion->typed_run >= 2)
                    {
                        completion->open = true;
                    }
                    continue;
                }
                completion->typed_run = 0;
                _code_completion_close(frame->state); // a space, a bracket, a comma: the word is over
            }
        }

        // The chords the popup owns while it is open, taken before the text keymap sees them -
        // which is what `reserved` means for a control inside a field, said here for a view whose
        // keys are two whole keymaps. Returns whether the key was the popup's.
        bool _code_completion_key(_code_frame_t *frame, const key_event_t &event, uint32_t count)
        {
            _code_completion_t *completion = &frame->state->completion;
            if (!completion->open)
            {
                return false;
            }
            int32_t last = count ? (int32_t)count - 1 : -1;
            if (event.key == application::key_t::escape)
            {
                _code_completion_close(frame->state); // wanted or shown: either way the person is done with it
                return true;
            }
            if (!count)
            {
                // Wanted and not shown - nothing matched the word - is not a list: the arrows are
                // the caret's, and the caret leaving the word's line ends the want.
                return false;
            }
            switch (event.key)
            {
            case application::key_t::down:
                completion->highlight = completion->highlight < last ? completion->highlight + 1 : last;
                return true;
            case application::key_t::up:
                completion->highlight = completion->highlight > 0 ? completion->highlight - 1 : (completion->highlight == 0 ? 0 : last);
                return true;
            case application::key_t::page_down:
                completion->highlight = minimum(maximum(completion->highlight, 0) + (int32_t)COMPLETION_VISIBLE_ROWS - 1, last);
                return true;
            case application::key_t::page_up:
                completion->highlight = maximum(maximum(completion->highlight, 0) - ((int32_t)COMPLETION_VISIBLE_ROWS - 1), 0);
                return true;
            case application::key_t::enter:
            case application::key_t::tab:
                // The chosen row, and a row is always chosen while there is a list to see - the
                // first one the frame it opens. A list that is wanted but has nothing to show
                // takes neither: Enter is a newline and Tab an indent there, as they would be
                // with no list at all.
                return completion->highlight >= 0 && completion->highlight <= last;
            default:
                return false;
            }
        }

        // The popup itself, declared after the view's input and before its rows: what it does to
        // the text has to be in the buffer before the line map is brought up to it.
        void _code_completion_popup(_code_frame_t *frame, bool accept)
        {
            _code_view_state_t *state = frame->state;
            _code_completion_t *completion = &state->completion;
            builder_t builder = frame->builder;
            uint64_t layer = child_id(frame->id, COMPLETION_LAYER);
            bool open_now = is_open(builder, layer);
            if (frame->options.no_completion || frame->disabled || frame->read_only || !frame->focused)
            {
                _code_completion_close(state);
            }
            if (completion->shown && !open_now)
            {
                // The core closed the layer - something else took the window, or a rule of the
                // layer's own - and a list the core has closed is not wanted any more, or it would
                // be opened again from here on the very next frame.
                _code_completion_close(state);
            }
            uint32_t prefix_begin = 0;
            uint32_t prefix_end = 0;
            uint32_t caret = pyco::text::editor_caret(frame->document->editor, frame->view->carets, 0).head;
            _code_completion_prefix(*frame->document, caret, &prefix_begin, &prefix_end);
            if (completion->open && pyco::text::editor_caret_count(frame->document->editor, frame->view->carets) > 1)
            {
                _code_completion_close(state); // one caret, one word: what would several columns of it even mean
            }
            const pyco::text::buffer_t &buffer = frame->document->editor.buffer;
            if (completion->open && !completion->anchored)
            {
                // The word the list is about, fixed here on the frame it opens: where it starts and
                // the line it is on. The list is over when the caret goes behind the one or leaves
                // the other, and that holds whether or not anything was ever shown - a list wanted
                // for a word nothing matched must not reappear on the next line with everything.
                completion->anchored = true;
                completion->prefix_begin = prefix_begin;
                completion->line = pyco::text::buffer_line_of(buffer, prefix_begin);
                // The first row is chosen the moment the list opens, as in every editor, so Tab
                // and Enter take it without a Down first - whichever door opened the list, and the
                // clamp below keeps a row chosen for as long as there are rows. A first cut left
                // it to the struct's zero, which chose the first row for the first list of a
                // session and no row for every list after a close, so Enter meant two different
                // things depending on history.
                completion->highlight = 0;
                completion->revealed = -1;
            }
            else if (completion->open && (caret < completion->prefix_begin || pyco::text::buffer_line_of(buffer, caret) != completion->line))
            {
                _code_completion_close(state);
            }
            _completion_item_t *items = nullptr;
            uint32_t count = 0;
            bool refused = false;  // the list's rooms: refused, nothing of the list changes this frame
            uint32_t left_out = 0; // items past a ceiling (B7), said once below
            if (completion->open)
            {
                string_t prefix = {};
                if (prefix_end > prefix_begin)
                {
                    prefix = pyco::text::buffer_text(frame->document->editor.buffer, prefix_begin, prefix_end, _code_scratch());
                }
                // A refused prefix offers nothing this frame: read as empty, it would offer every
                // word, and Enter would put one in place of the typed letters. Nor does
                // it move the row chosen: the list, its highlight and its count are as they were,
                // and a sheet shown stays, empty for the frame.
                refused = prefix_end > prefix_begin && !prefix.data;
                count = refused ? 0 : _code_completion_items(frame, prefix, prefix_begin, &items, &refused, &left_out);
                // Nothing to offer is nothing to show. The popup stays *wanted* rather than closed,
                // so a letter deleted brings it back without a second trigger - which is what
                // every editor does and what makes backspacing through a typo bearable. While
                // there is something to show, a row is always chosen.
                if (!refused)
                {
                    completion->highlight = count ? clamp(completion->highlight, 0, (int32_t)count - 1) : -1;
                }
                if (!refused && completion->highlight >= 0)
                {
                    _resolve(frame, &items[(uint32_t)completion->highlight], &left_out);
                }
            }
            if (left_out)
            {
                char words[160];
                snprintf(words, sizeof(words), "completion: %u item(s) past a ceiling (text::completion_t) are left out", left_out);
                diagnose(builder, diagnostic_kind_t::invalid_completion, words);
            }
            bool chosen = !refused && completion->highlight >= 0 && (uint32_t)completion->highlight < count;
            // A commit character takes the chosen row only if it is that row's: the list may have moved under it.
            string_t chosen_commit = chosen ? items[(uint32_t)completion->highlight].commit : string_t{};
            bool committed = frame->completion_commit && chosen_commit.length && memchr(chosen_commit.data, frame->completion_commit, chosen_commit.length) != nullptr;
            if (chosen && (accept || committed))
            {
                edit_status_t status = _accept(frame, items[(uint32_t)completion->highlight], prefix_begin, prefix_end);
                frame->outcome = {code_question_t::completion, status};
                if (status == edit_status_t::applied)
                {
                    _code_completion_close(state);
                    count = 0;
                }
            }
            if (!refused)
            {
                completion->count = count; // what the next frame's Enter and Tab ask, before this list exists again
                completion->commit[0] = 0; // ... and what its typed characters ask: the chosen row's commit characters
                string_t commit = count && completion->highlight >= 0 ? items[(uint32_t)completion->highlight].commit : string_t{};
                if (commit.length)
                {
                    memcpy(completion->commit, commit.data, commit.length); // within COMPLETION_COMMIT_BYTES, checked at intake
                    completion->commit[commit.length] = 0;
                }
            }
            bool wanted = completion->open && (refused ? open_now : count > 0);
            if (wanted && !open_now)
            {
                // At the caret, not at the view: a list anchored to the element would sit under
                // the whole editor. Below by default and flipped above by the core when there is
                // no room, which is the placement every completion list has.
                rectangle_t caret_box = _code_caret_local(frame);
                // A press outside the list is kept from closing it by the core, so that it reaches
                // the view: the view closes the list itself and places the caret where the press
                // landed, as every editor does, rather than the press being swallowed to dismiss
                // a layer and a second one being needed to say where the caret goes. A press
                // anywhere else moves the keyboard, and a view without it wants no list.
                open(builder, layer,
                     {.kind = layer_kind_t::popup,
                      .anchor_id = frame->id,
                      .anchor_point = {caret_box.x, caret_box.y + caret_box.height},
                      .at_point = true,
                      .placement = {.side = side_t::below, .align = alignment_t::start, .gap = 2.0f},
                      .focus = layer_focus_t::leave,
                      .keep_on_outside_press = true});
                completion->shown = true;
            }
            else if (!wanted && open_now)
            {
                close(builder, layer);
                completion->shown = false;
            }
            if (!wanted)
            {
                return;
            }
            float32_t width = COMPLETION_MINIMUM;
            for (uint32_t index = 0; index < count; index++)
            {
                width = maximum(width, _row_width(frame, items[index]));
            }
            float32_t row = frame->row_points + 4.0f;
            box_t sheet = _popup_box(builder, popup_kind_t::menu, width);
            sheet.height = fit(0.0f, row * (float32_t)COMPLETION_VISIBLE_ROWS + 2.0f);
            sheet.padding = edges(0.0f, 1.0f);
            // The anchor is refreshed every frame, because the caret moves while the list is
            // open - that is what typing into it *is* - and only the geometry may be refreshed:
            // the kind and the focus rule are what `open` recorded (the layer rule).
            rectangle_t caret_box = _code_caret_local(frame);
            floating_options_t placed = {};
            placed.anchor_id = frame->id; // the caret's point of the view: the layer rides it
            placed.anchor_point = {caret_box.x, caret_box.y + caret_box.height};
            placed.at_point = true;
            placed.placement = {.side = side_t::below, .align = alignment_t::start, .gap = 2.0f};
            if (!begin_floating(builder, layer, sheet, placed))
            {
                return;
            }
            for (uint32_t index = 0; index < count; index++)
            {
                box_t line = {};
                line.id = "row";
                line.key = (uint64_t)index + 1;
                line.width = fixed(width);
                line.height = fixed(row);
                line.overflow = overflow_t::visible;
                item_t pressed = item(builder, line, {.cursor = application::cursor_t::pointer, .no_blur = true});
                _draw_row(frame, element_render(builder, last(builder)), items[index], width, row, (int32_t)index == completion->highlight);
                if (pressed.clicked)
                {
                    edit_status_t status = _accept(frame, items[index], prefix_begin, prefix_end);
                    frame->outcome = {code_question_t::completion, status};
                    if (status == edit_status_t::applied)
                    {
                        _code_completion_close(state);
                    }
                }
                if ((int32_t)index == completion->highlight && completion->highlight != completion->revealed)
                {
                    _reveal_element(builder, layer, child_id(layer, "row", (uint64_t)index + 1));
                    completion->revealed = completion->highlight;
                }
            }
            end_floating(builder);
        }
    } // namespace ui
} // namespace pyco
