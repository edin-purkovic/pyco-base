// find.cpp - the code editor's find and replace.
//
// Find is the one thing in the editor whose work is the *document's* length rather than the
// viewport's, and the whole of this file is about that not costing a frame. A query is walked
// once, `ui::FIND_BUDGET_BYTES` at a time, so a query typed into a large file settles over a few
// frames with the count growing as it goes; after that the list is *kept* rather than rebuilt -
// the journal moves every match that an edit did not touch (`map_range`, which drops one an edit
// cut in half) and only the lines the edit wrote are searched again.
//
// The strip is the view's, not the document's: two views of one file each have their own query.

#include "internal.h"
#include <math.h>  // ceilf
#include <stdio.h> // snprintf
#include <string.h>

namespace pyco
{
    namespace ui
    {
        constexpr float32_t FIND_STRIP_GAP = 4.0f; // points between the widget's controls
        // Points: the query and replacement fields at rest, and what they shrink to in a narrow view before the widget's
        // leading end is cut. Each holds the query field's four toggles - case, word, pattern, selection - and the
        // query's own text beside them: the pattern's toggle came with 20 points of its own, so the text keeps the room
        // it had beside three.
        constexpr float32_t FIND_QUERY_WIDTH = 200.0f;
        constexpr float32_t FIND_QUERY_MINIMUM = 140.0f;
        constexpr float32_t FIND_WIDGET_MARGIN = 6.0f; // points between the widget and the view's top, and the minimap or the scrollbar beside it
        constexpr float32_t FIND_WIDGET_SHADOW_BLUR = 8.0f;
        constexpr float32_t FIND_WIDGET_SHADOW_OFFSET = 2.0f;

        // ---- the list -----------------------------------------------------------------------

        static uint64_t _find_key(const code_find_t &find)
        {
            uint64_t key = hash_text(find.query);
            key = hash_combine(key, hash_key(find.match_case ? 1u : 0u));
            key = hash_combine(key, hash_key(find.whole_word ? 2u : 0u));
            key = hash_combine(key, hash_key(find.regex ? 8u : 0u));
            return hash_combine(key, hash_key(find.in_selection ? 4u : 0u));
        }

        // ... and the walk's: the question, and the scope's range by its mark - a range taken again is another question,
        // walked from its begin, where one an edit moved is the same one.
        static uint64_t _walk_key(const code_view_t &view)
        {
            uint64_t key = _find_key(view.find);
            return view.find.in_selection ? hash_combine(key, hash_combine(hash_key(view._find_scope.index), hash_key(view._find_scope.generation))) : key;
        }

        uint64_t code_find_key(const code_find_t &find) { return _find_key(find); }

        // ---- the app's places ---------------------------------------------------------------------

        // The places the strip uses this frame: the app's, while they answer its question and find in selection is off.
        static bool _places_used(const _code_frame_t &frame)
        {
            const code_editor_options_t &options = frame.options;
            return options.find_places && options.find_place_count && !frame.view->find.in_selection && options.find_places_key == _find_key(frame.view->find);
        }

        // **The places in order, the untrusted passed over**: one past the text, one counting nothing, one not past the last
        // place taken. `last` starts at -1; each call answers the next place taken, false past the end.
        struct _place_walk_t
        {
            uint32_t index;
            int64_t last;
        };
        static bool _place_next(const _code_frame_t &frame, _place_walk_t *walk, uint32_t *taken)
        {
            const code_editor_options_t &options = frame.options;
            uint32_t length = pyco::text::buffer_length(frame.document->editor.buffer);
            while (walk->index < options.find_place_count)
            {
                const code_find_place_t &place = options.find_places[walk->index++];
                if (!place.count || place.offset > length || (int64_t)place.offset <= walk->last)
                {
                    continue;
                }
                walk->last = place.offset;
                *taken = walk->index - 1;
                return true;
            }
            return false;
        }

        // Their counts summed, all and those before `before` (a place at a match's begin is after it), each held to
        // MAXIMUM_FIND_MATCHES; `*capped` when the whole was.
        static uint64_t _places_counted(const _code_frame_t &frame, uint32_t before, uint64_t *earlier, bool *capped)
        {
            uint64_t total = 0;
            *earlier = 0;
            *capped = false;
            _place_walk_t walk = {0, -1};
            uint32_t index = 0;
            while (_place_next(frame, &walk, &index))
            {
                const code_find_place_t &place = frame.options.find_places[index];
                total += place.count;
                *earlier += place.offset < before ? place.count : 0;
                if (total >= MAXIMUM_FIND_MATCHES)
                {
                    *capped = true;
                    total = MAXIMUM_FIND_MATCHES;
                    *earlier = minimum(*earlier, total);
                    break;
                }
            }
            return total;
        }

        // The nearest place either way of a stop: forward the first at or past `at` (past it, when the stop is itself a
        // place - a match at a place's offset comes before it), backward the last before it. With none that way, the
        // first or the last of all, `*wrapped` saying so. False: no place.
        static bool _place_near(const _code_frame_t &frame, uint32_t at, bool at_place, bool forward, uint32_t *found, bool *wrapped)
        {
            _place_walk_t walk = {0, -1};
            uint32_t index = 0;
            bool any = false;
            uint32_t first = 0;
            uint32_t last = 0;
            bool that_way = false;
            uint32_t nearest = 0;
            while (_place_next(frame, &walk, &index))
            {
                uint32_t offset = frame.options.find_places[index].offset;
                first = any ? first : index;
                last = index;
                any = true;
                if (forward && !that_way && (at_place ? offset > at : offset >= at))
                {
                    that_way = true;
                    nearest = index;
                }
                if (!forward && offset < at)
                {
                    that_way = true;
                    nearest = index;
                }
            }
            *wrapped = any && !that_way;
            *found = that_way ? nearest : (forward ? first : last);
            return any;
        }

        // A step stopped at a place: said through the event, nothing moved, and remembered until the carets move.
        static void _place_reached(_code_frame_t *frame, uint32_t index, uint32_t offset, bool forward)
        {
            _code_find_widget_state_t *widget = &frame->state->find_walk->widget;
            frame->find_place = index + 1;
            frame->find_place_forward = forward;
            widget->place_reached = index + 1;
            widget->place_offset = offset;
            widget->place_placed = pyco::text::carets_placed_version(frame->document->editor, frame->view->carets);
            widget->place_key = _find_key(frame->view->find);
        }

        // Where a step measures from: the place it last stopped at, while the question and the carets are as they were
        // then - so a place the app did not show is stepped past - else the start of what is selected.
        static uint32_t _step_from(const _code_frame_t &frame, bool *at_place)
        {
            const _code_find_widget_state_t &widget = frame.state->find_walk->widget;
            const pyco::text::editor_t &editor = frame.document->editor;
            *at_place = widget.place_reached && widget.place_key == _find_key(frame.view->find) && widget.place_placed == pyco::text::carets_placed_version(editor, frame.view->carets) &&
                        _places_used(frame);
            if (*at_place)
            {
                return widget.place_offset;
            }
            pyco::text::caret_t caret = pyco::text::editor_caret(editor, frame.view->carets, 0);
            return minimum(caret.anchor, caret.head);
        }

        void _code_find_reset(_code_frame_t *frame)
        {
            _code_find_walk_t *walk = frame->state->find_walk;
            list_clear(&walk->matches);
            walk->scanned = 0;
            walk->complete = false;
            walk->overflowed = false;
            frame->view->find.replaced = 0;
            walk->searching = false; // the paused search was of the answer dropped
            if (!walk->regex_refused)
            {
                walk->notice[0] = 0; // a refused query's words stay while the query does; anything else goes with the answer
            }
        }

        // ---- the query as a regular expression ---------------------------------------------------------

        // A pattern's compile flags from the toggles - the walk's and `code_find_question`'s alike: case and whole word mean
        // with a pattern what they mean without.
        static uint32_t _code_find_flags(bool match_case, bool whole_word) { return (match_case ? 0u : pyco::text::REGEX_IGNORE_CASE) | (whole_word ? pyco::text::REGEX_WHOLE_WORD : 0u); }

        // **The query compiled**, while the toggle is on: again only when the query, case or whole word changed - each a
        // compile of at most 255 bytes, bounded by its own caps, so a keystroke compiles with no wait. Refused, null: the
        // walk finds nothing and `notice` holds the compile's words for the strip. Case and whole word are the compile's
        // flags, so the toggles mean with a pattern what they mean without.
        static const pyco::text::regex_t *_code_find_regex(_code_frame_t *frame)
        {
            const code_find_t &find = frame->view->find;
            _code_find_walk_t *walk = frame->state->find_walk;
            if (!find.regex || !find.query[0])
            {
                return nullptr;
            }
            uint64_t key = hash_combine(hash_text(find.query), hash_key((find.match_case ? 1u : 0u) | (find.whole_word ? 2u : 0u)));
            if (walk->regex_key != key)
            {
                pyco::text::regex_scratch_free(&walk->scratch);
                pyco::text::regex_scratch_free(&walk->side_scratch);
                pyco::text::regex_free(&walk->regex);
                walk->searching = false;
                walk->widget.seek_searching = false;
                walk->regex_key = key;
                walk->regex_refused = false;
                walk->notice[0] = 0;
                uint32_t flags = _code_find_flags(find.match_case, find.whole_word);
                pyco::text::regex_error_t error = {};
                allocator_t *allocator = walk->matches.allocator; // the walk's own, which outlives a frame
                if (!pyco::text::regex_compile(string(find.query), flags, allocator, &walk->regex, &error))
                {
                    walk->regex_refused = true;
                    snprintf(walk->notice, sizeof(walk->notice), "%s", error.message[0] ? error.message : "the pattern was refused");
                }
                else if (!pyco::text::regex_scratch_make(walk->regex, allocator, &walk->scratch) || !pyco::text::regex_scratch_make(walk->regex, allocator, &walk->side_scratch))
                {
                    pyco::text::regex_scratch_free(&walk->scratch);
                    pyco::text::regex_free(&walk->regex); // the room refused, said: no pattern rather than one without a scratch
                    walk->regex_refused = true;
                    snprintf(walk->notice, sizeof(walk->notice), "the room to search with this pattern was refused");
                }
            }
            return walk->regex_refused ? nullptr : &walk->regex;
        }

        // Where the next code point begins after `offset`: what a walk steps over after an empty match, never landing
        // inside a sequence's bytes.
        static uint32_t _code_next_codepoint(const pyco::text::buffer_t &buffer, uint32_t offset)
        {
            uint32_t length = pyco::text::buffer_length(buffer);
            uint32_t next = offset + 1;
            for (uint32_t step = 0; step < 3 && next < length && ((uint8_t)pyco::text::buffer_at(buffer, next) & 0xc0) == 0x80; step++)
            {
                next++;
            }
            return minimum(next, length);
        }

        int32_t _code_match_first_at(const list_t<_code_match_t> &matches, uint32_t offset)
        {
            uint32_t low = 0;
            uint32_t high = matches.length;
            while (low < high)
            {
                uint32_t middle = (low + high) / 2;
                if (matches.data[middle].begin < offset)
                {
                    low = middle + 1;
                }
                else
                {
                    high = middle;
                }
            }
            return low < matches.length ? (int32_t)low : -1;
        }

        int32_t _code_find_first_at(const _code_find_walk_t &walk, uint32_t offset) { return _code_match_first_at(walk.matches, offset); }

        int32_t _code_find_current(const code_document_t &document, const code_view_t &view, const _code_find_walk_t &walk)
        {
            const list_t<_code_match_t> &matches = walk.matches;
            pyco::text::caret_t caret = pyco::text::editor_caret(document.editor, view.carets, 0);
            uint32_t low = minimum(caret.anchor, caret.head);
            int32_t after = _code_match_first_at(matches, low + 1); // the first beginning past the selection's start
            int32_t under = after < 0 ? (int32_t)matches.length - 1 : after - 1;
            return under >= 0 && matches.data[under].begin <= low && low < matches.data[under].end ? under : -1;
        }

        int32_t _code_find_shown(const code_document_t &document, const code_view_t &view, const _code_find_walk_t &walk)
        {
            // **On no match, "?"**, as VS Code says it: the count
            // names the match the person is on and no other, so a caret moved off every match reads
            // "? of 27" until it is on one. The other choice was the next match after the caret - the
            // one Enter goes to - and it was this line.
            return _code_find_current(document, view, walk);
        }

        static pyco::text::find_options_t _find_options(bool match_case, bool whole_word, uint32_t to)
        {
            pyco::text::find_options_t options = {};
            options.ignore_case = !match_case; // zero-valid: a query folds case until the toggle says otherwise
            options.whole_word = whole_word;
            options.to = to; // the bound on the work: without it a query that occurs nowhere walks the whole file in one frame
            return options;
        }
        static pyco::text::find_options_t _find_options(const code_find_t &find, uint32_t to) { return _find_options(find.match_case, find.whole_word, to); }

        // Every match in [begin, end), appended in order. `limit` bounds the work rather than the
        // range, so a walk that runs out stops where it got to and says so. Shared with the
        // occurrence list below: one loop over `buffer_find`, asked two different questions.
        uint32_t _code_scan_matches(const pyco::text::buffer_t &buffer, string_t needle, const pyco::text::find_options_t &options, uint32_t begin, uint32_t end, list_t<_code_match_t> *into,
                                    uint32_t limit, bool *full, bool *refused)
        {
            uint32_t at = begin;
            while (at < end)
            {
                uint32_t found = 0;
                if (!pyco::text::buffer_find(buffer, needle, at, options, &found) || found >= end)
                {
                    break;
                }
                if (into->length >= limit)
                {
                    *full = true;
                    return found;
                }
                if (!list_push(into, _code_match_t{found, found + needle.length}))
                {
                    *refused = true; // its room refused: the list is whole up to here, and the next scan begins at this match
                    return found;
                }
                at = found + maximum(needle.length, 1u);
            }
            return maximum(at, end); // a match reaching past `end` was this budget's: the next begins after it
        }

        // **A pattern's walk, in steps** (FIND_BUDGET_STEPS a frame): its search paused at the allowance and taken up the next
        // frame where it stopped (`regex_search_step`), so a frame's work is its allowance and a code point's more whatever
        // the pattern, and the walk over the text is the text once - no budget reads another's tail again. A match found,
        // the next search begins at its end, a code point on from an empty one. `scanned` is how far it has settled: no
        // match begins before it but one under way.
        static void _code_find_walk_regex(_code_frame_t *frame, const pyco::text::regex_t &regex, uint32_t bound_end)
        {
            _code_find_walk_t *walk = frame->state->find_walk;
            const pyco::text::buffer_t &buffer = frame->document->editor.buffer;
            uint64_t left = FIND_BUDGET_STEPS;
            walk->frame_steps = 0;
            while (left && !walk->complete && !walk->overflowed)
            {
                if (!walk->searching)
                {
                    pyco::text::find_options_t options = {};
                    options.to = bound_end;
                    options.starts_before = bound_end; // a match begins inside the scope and ends by its end
                    if (walk->scanned >= bound_end || !pyco::text::regex_search_begin(regex, &walk->scratch, walk->scanned, options))
                    {
                        walk->complete = true;
                        walk->scanned = bound_end;
                        break;
                    }
                    walk->searching = true;
                }
                pyco::text::regex_match_t match = {};
                pyco::text::regex_search_state_t state = pyco::text::buffer_regex_search_step(buffer, regex, &walk->scratch, left, &match);
                walk->frame_steps += walk->scratch.steps;
                left -= minimum(left, walk->scratch.steps);
                if (state == pyco::text::regex_search_state_t::paused)
                {
                    walk->scanned = maximum(walk->scanned, minimum(walk->scratch.settled, bound_end));
                    break;
                }
                walk->searching = false;
                if (state == pyco::text::regex_search_state_t::none)
                {
                    walk->complete = true;
                    walk->scanned = bound_end;
                    break;
                }
                if (walk->matches.length >= MAXIMUM_FIND_MATCHES)
                {
                    walk->overflowed = true;
                    break;
                }
                if (!list_push(&walk->matches, _code_match_t{match.begin, match.end}))
                {
                    // Its room refused: whole up to here, and the next frame searches again from this match's begin.
                    set_error("ui: code_editor: the room for the find matches was refused at byte %u: the walk goes on from there", match.begin);
                    walk->scanned = match.begin;
                    break;
                }
                walk->scanned = match.end > match.begin ? match.end : _code_next_codepoint(buffer, match.begin);
            }
        }

        // The query's matches beginning in [begin, end) and ending by `limit` - the scope's end, or the text's: `to` reaches
        // a needle past `end`, so a match across a budget's edge is found by the budget it begins in. The query is a
        // literal, so a needle's length less one is exactly what can reach over; summed in 64 bits, as the seek's is.
        static uint32_t _scan(const pyco::text::buffer_t &buffer, const code_find_t &find, uint32_t begin, uint32_t end, uint32_t limit, list_t<_code_match_t> *into, bool *full,
                              bool *refused)
        {
            string_t needle = string(find.query);
            uint32_t reach = (uint32_t)minimum((uint64_t)limit, (uint64_t)end + (uint64_t)(needle.length ? needle.length - 1u : 0u));
            return _code_scan_matches(buffer, needle, _find_options(find, reach), begin, end, into, MAXIMUM_FIND_MATCHES, full, refused);
        }

        // ---- find in selection ---------------------------------------------------------------------

        bool _code_find_scope(const _code_frame_t &frame, uint32_t *begin, uint32_t *end)
        {
            const code_view_t &view = *frame.view;
            if (!view.find.in_selection || !view._find_scope.generation)
            {
                return false;
            }
            return pyco::text::mark_where(frame.document->editor, view._find_scope, nullptr, begin, end) && *end > *begin;
        }

        void _code_find_scope_again(_code_frame_t *frame)
        {
            pyco::text::remove_mark(&frame->document->editor, frame->view->_find_scope);
            frame->view->_find_scope = {};
            frame->view->find.in_selection = true;
        }

        // **The scope kept** at the frame's top, before the walk reads it: off while the strip is shut; on with no range
        // yet, the primary selection's range taken - none, and it is off; a range whose every byte was deleted, off. Off,
        // its range let go. Silent each way: an empty scope is no question to answer.
        static void _scope_keep(_code_frame_t *frame)
        {
            code_view_t *view = frame->view;
            pyco::text::editor_t *editor = &frame->document->editor;
            view->find.in_selection = view->find.in_selection && view->find.open;
            if (view->find.in_selection && !view->_find_scope.generation)
            {
                pyco::text::caret_t caret = pyco::text::editor_caret(*editor, view->carets, 0);
                if (caret.anchor != caret.head)
                {
                    pyco::text::mark_description_t description = {};
                    description.kind = pyco::text::mark_kind_t::range;
                    description.begin = minimum(caret.anchor, caret.head);
                    description.end = maximum(caret.anchor, caret.head);
                    description.owner = view->carets; // it goes with the view
                    view->_find_scope = pyco::text::add_mark(editor, description);
                }
            }
            uint32_t begin = 0;
            uint32_t end = 0;
            if (view->find.in_selection && !_code_find_scope(*frame, &begin, &end))
            {
                view->find.in_selection = false; // no selection, a refused room, or every byte of it deleted
            }
            if (!view->find.in_selection && view->_find_scope.generation)
            {
                pyco::text::remove_mark(editor, view->_find_scope);
                view->_find_scope = {};
            }
        }

        // Where the walk searches: the scope's range, or the whole text.
        static void _walk_bounds(const _code_frame_t &frame, uint32_t *begin, uint32_t *end)
        {
            if (!_code_find_scope(frame, begin, end))
            {
                *begin = 0;
                *end = pyco::text::buffer_length(frame.document->editor.buffer);
            }
        }

        // The lines an edit wrote, as a byte range: a match cannot straddle a line (the needle
        // may, but then an edit inside either line rebuilds both), so re-searching exactly those
        // lines is the whole of what an edit can have changed about the list.
        static void _rebuild_lines(_code_frame_t *frame, uint32_t first_line, uint32_t last_line)
        {
            const code_find_t *find = &frame->view->find;
            _code_find_walk_t *walk = frame->state->find_walk;
            const pyco::text::buffer_t &buffer = frame->document->editor.buffer;
            uint32_t lines = pyco::text::buffer_line_count(buffer);
            uint32_t length = pyco::text::buffer_length(buffer);
            uint32_t begin = pyco::text::buffer_line_offset(buffer, minimum(first_line, lines - 1));
            uint32_t end = last_line + 1 < lines ? pyco::text::buffer_line_offset(buffer, last_line + 1) : length;
            uint32_t bound_begin = 0;
            uint32_t bound_end = length;
            _walk_bounds(*frame, &bound_begin, &bound_end);
            begin = maximum(begin, bound_begin); // inside the scope alone, where it is on
            end = minimum(end, bound_end);
            if (walk->scanned < end)
            {
                end = minimum(end, walk->scanned); // past the walk's own frontier: it will find them itself
            }
            if (end <= begin)
            {
                return;
            }
            // What was there goes and what is there now takes its place, in order - the list is
            // searched by bisection, so it may never be out of order for a moment.
            uint32_t first = 0;
            while (first < walk->matches.length && walk->matches.data[first].end <= begin)
            {
                first++;
            }
            uint32_t last = first;
            while (last < walk->matches.length && walk->matches.data[last].begin < end)
            {
                last++;
            }
            list_t<_code_match_t> found = {};
            list_init(&found, walk->matches.allocator, 8);
            bool full = walk->overflowed;
            bool scan_refused = false;
            _scan(buffer, *find, begin, end, bound_end, &found, &full, &scan_refused);
            uint32_t removed = last - first;
            uint32_t tail = walk->matches.length - last;
            // **Its room refused** - the lines' own list's, or the walk's to take them: the matches from the edit
            // on are dropped and the walk's frontier goes back to the edit, so it finds them again itself - the list stays
            // sorted and whole up to its frontier, which is all a reader of it assumes. Nothing was moved yet. The lines'
            // list refused was a match dropped without a word, and the walk said complete short of it.
            if (scan_refused || (found.length > removed && !list_resize(&walk->matches, walk->matches.length + (found.length - removed)))) // grows; the tail is still where it was
            {
                if (scan_refused)
                {
                    set_error("ui: code_editor: the room for the find matches of the lines an edit wrote was refused: the walk searches again from the edit");
                }
                else
                {
                    set_error("ui: code_editor: the room for %u more find matches was refused: the walk searches again from the edit", found.length - removed);
                }
                list_truncate(&walk->matches, first);
                walk->scanned = begin;
                walk->complete = false;   // short of the end again: the walk goes on from `begin` in its budgets
                walk->overflowed = false; // ... and fewer than the cap are held now
                list_free(&found);
                return;
            }
            memmove(walk->matches.data + first + found.length, walk->matches.data + last, (size_t)tail * sizeof(_code_match_t));
            if (found.length < removed)
            {
                list_truncate(&walk->matches, walk->matches.length - (removed - found.length));
            }
            memcpy(walk->matches.data + first, found.data, (size_t)found.length * sizeof(_code_match_t));
            list_free(&found);
            walk->overflowed = full;
        }

        void _code_find_synchronise(_code_frame_t *frame, bool advance)
        {
            const code_find_t *find = &frame->view->find;
            _code_find_walk_t *walk = frame->state->find_walk;
            const pyco::text::buffer_t &buffer = frame->document->editor.buffer;
            uint64_t key = _walk_key(*frame->view);
            uint32_t bound_begin = 0;
            uint32_t bound_end = 0;
            _walk_bounds(*frame, &bound_begin, &bound_end);
            if (!find->query[0])
            {
                if (walk->matches.length || walk->scanned)
                {
                    _code_find_reset(frame);
                }
                walk->built_key = key;
                walk->watermark = buffer.version;
                return;
            }
            const pyco::text::regex_t *regex = find->regex ? _code_find_regex(frame) : nullptr;
            if (find->regex && !regex)
            {
                // Refused: nothing to find, and the strip says why. Complete, so nothing asks a frame for it.
                if (walk->matches.length || walk->scanned || !walk->complete)
                {
                    _code_find_reset(frame);
                }
                walk->complete = true;
                walk->built_key = key;
                walk->watermark = buffer.version;
                return;
            }
            bool fresh = key != walk->built_key;
            if (fresh)
            {
                _code_find_reset(frame); // a different question: the answer is walked again from the top - the scope's, where it is on
                walk->scanned = bound_begin;
                walk->built_key = key;
                walk->watermark = buffer.version;
            }
            else if (walk->watermark != buffer.version)
            {
                const pyco::text::edit_record_t *records = nullptr;
                uint32_t count = 0;
                if (!pyco::text::buffer_edits_since(buffer, walk->watermark, &records, &count) || (regex && regex->crosses_lines))
                {
                    // The text was replaced, or the journal ran out - or the pattern can cross a line, so a match above an
                    // edit may now end below it: no line range is the whole of what changed, and it is walked again in its
                    // allowances, the count saying "+" until it is through.
                    _code_find_reset(frame);
                    walk->scanned = bound_begin;
                }
                else if (regex)
                {
                    // A pattern that keeps to its line: what lies above the first line an edit wrote stands, moved; from
                    // that line on it is walked again in its allowances - a paused search was of the text before, and a
                    // line's matches are searched in steps too, never in one go a paste could make any size.
                    uint32_t first_line = UINT32_MAX;
                    for (uint32_t index = 0; index < count; index++)
                    {
                        const pyco::text::edit_record_t *later = records + index + 1;
                        first_line = minimum(first_line, pyco::text::map_line(later, count - index - 1, records[index].line));
                    }
                    uint32_t lines = pyco::text::buffer_line_count(buffer);
                    uint32_t from = pyco::text::buffer_line_offset(buffer, minimum(first_line, lines - 1));
                    for (uint32_t index = walk->matches.length; index; index--)
                    {
                        _code_match_t *match = &walk->matches.data[index - 1];
                        if (!pyco::text::map_range(records, count, &match->begin, &match->end) || match->end > from)
                        {
                            list_remove_ordered(&walk->matches, index - 1); // cut, or at or past the first line written: walked again
                        }
                    }
                    walk->scanned = maximum(bound_begin, minimum(from, pyco::text::map_offset(records, count, walk->scanned, pyco::text::map_side_t::after)));
                    walk->searching = false;
                    walk->complete = false;
                    walk->overflowed = false;
                }
                else
                {
                    for (uint32_t index = walk->matches.length; index; index--)
                    {
                        _code_match_t *match = &walk->matches.data[index - 1];
                        if (!pyco::text::map_range(records, count, &match->begin, &match->end))
                        {
                            list_remove_ordered(&walk->matches, index - 1); // an edit cut it: it is not a match any more
                        }
                    }
                    walk->scanned = pyco::text::map_offset(records, count, walk->scanned, pyco::text::map_side_t::after);
                    // A scope an edit cut short leaves what lay past its ends outside: in order, so from either end.
                    uint32_t outside = 0;
                    while (outside < walk->matches.length && walk->matches.data[outside].begin < bound_begin)
                    {
                        outside++;
                    }
                    if (outside)
                    {
                        memmove(walk->matches.data, walk->matches.data + outside, (size_t)(walk->matches.length - outside) * sizeof(_code_match_t)); // once, never a match at a time
                        list_truncate(&walk->matches, walk->matches.length - outside);
                    }
                    while (walk->matches.length && walk->matches.data[walk->matches.length - 1].end > bound_end)
                    {
                        list_truncate(&walk->matches, walk->matches.length - 1);
                    }
                    for (uint32_t index = 0; index < count; index++)
                    {
                        // A record's line is where the edit began *at the time*: an edit later in
                        // the same frame that inserted lines above it moved those lines, so the
                        // lines to search again are the record's mapped through what came after.
                        const pyco::text::edit_record_t *later = records + index + 1;
                        uint32_t later_count = count - index - 1;
                        uint32_t first_line = pyco::text::map_line(later, later_count, records[index].line);
                        uint32_t last_line = pyco::text::map_line(later, later_count, records[index].line + records[index].inserted_lines);
                        _rebuild_lines(frame, first_line, last_line);
                    }
                }
                walk->watermark = buffer.version;
            }
            // A question the strip has just changed - a toggle pressed, a letter typed into the
            // query - gets its first budget in this frame whichever call this is; only a walk
            // already under way waits for the next frame's, so the budget means what it says.
            if (walk->complete || walk->overflowed || (!advance && !fresh))
            {
                return;
            }
            if (regex)
            {
                walk->scanned = maximum(walk->scanned, bound_begin);
                _code_find_walk_regex(frame, *regex, bound_end);
                return;
            }
            // One budget's worth of the first walk. The strip says "27+" until this arrives at
            // the end, which is what every editor does with a file it has not finished reading.
            uint32_t from = maximum(walk->scanned, bound_begin);
            uint32_t end = (uint32_t)minimum((uint64_t)bound_end, (uint64_t)from + FIND_BUDGET_BYTES);
            bool full = false;
            bool refused = false;
            walk->scanned = _scan(buffer, *find, from, end, bound_end, &walk->matches, &full, &refused);
            if (refused)
            {
                // The list's room refused at a match: whole up to it, and the next budget begins there - never complete
                // short of a match it dropped.
                set_error("ui: code_editor: the room for the find matches was refused at byte %u: the walk goes on from there", walk->scanned);
            }
            walk->overflowed = full;
            walk->complete = !full && !refused && walk->scanned >= bound_end;
            if (walk->complete)
            {
                walk->scanned = bound_end;
            }
        }

        // **The walk asks for the next frame only for what is drawn**: while it
        // is short of the last byte the view draws - the rows' fills are of what it has found - and,
        // past that, while the strip is open, whose count and the minimap's marks say what it has
        // found in the whole file. Past the window with the strip shut it asks for nothing: a
        // budget a frame over a large file would be seconds of frames for a count nobody sees, and
        // the walk goes on in whatever frame comes. What a walk does lands in its own record and in
        // no compared byte (`_code_find_walk_t`), so nothing but this brings its next budget.
        void _code_find_ask(_code_frame_t *frame, builder_t builder, uint32_t last_line)
        {
            const code_find_t &find = frame->view->find;
            const _code_find_walk_t *walk = frame->state->find_walk;
            if (frame->options.no_find || frame->disabled || !find.query[0] || !walk || walk->complete || walk->overflowed)
            {
                return;
            }
            const pyco::text::buffer_t &buffer = frame->document->editor.buffer;
            uint32_t drawn = last_line + 1 < frame->line_count ? pyco::text::buffer_line_offset(buffer, last_line + 1) : pyco::text::buffer_length(buffer);
            if (find.open || walk->scanned < drawn)
            {
                request_frame(builder, 0.0f, frame->options.source);
            }
        }

        // ---- the word the caret is in ----------------------------------------------------------
        //
        // What every editor washes behind the other occurrences of the word a caret is sitting in.
        // Its query is *derived*, which is the whole difference from the strip above: find's query
        // is a person's and is kept alive across edits by the journal, while this one is recomputed
        // whenever the word or the buffer moves - and an edit inside the word changes the word, so
        // the case where mapping a list forward would have helped is the narrow one where the edit
        // was somewhere else. A walk is what that case is worth, and it is the same walk, under the
        // same budget.
        //
        // Whole-word and case-sensitive, always: this is "the same word", not a search. It is off
        // for anything that is not an identifier - the run under the caret has to read like a name,
        // or a caret resting in `);` would wash every bracket in the file.

        static bool _identifier_word(string_t text)
        {
            _code_occurrences_t measure = {};
            if (!text.length || text.length >= sizeof(measure.word))
            {
                return false;
            }
            for (uint32_t index = 0; index < text.length; index++)
            {
                char character = text.data[index];
                bool letter = (character >= 'a' && character <= 'z') || (character >= 'A' && character <= 'Z') || character == '_';
                bool digit = character >= '0' && character <= '9';
                if (!letter && !(digit && index))
                {
                    return false; // a digit may not start it: `1.0` and `4u` are numbers, not names
                }
            }
            return true;
        }

        // The word to light, or nothing. A selection is honoured only when it is exactly one word -
        // a person who has selected a phrase is not asking about a word, and highlighting the
        // fragments of one would be answering a question nobody asked.
        static void _occurrence_word(const pyco::text::editor_t &editor, pyco::text::caret_set_t carets, char *word, size_t capacity)
        {
            word[0] = 0;
            pyco::text::caret_t caret = pyco::text::editor_caret(editor, carets, 0);
            uint32_t from = 0;
            uint32_t to = 0;
            // In place and bounded: the word, never the line, and nothing longer than a word that is washed -
            // asked every frame, where a megabyte's run of one kind, a line of flags, is a word too.
            if (!pyco::text::buffer_word_within(editor.buffer, caret.head, (uint32_t)capacity - 1, &from, &to) || to <= from)
            {
                return; // nothing, or longer than a word that is washed
            }
            if (caret.anchor != caret.head && (minimum(caret.anchor, caret.head) != from || maximum(caret.anchor, caret.head) != to))
            {
                return; // a selection that is not exactly this word
            }
            pyco::text::buffer_read(editor.buffer, from, to, word, (uint32_t)capacity);
            word[to - from] = 0;
            if (!_identifier_word({word, to - from}))
            {
                word[0] = 0; // read to be asked, and not a name: nothing is lit
            }
        }

        // The visible lines, widened by a margin so a wheel that moves a row or two does not have
        // to be waited on, and clamped to the buffer.
        static void _occurrence_range(const pyco::text::buffer_t &buffer, uint32_t first_line, uint32_t last_line, uint32_t *begin, uint32_t *end)
        {
            uint32_t lines = pyco::text::buffer_line_count(buffer);
            uint32_t from = first_line > WORD_HIGHLIGHT_MARGIN_LINES ? first_line - WORD_HIGHLIGHT_MARGIN_LINES : 0;
            uint32_t to = minimum(last_line + WORD_HIGHLIGHT_MARGIN_LINES, lines ? lines - 1 : 0);
            *begin = pyco::text::buffer_line_offset(buffer, from);
            *end = to + 1 < lines ? pyco::text::buffer_line_offset(buffer, to + 1) : pyco::text::buffer_length(buffer);
        }

        void _code_occurrences_synchronise(_code_frame_t *frame, uint32_t first_line, uint32_t last_line, uint32_t shown_begin, uint32_t shown_end)
        {
            _code_occurrences_t *occurrences = frame->state->occurrences;
            const pyco::text::buffer_t &buffer = frame->document->editor.buffer;
            char word[sizeof(occurrences->word)];
            // Only the view that has the keyboard: the highlight says "where I am", and a caret in
            // a view nobody is driving is not where anyone is - four views on a page each washing
            // a word of their own is noise about three carets that are not being moved.
            if (frame->options.no_word_highlight || frame->disabled || !frame->focused)
            {
                word[0] = 0;
            }
            else
            {
                _occurrence_word(frame->document->editor, frame->view->carets, word, sizeof(word));
            }
            uint32_t begin = 0;
            uint32_t end = 0;
            _occurrence_range(buffer, first_line, last_line, &begin, &end);
            // The lines' bytes, but no further from what is shown than the margin's rows: a long line's
            // whole is never searched.
            uint32_t margin = WORD_HIGHLIGHT_MARGIN_LINES * CODE_ROW_BYTES;
            begin = maximum(begin, shown_begin > margin ? shown_begin - margin : 0u);
            end = maximum(begin, minimum(end, shown_end + margin));
            bool same = string_equals(string(word), string(occurrences->word)) && occurrences->version == buffer.version && occurrences->begin == begin && occurrences->end == end;
            if (same)
            {
                return;
            }
            snprintf(occurrences->word, sizeof(occurrences->word), "%s", word);
            occurrences->version = buffer.version;
            occurrences->begin = begin;
            occurrences->end = end;
            list_clear(&occurrences->matches);
            if (!occurrences->word[0])
            {
                return;
            }
            pyco::text::find_options_t options = {};
            options.whole_word = true; // "the same word", never a substring of a longer one
            options.to = end;
            bool full = false;
            bool refused = false;
            _code_scan_matches(buffer, string(occurrences->word), options, begin, end, &occurrences->matches, MAXIMUM_WORD_HIGHLIGHTS, &full, &refused);
            if (refused)
            {
                // The list's room refused: nothing is lit rather than some of them, and the word is not kept, so the list
                // is searched again the next time the view is drawn - never a list short of an occurrence called whole.
                set_error("ui: code_editor: the room for the occurrences of \"%s\" was refused: none is lit this frame", occurrences->word);
                list_clear(&occurrences->matches);
                occurrences->word[0] = 0;
            }
        }

        // ---- moving between them --------------------------------------------------------------

        void _code_find_seed(_code_frame_t *frame)
        {
            code_find_t *find = &frame->view->find;
            const pyco::text::editor_t &editor = frame->document->editor;
            pyco::text::caret_set_t carets = frame->view->carets;
            string_t seed = {};
            allocator_t *scratch = _code_scratch();
            if (pyco::text::editor_has_selection(editor, carets))
            {
                seed = pyco::text::editor_selected_text(editor, carets, scratch);
            }
            else
            {
                // The word under the caret, which is what every editor seeds with when nothing is
                // selected - and nothing at all when the caret is not in a word.
                // Read in place, and only the word copied - never the line, and never a word longer
                // than a query holds.
                uint32_t head = pyco::text::editor_caret(editor, carets, 0).head;
                uint32_t from = pyco::text::buffer_previous_word(editor.buffer, head);
                uint32_t to = pyco::text::buffer_next_word(editor.buffer, head);
                if (to > from && to - from < sizeof(find->query) - 1)
                {
                    seed = pyco::text::buffer_text(editor.buffer, from, to, scratch);
                }
            }
            if (seed.length && seed.length < sizeof(find->query) - 1)
            {
                bool line_break = false;
                for (uint32_t index = 0; index < seed.length; index++)
                {
                    line_break = line_break || seed.data[index] == '\n' || seed.data[index] == '\r';
                }
                if (!line_break)
                {
                    memcpy(find->query, seed.data, seed.length);
                    find->query[seed.length] = 0;
                }
            }
        }

        bool _code_find_move(_code_frame_t *frame, bool forward)
        {
            _code_find_walk_t *walk = frame->state->find_walk;
            bool places = _places_used(*frame);
            if (!walk->matches.length && !places)
            {
                return false;
            }
            pyco::text::editor_t *editor = &frame->document->editor;
            pyco::text::caret_set_t carets = frame->view->carets;
            pyco::text::caret_t caret = pyco::text::editor_caret(*editor, carets, 0);
            // Where the search starts is the *start* of what is selected, not the caret: landing
            // on a match selects it, and measuring from its end would make the walk back find the
            // match it is standing on. Or the place the last step stopped at (`_step_from`).
            bool at_place = false;
            uint32_t at = _step_from(*frame, &at_place);
            uint32_t head = minimum(caret.anchor, caret.head);
            // The nearest match either way: forward the first beginning past `at`; backward the last before it - or at it,
            // when the step is from a place, which comes after a match at its own offset.
            int32_t match = -1;
            bool match_wrapped = false;
            if (walk->matches.length)
            {
                if (forward)
                {
                    match = at < UINT32_MAX ? _code_find_first_at(*walk, at + 1) : -1;
                    match_wrapped = match < 0;
                    match = match < 0 ? 0 : match; // past the last one: round to the first
                }
                else
                {
                    int32_t first = at_place ? (at < UINT32_MAX ? _code_find_first_at(*walk, at + 1) : -1) : _code_find_first_at(*walk, at);
                    int32_t before = first < 0 ? (int32_t)walk->matches.length - 1 : first - 1;
                    match_wrapped = before < 0;
                    match = before < 0 ? (int32_t)walk->matches.length - 1 : before;
                }
            }
            uint32_t place = 0;
            bool place_wrapped = false;
            bool any_place = places && _place_near(*frame, at, at_place, forward, &place, &place_wrapped);
            // The nearer of the two in the stops' order - a match before a place at its offset - an unwrapped one before a
            // wrapped one.
            bool to_place = any_place && match < 0;
            if (any_place && match >= 0)
            {
                uint32_t begin = walk->matches.data[match].begin;
                uint32_t offset = frame->options.find_places[place].offset;
                if (match_wrapped != place_wrapped)
                {
                    to_place = match_wrapped;
                }
                else
                {
                    to_place = forward ? offset < begin : offset >= begin;
                }
            }
            if (to_place)
            {
                _place_reached(frame, place, frame->options.find_places[place].offset, forward);
                return true;
            }
            if (match < 0)
            {
                return false; // no match, and every place the app gave passed over (past the text, say): nothing moves
            }
            walk->widget.place_reached = 0;
            const _code_match_t &found = walk->matches.data[match];
            uint32_t from = caret.head;
            frame->find_reveal = frame->view->find.open; // kept clear of the widget, where it is open
            push_code_navigation(frame->document, frame->view, head);
            pyco::text::editor_set_selection(editor, carets, found.begin, found.end);
            _code_jumped(frame, from, found.end);
            return true;
        }

        // **A pattern's replacement for one match**, its groups in it: the match searched again from its begin, its starts
        // held there and its end at the match's, so the same match with its groups; its bytes copied, the groups moved
        // onto the copy, and `regex_expand` over it. False, with `notice` saying why, for an expansion refused.
        static bool _replacement_of(_code_frame_t *frame, const _code_match_t &found, list_t<char> *out)
        {
            _code_find_walk_t *walk = frame->state->find_walk;
            const pyco::text::buffer_t &buffer = frame->document->editor.buffer;
            pyco::text::find_options_t options = {};
            options.to = found.end;
            options.starts_before = found.begin + 1;
            pyco::text::regex_match_t match = {};
            if (!pyco::text::buffer_regex_find(buffer, walk->regex, &walk->side_scratch, found.begin, options, &match) || match.begin != found.begin) // never the walk's scratch, a paused search's
            {
                snprintf(walk->notice, sizeof(walk->notice), "the match at byte %u is not one any more: nothing replaced", found.begin);
                return false;
            }
            string_t subject = pyco::text::buffer_text(buffer, match.begin, match.end, _code_scratch());
            if (match.end > match.begin && !subject.data)
            {
                snprintf(walk->notice, sizeof(walk->notice), "the room to read a match was refused: nothing replaced");
                return false;
            }
            for (uint32_t group = 0; group < pyco::text::REGEX_CAPTURES; group++)
            {
                if (match.group_begin[group] != pyco::text::REGEX_NONE)
                {
                    match.group_begin[group] -= found.begin; // inside the match: a group's ends are between its ends
                    match.group_end[group] -= found.begin;
                }
            }
            match.end -= match.begin;
            match.begin = 0;
            pyco::text::regex_error_t error = {};
            if (!pyco::text::regex_expand(walk->regex, string(frame->view->find.replacement), subject, match, out, &error))
            {
                snprintf(walk->notice, sizeof(walk->notice), "%s: nothing replaced", error.message[0] ? error.message : "the replacement was refused");
                return false;
            }
            return true;
        }

        void _code_find_replace(_code_frame_t *frame, bool all)
        {
            code_find_t *find = &frame->view->find;
            _code_find_walk_t *walk = frame->state->find_walk; // its notice says why replace all wrote nothing
            pyco::text::editor_t *editor = &frame->document->editor;
            pyco::text::caret_set_t carets = frame->view->carets;
            if (frame->read_only || !walk->matches.length)
            {
                return;
            }
            string_t replacement = string(find->replacement);
            const pyco::text::regex_t *regex = find->regex ? _code_find_regex(frame) : nullptr;
            if (find->regex && !regex)
            {
                return; // a refused pattern has no matches to replace
            }
            if (!all)
            {
                // The one the person is on, if the selection is on one; otherwise the next - which
                // is what makes Replace walk the file one match at a time.
                int32_t current = _code_find_current(*frame->document, *frame->view, *walk);
                if (current < 0)
                {
                    _code_find_move(frame, true);
                    return;
                }
                const _code_match_t &match = walk->matches.data[current];
                // A replacement, not typing: whole or not at all, at the buffer's limit and at a
                // capped field's - typing caps, and a replacement cut short is a word
                // half replaced. The selection the match was collapses after the new text, which
                // is where the next Replace goes on from.
                pyco::text::editor_set_selection(editor, carets, match.begin, match.end);
                if (regex)
                {
                    list_t<char> expanded = {};
                    list_init(&expanded, _code_scratch());
                    bool made = _replacement_of(frame, match, &expanded);
                    find->replaced = made && pyco::text::editor_replace(editor, carets, match.begin, match.end, {expanded.data, expanded.length}) ? 1 : 0;
                    list_free(&expanded);
                    return;
                }
                find->replaced = pyco::text::editor_replace(editor, carets, match.begin, match.end, replacement) ? 1 : 0;
                return;
            }
            // Every one of them as one proposal: one step back, and **all or none** - it is asked
            // once, for every match, whether the finished text has room. One at a time,
            // the matches near a capped field's end were each cut short of their replacement.
            // Written at the buffer's own version, the rebase only sorts and checks them.
            uint32_t count = walk->matches.length;
            pyco::text::proposal_t proposal = {};
            proposal.version = editor->buffer.version;
            list_init(&proposal.edits, _code_scratch());
            if (!list_reserve(&proposal.edits, count))
            {
                // All or none holds for the room too: a proposal of the matches that fitted
                // would replace some of them and say nothing of the rest.
                set_error("ui: replace all: the room for %u replacement(s) was refused", count);
                find->replaced = 0;
                return;
            }
            // A pattern's expansions: measured first, each into one reused list, and refused whole past REPLACE_ALL_BYTES
            // before a byte of them is kept - `$&` a hundred times over long matches is a lot of text from a short
            // replacement - then written into one list, its slices the edits' texts once it is whole.
            list_t<char> texts = {};
            list_init(&texts, _code_scratch());
            list_t<uint32_t> ends = {};
            list_init(&ends, _code_scratch());
            if (regex)
            {
                list_t<char> one = {};
                list_init(&one, _code_scratch());
                uint64_t total = 0;
                bool made = true;
                for (uint32_t index = 0; index < count && made; index++)
                {
                    made = _replacement_of(frame, walk->matches.data[index], &one);
                    total += one.length;
                    if (made && total > REPLACE_ALL_BYTES)
                    {
                        snprintf(walk->notice, sizeof(walk->notice), "replace all would write more than %llu MB: nothing replaced", (unsigned long long)(REPLACE_ALL_BYTES >> 20));
                        made = false;
                    }
                }
                made = made && list_reserve(&texts, (uint32_t)total) && list_reserve(&ends, count);
                for (uint32_t index = 0; index < count && made; index++)
                {
                    made = _replacement_of(frame, walk->matches.data[index], &one) && list_reserve_more(&texts, one.length);
                    if (made)
                    {
                        if (one.length)
                        {
                            memcpy(texts.data + texts.length, one.data, one.length);
                        }
                        texts.length += one.length;
                        list_push(&ends, texts.length); // within the room reserved above
                    }
                }
                list_free(&one);
                if (!made)
                {
                    if (!walk->notice[0])
                    {
                        snprintf(walk->notice, sizeof(walk->notice), "the room for replace all's text was refused: nothing replaced");
                    }
                    list_free(&ends);
                    list_free(&texts);
                    list_free(&proposal.edits);
                    find->replaced = 0;
                    return;
                }
            }
            for (uint32_t index = 0; index < count; index++)
            {
                const _code_match_t &match = walk->matches.data[index];
                pyco::text::proposed_edit_t edit = {};
                edit.begin = match.begin;
                edit.end = match.end;
                edit.text = replacement;
                if (regex)
                {
                    uint32_t from = index ? ends.data[index - 1] : 0u;
                    edit.text = texts.data ? string_t{texts.data + from, ends.data[index] - from} : string(""); // all empty: no list to point into
                }
                list_push(&proposal.edits, edit);
            }
            pyco::text::proposal_rebase(editor->buffer, &proposal);
            bool applied = pyco::text::proposal_apply(editor, carets, proposal); // refuses one the rebase did not pass
            list_free(&proposal.edits);
            list_free(&ends);
            list_free(&texts);
            find->replaced = applied ? count : 0;
        }

        // ---- F3 with the strip shut -----------------------------------------------------------

        // **The file, searched from the caret**: the walk's list is the open strip's and covers what is drawn, so
        // walked past the window with the strip shut F3 wrapped to the first match on screen. This is `buffer_find` from
        // the caret, one `FIND_BUDGET_BYTES` a frame - the walk's rule, so a query that occurs nowhere in a large file
        // costs a frame its budget and no more - wrapping once to where it began. The begins searched are split by the
        // budget, `to` reaching a needle past each step's last so a match across the step's edge is the step's.
        // The caret onto a match the seek found, with the jump recorded as any other's.
        static void _seek_land(_code_frame_t *frame, uint32_t begin, uint32_t finish)
        {
            pyco::text::editor_t *editor = &frame->document->editor;
            pyco::text::caret_t caret = pyco::text::editor_caret(*editor, frame->view->carets, 0);
            push_code_navigation(frame->document, frame->view, minimum(caret.anchor, caret.head));
            pyco::text::editor_set_selection(editor, frame->view->carets, begin, finish);
            _code_jumped(frame, caret.head, finish);
            frame->state->find_walk->widget.place_reached = 0;
        }

        // **The seek's place** (`seek_place`): the leg it belongs to - the first, or the one past the wrap - searches no
        // begin past it, forward up to and at its offset (a match there comes first), backward down to past it.
        static void _seek_bound(_code_find_widget_state_t *seek)
        {
            if (!seek->seek_place || seek->seek_place_wrapped != seek->seek_wrapped)
            {
                return;
            }
            uint32_t past = seek->seek_place_offset < UINT32_MAX ? seek->seek_place_offset + 1 : UINT32_MAX;
            if (seek->seek_forward)
            {
                seek->seek_to = minimum(seek->seek_to, past);
            }
            else
            {
                seek->seek_from = maximum(seek->seek_from, past);
                seek->seek_at = maximum(seek->seek_at, past);
            }
        }

        enum class _seek_place_t : uint32_t
        {
            none,    // the leg has no place: it ends here
            reached, // its place is the stop, said in the event
            gone,    // its place stands in this frame's list no more: the leg goes on, its rest searched
        };

        // A leg searched to its end with nothing nearer: its place, when it has one, is the stop. **The place is found
        // again by its offset among this frame's trusted places**: the app gives its list anew each frame, and a set
        // that arrived or a file unfolded since the seek began moves every index, so the one taken then is never said.
        // Where no place stands at that offset now, the leg is unbound and its rest searched as if it had had no place,
        // bounded instead by this frame's nearest place past the old one - on this leg, or on the wrapped one while that
        // lies within the round - so a place that came in its stead is still a stop and one already passed is not.
        static _seek_place_t _seek_place_due(_code_frame_t *frame, uint32_t length)
        {
            _code_find_widget_state_t *seek = &frame->state->find_walk->widget;
            if (!seek->seek_place || seek->seek_place_wrapped != seek->seek_wrapped)
            {
                return _seek_place_t::none;
            }
            uint32_t was = seek->seek_place_offset;
            bool places = _places_used(*frame);
            _place_walk_t walk = {0, -1};
            uint32_t index = 0;
            while (places && _place_next(*frame, &walk, &index))
            {
                if (frame->options.find_places[index].offset == was)
                {
                    _place_reached(frame, index, was, seek->seek_forward);
                    return _seek_place_t::reached;
                }
            }
            // The leg's rest past the bound `_seek_bound` set at the old place: forward from it to the leg's end, backward
            // from the leg's begin up to it.
            seek->seek_place = 0;
            if (seek->seek_forward)
            {
                seek->seek_from = seek->seek_to;
                seek->seek_to = seek->seek_wrapped ? minimum(seek->seek_origin, length) : length;
            }
            else
            {
                seek->seek_to = seek->seek_from;
                seek->seek_from = seek->seek_wrapped ? seek->seek_origin : 0;
                seek->seek_at = seek->seek_from;
            }
            uint32_t place = 0;
            bool place_wrapped = false;
            if (places && _place_near(*frame, was, true, seek->seek_forward, &place, &place_wrapped))
            {
                // Past the round's end the wrapped leg holds nothing more: forward its begins lie below the origin,
                // backward at or past it.
                uint32_t offset = frame->options.find_places[place].offset;
                bool wrapped = seek->seek_wrapped || place_wrapped;
                bool within = !(seek->seek_wrapped && place_wrapped) && (!wrapped || (seek->seek_forward ? offset < seek->seek_origin : offset >= seek->seek_origin));
                if (within)
                {
                    seek->seek_place = place + 1;
                    seek->seek_place_offset = offset;
                    seek->seek_place_wrapped = wrapped;
                }
            }
            _seek_bound(seek);
            return _seek_place_t::gone;
        }

        // **A pattern's seek, in steps** (FIND_BUDGET_STEPS a frame), on the side scratch so the walk's paused search is
        // never touched: forward, one search from the caret, then round from the top to where it began; backward, the
        // matches found forward from the top up to the caret, the last of them kept, then round from the caret to the
        // end. Each search pauses at the allowance and goes on next frame, so the file is read once a round.
        static bool _seek_regex(_code_frame_t *frame, const pyco::text::regex_t &regex)
        {
            _code_find_walk_t *walk = frame->state->find_walk;
            _code_find_widget_state_t *seek = &walk->widget;
            const pyco::text::buffer_t &buffer = frame->document->editor.buffer;
            uint32_t length = pyco::text::buffer_length(buffer);
            uint64_t left = FIND_BUDGET_STEPS;
            while (left)
            {
                if (!seek->seek_searching)
                {
                    uint32_t from = seek->seek_forward ? seek->seek_from : seek->seek_at;
                    pyco::text::find_options_t options = {};
                    options.to = length;
                    options.starts_before = seek->seek_to;
                    if (from < seek->seek_to && pyco::text::regex_search_begin(regex, &walk->side_scratch, from, options))
                    {
                        seek->seek_searching = true;
                    }
                }
                pyco::text::regex_search_state_t state = pyco::text::regex_search_state_t::none;
                pyco::text::regex_match_t match = {};
                if (seek->seek_searching)
                {
                    state = pyco::text::buffer_regex_search_step(buffer, regex, &walk->side_scratch, left, &match);
                    left -= minimum(left, walk->side_scratch.steps);
                }
                if (state == pyco::text::regex_search_state_t::paused)
                {
                    return true; // the next frame takes it up where it stopped
                }
                seek->seek_searching = false;
                if (state == pyco::text::regex_search_state_t::found)
                {
                    if (seek->seek_forward)
                    {
                        _seek_land(frame, match.begin, match.end);
                        return false;
                    }
                    seek->seek_any = true; // backward: kept, and the walk goes on for a later one before the caret
                    seek->seek_begin = match.begin;
                    seek->seek_end = match.end;
                    seek->seek_at = match.end > match.begin ? match.end : _code_next_codepoint(buffer, match.begin);
                    continue;
                }
                // None in this round.
                if (!seek->seek_forward && seek->seek_any)
                {
                    _seek_land(frame, seek->seek_begin, seek->seek_end);
                    return false;
                }
                _seek_place_t due = _seek_place_due(frame, length);
                if (due == _seek_place_t::reached)
                {
                    return false; // the app's place was the nearer stop
                }
                if (due == _seek_place_t::gone)
                {
                    continue; // the leg's rest, searched anew
                }
                if (seek->seek_wrapped)
                {
                    return false; // round the file to where it began, and nothing: the caret stays
                }
                seek->seek_wrapped = true;
                if (seek->seek_forward)
                {
                    seek->seek_from = 0; // round from the top, up to the match the search began on, included
                    seek->seek_to = minimum(seek->seek_origin, length);
                }
                else
                {
                    seek->seek_at = seek->seek_origin; // round from the caret to the end, the last there kept
                    seek->seek_to = length + 1;
                }
                _seek_bound(seek);
            }
            return true;
        }

        static bool _seek_step(_code_frame_t *frame)
        {
            _code_find_widget_state_t *seek = &frame->state->find_walk->widget;
            const code_find_t &find = frame->view->find;
            const pyco::text::buffer_t &buffer = frame->document->editor.buffer;
            if (find.regex)
            {
                const pyco::text::regex_t *regex = _code_find_regex(frame);
                return regex && _seek_regex(frame, *regex); // a refused pattern finds nothing: the strip says why
            }
            string_t needle = string(find.query);
            uint32_t length = pyco::text::buffer_length(buffer);
            uint32_t budget = FIND_BUDGET_BYTES;
            while (budget)
            {
                if (seek->seek_from >= seek->seek_to)
                {
                    _seek_place_t due = _seek_place_due(frame, length);
                    if (due == _seek_place_t::reached)
                    {
                        return false; // the app's place was the nearer stop
                    }
                    if (due == _seek_place_t::gone)
                    {
                        continue; // the leg's rest, searched anew
                    }
                    if (seek->seek_wrapped)
                    {
                        return false; // round the file to where it began, and nothing: the caret stays
                    }
                    // Round the end: the rest of the file, up to the match the search began on, included.
                    seek->seek_wrapped = true;
                    seek->seek_from = seek->seek_forward ? 0 : seek->seek_origin;
                    seek->seek_to = seek->seek_forward ? minimum(seek->seek_origin, length) : length;
                    _seek_bound(seek);
                    continue;
                }
                uint32_t step = minimum(budget, seek->seek_to - seek->seek_from);
                budget -= step;
                // Forward, the first begin in the lowest step; backward, the last begin in the highest - the steps then
                // walk down from the caret, and each is walked forward, which is how `buffer_find` reads a piece table.
                uint32_t low = seek->seek_forward ? seek->seek_from : seek->seek_to - step;
                uint32_t high = low + step;
                // A needle past the step's last begin, summed in 64 bits: a step ending near the 32-bit top would wrap.
                uint32_t reach = (uint32_t)minimum((uint64_t)length, (uint64_t)high + (uint64_t)needle.length - 1u);
                pyco::text::find_options_t options = _find_options(find, reach);
                uint32_t found = 0;
                uint32_t begin = 0;
                bool any = false;
                for (uint32_t at = low; at < high && pyco::text::buffer_find(buffer, needle, at, options, &found) && found < high; at = found + 1)
                {
                    any = true;
                    begin = found;
                    if (seek->seek_forward)
                    {
                        break;
                    }
                }
                if (any)
                {
                    _seek_land(frame, begin, begin + needle.length);
                    return false;
                }
                if (seek->seek_forward)
                {
                    seek->seek_from = high;
                }
                else
                {
                    seek->seek_to = low;
                }
            }
            return true; // short of an answer: the next frame's budget goes on from here
        }

        void _code_find_seek(_code_frame_t *frame, bool forward)
        {
            _code_find_widget_state_t *seek = &frame->state->find_walk->widget;
            const code_find_t &find = frame->view->find;
            const pyco::text::editor_t &editor = frame->document->editor;
            seek->seeking = false;
            if (!find.query[0])
            {
                return;
            }
            // From the start of what is selected, as the strip's Enter walks: forward the first match beginning past it,
            // backward the last beginning before it - so a selected match is stepped off, never found again. Or from the
            // place the last step stopped at (`_step_from`), past which a match at its own offset is behind it.
            bool at_place = false;
            uint32_t low = _step_from(*frame, &at_place);
            uint32_t length = pyco::text::buffer_length(editor.buffer);
            seek->seek_forward = forward;
            seek->seek_wrapped = false;
            seek->seek_origin = forward ? minimum(low + 1, length) : (at_place ? minimum(low + 1, length) : low);
            seek->seek_from = forward ? seek->seek_origin : 0;
            seek->seek_to = forward ? length : seek->seek_origin;
            seek->seek_searching = false; // a pattern's: begun anew, from these bounds
            seek->seek_any = false;
            seek->seek_at = 0;
            seek->seek_version = editor.buffer.version;
            seek->seek_placed = pyco::text::carets_placed_version(editor, frame->view->carets);
            seek->seek_key = _find_key(find);
            // The app's nearest place that way, the seek's stop where nothing nearer is found: its leg searches no further.
            seek->seek_place = 0;
            seek->seek_place_wrapped = false;
            uint32_t place = 0;
            bool place_wrapped = false;
            if (_places_used(*frame) && _place_near(*frame, low, at_place, forward, &place, &place_wrapped))
            {
                seek->seek_place = place + 1;
                seek->seek_place_offset = frame->options.find_places[place].offset;
                seek->seek_place_wrapped = place_wrapped;
            }
            _seek_bound(seek);
            seek->seeking = _seek_step(frame);
            seek->seek_begun = seek->seeking;
            if (seek->seeking)
            {
                request_frame(frame->builder, 0.0f, frame->options.source);
            }
        }

        // ---- the next frame's top: what the widget asked for, and typing's follow ------------------

        // Where typing follows from: the start of what is selected, or of the word the caret is in - the word a query is
        // seeded from, so the seeded word is the first match at or after it - or the caret.
        static uint32_t _follow_origin(const _code_frame_t *frame)
        {
            const pyco::text::editor_t &editor = frame->document->editor;
            pyco::text::caret_t caret = pyco::text::editor_caret(editor, frame->view->carets, 0);
            uint32_t low = minimum(caret.anchor, caret.head);
            uint32_t from = 0;
            uint32_t to = 0;
            if (caret.anchor == caret.head && pyco::text::buffer_word_within(editor.buffer, caret.head, (uint32_t)sizeof(frame->view->find.query) - 1, &from, &to) && to > from)
            {
                low = from; // read in place and bounded, as the seed reads it
            }
            return low;
        }

        // **The nearest match as the query is typed**: each change of the question made in the widget - a letter
        // typed in its field, a toggle pressed in it - selects the first match at or after the origin once the walk has
        // reached past it. An app that writes `find.query` moves nothing: it set a question, nobody typed one. The walk
        // reaching past the origin - a walk over a large file says so over a few frames, and
        // the selection waits for it rather than taking a match the walk found first further on. None past it wraps to
        // the first, as Enter does; none at all leaves the caret where it was.
        static void _follow(_code_frame_t *frame)
        {
            _code_find_walk_t *walk = frame->state->find_walk;
            _code_find_widget_state_t *widget = &walk->widget;
            const code_find_t &find = frame->view->find;
            pyco::text::editor_t *editor = &frame->document->editor;
            uint64_t placed = pyco::text::carets_placed_version(*editor, frame->view->carets);
            if (!find.open)
            {
                widget->opened = false;
                widget->following = false;
                return;
            }
            if (!widget->opened)
            {
                // Opened: the question it opens with - seeded, or kept from before - is no change, and moves nothing.
                widget->opened = true;
                widget->following = false;
                widget->origin = _follow_origin(frame);
                widget->origin_placed = placed;
                return;
            }
            if (placed != widget->origin_placed)
            {
                widget->origin = _follow_origin(frame); // the person put the caret somewhere - a press, Enter, an edit: typing refines from there
                widget->origin_placed = placed;
            }
            if (!widget->following || !find.query[0])
            {
                return;
            }
            int32_t index = _code_find_first_at(*walk, widget->origin);
            if (index < 0 && !walk->complete && !walk->overflowed)
            {
                return; // the walk has not reached past the origin: the next frame's budget may
            }
            widget->following = false;
            if (index < 0 && !walk->matches.length)
            {
                return; // no results: the caret stays
            }
            const _code_match_t &match = walk->matches.data[index < 0 ? 0 : index];
            frame->find_reveal = true;
            pyco::text::editor_set_selection(editor, frame->view->carets, match.begin, match.end);
            widget->origin_placed = pyco::text::carets_placed_version(*editor, frame->view->carets); // its own placing moves no origin
        }

        // **The room above line 1**: while the widget is open the content holds its height and a margin above the
        // text - measured from its last solve, so the room comes the frame after the opening and follows the replace
        // row - and the container's offset moves by what the room did, at once and never eased, so the text stands where
        // it stood. A closing floors the offset at 0: only text scrolled into the room moves, to line 1 at the top.
        static void _room(_code_frame_t *frame)
        {
            _code_find_widget_state_t *widget = &frame->state->find_walk->widget;
            float32_t wanted = 0.0f;
            if (frame->view->find.open)
            {
                wanted = widget->room; // until the widget has been solved
                element_result_t box = widget->widget_id ? element_result(frame->builder, widget->widget_id) : element_result_t{};
                if (box.present && box.scale > 0.0f)
                {
                    wanted = box.rectangle.height / box.scale + 2.0f * FIND_WIDGET_MARGIN;
                }
            }
            if (wanted == widget->room)
            {
                return;
            }
            scroll_offset_t at = scroll_offset(frame->builder, frame->id); // the container's own: the room is what is changing
            set_scroll_offset(frame->builder, frame->id, {at.x, maximum(at.y + (float64_t)(wanted - widget->room), 0.0)});
            widget->room = wanted;
            widget->room_shown = minimum(widget->room_shown, wanted);
        }

        void _code_find_top(_code_frame_t *frame)
        {
            _code_find_walk_t *walk = frame->state->find_walk;
            _code_find_widget_state_t *widget = &walk->widget;
            code_find_t *find = &frame->view->find;
            _scope_keep(frame); // find in selection's range, taken or let go before the walk reads it
            // The frame's one budget of the walk, then what the widget asked for last frame, in the order asked, each
            // against the matches as the one before left them.
            _code_find_synchronise(frame, true);
            uint32_t count = widget->action_count;
            widget->action_count = 0;
            for (uint32_t index = 0; index < count; index++)
            {
                _code_find_action_t action = widget->actions[index];
                if (!find->open)
                {
                    break; // closed by an earlier one, or by the app: what the widget asked of itself goes with it
                }
                _code_find_synchronise(frame, false);
                switch (action)
                {
                case _code_find_action_t::next:
                case _code_find_action_t::previous:
                    _code_find_move(frame, action == _code_find_action_t::next);
                    break;
                case _code_find_action_t::replace:
                case _code_find_action_t::replace_all:
                    _code_find_replace(frame, action == _code_find_action_t::replace_all);
                    break;
                case _code_find_action_t::close:
                    find->open = false;
                    _scope_keep(frame); // shut: the scope goes with it
                    break;
                case _code_find_action_t::none:
                    break;
                }
            }
            // F3's search, its next budget - or dropped, when the person has moved on since it began.
            if (widget->seek_begun)
            {
                widget->seek_begun = false; // its first budget was this frame's, spent where the command ran: one a frame
            }
            else if (widget->seeking)
            {
                const pyco::text::editor_t &editor = frame->document->editor;
                bool moved_on = find->open || editor.buffer.version != widget->seek_version || pyco::text::carets_placed_version(editor, frame->view->carets) != widget->seek_placed ||
                                _find_key(*find) != widget->seek_key || !find->query[0];
                widget->seeking = !moved_on && _seek_step(frame);
                if (widget->seeking)
                {
                    request_frame(frame->builder, 0.0f, frame->options.source);
                }
            }
            _code_find_synchronise(frame, false); // what a replace wrote, mapped before typing's follow reads the list
            _follow(frame);
            _room(frame);
        }

        // ---- the widget ----------------------------------------------------------------------

        // The first chord the view's keymap binds to a command, named as the person's keyboard types it: a tooltip
        // that names a key reads it from the table the keys are looked up in, so an app's own keymap is what it says.
        static const char *_chord_named(builder_t builder, const code_keymap_t &keymap, code_command_t command)
        {
            for (uint32_t index = 0; index < keymap.count; index++)
            {
                if (keymap.bindings[index].command == command)
                {
                    char label[64];
                    if (application::chord_label(keymap.bindings[index].key, keymap.bindings[index].modifiers, label, sizeof(label)))
                    {
                        return format(builder, "%s", label);
                    }
                }
            }
            return nullptr;
        }

        // "Next match (Enter, Cmd+G)": the widget's own key first, then the keymap's.
        static const char *_keyed(builder_t builder, const char *what, application::key_t key, uint32_t modifiers, const char *also)
        {
            char own[64];
            if (!application::chord_label(key, modifiers, own, sizeof(own)))
            {
                return what;
            }
            return also ? format(builder, "%s (%s, %s)", what, own, also) : format(builder, "%s (%s)", what, own);
        }

        static void _ask(_code_frame_t *frame, _code_find_action_t action)
        {
            _code_find_widget_state_t *widget = &frame->state->find_walk->widget;
            if (widget->action_count < PYCO_COUNT_OF(widget->actions))
            {
                widget->actions[widget->action_count++] = action;
            }
            request_frame(frame->builder, 0.0f, frame->options.source); // a frame at rest would hold the ask until something else moved
        }

        static bool _widget_action(builder_t builder, const char *icon, const char *label, const char *tooltip)
        {
            const shapes::figure_set_t &icons = builtin_icons();
            uint32_t index = 0;
            if (!icon_index(icons, icon, &index))
            {
                return button(builder, label, {.kind = button_kind_t::ghost, .width = 28.0f, .tooltip = tooltip});
            }
            return icon_button(builder, icons, index, label, {.kind = button_kind_t::ghost, .tooltip = tooltip});
        }

        // **The find widget** (floating on the right, never over the minimap): a raised box at
        // the view's top right, left of the minimap and the scrollbar, over the text. The fields shrink from their width
        // towards FIND_QUERY_MINIMUM where the view is narrow - by the widget's other controls as the last solve measured
        // them, a frame behind as everything the view sizes from its viewport is - and a view narrower still cuts the
        // widget's leading end, so close stays inside. What its keys and buttons ask that moves the caret or edits is
        // asked of the next frame's top (`_ask`); the toggles, the chevron and the fields' text are the view's own state
        // and change here.
        void _code_find_widget(_code_frame_t *frame, vector2_t viewport)
        {
            builder_t builder = frame->builder;
            code_find_t *find = &frame->view->find;
            const _code_find_walk_t *walk = frame->state->find_walk;
            const theme_t &tokens = *frame->tokens;
            const code_keymap_t &keymap = frame->options.keymap ? *frame->options.keymap : *code_default_keymap();
            source_t source = frame->options.source;
            uint64_t asked = _find_key(*find); // the question as the widget found it: one it changes is typing's to follow

            uint64_t widget_id = id(builder, "find");
            frame->state->find_walk->widget.widget_id = widget_id;
            element_result_t last_widget = element_result(builder, widget_id);
            element_result_t last_field = element_result(builder, child_id(child_id(widget_id, "query"), "##query"));
            float32_t query_width = FIND_QUERY_WIDTH;
            if (last_widget.present && last_field.present && last_widget.scale > 0.0f && last_field.scale > 0.0f && viewport.x > 0.0f)
            {
                float32_t others = last_widget.rectangle.width / last_widget.scale - last_field.rectangle.width / last_field.scale;
                // **Never more than half the view** while that leaves the fields their floor: the fields give way first,
                // and below their floor the widget hangs from the right edge, its leading end cut.
                float32_t room = viewport.x - frame->scrollbar_points - frame->minimap_points - 2.0f * FIND_WIDGET_MARGIN;
                query_width = clamp(minimum(room, viewport.x * 0.5f) - others, FIND_QUERY_MINIMUM, FIND_QUERY_WIDTH);
            }

            // The lane it hangs in: the shell's width less the scrollbar and the minimap, the widget at its end. Anonymous,
            // so the widget's id is the shell's child as the strip's was - and nothing that is not an item takes a press,
            // so the text beside the widget is the view's as before.
            box_t lane = {};
            lane.position = position_t::absolute;
            lane.width = grow();
            lane.direction = direction_t::row;
            lane.align_x = alignment_t::end;
            lane.padding = {points(FIND_WIDGET_MARGIN), points(FIND_WIDGET_MARGIN), points(frame->scrollbar_points + frame->minimap_points + FIND_WIDGET_MARGIN), points(0.0f)};
            lane.source = source;
            begin_box(builder, lane, source);

            // An item, so a press on its padding is the widget's and never a caret placed in the text under it.
            box_t shape = {};
            shape.id = "find";
            shape.direction = direction_t::column;
            shape.gap = points(FIND_STRIP_GAP);
            shape.padding = edges(6.0f, 4.0f);
            shape.style = {.fill = solid(tokens.background_raised),
                           .border = solid(tokens.border),
                           .border_width = pixels(1),
                           .corner_radius = corners(tokens.corner_radius),
                           .shadow = {.blur = points(FIND_WIDGET_SHADOW_BLUR), .offset = {0.0f, FIND_WIDGET_SHADOW_OFFSET}, .color = tokens.shadow}};
            shape.source = source;
            begin_item(builder, shape, {}, source);
            push_control_size(builder, control_size_t::small); // compact: a floating box, never a full-width bar

            begin_box(builder, {.id = "query", .direction = direction_t::row, .gap = points(FIND_STRIP_GAP), .align_y = alignment_t::center});
            // The chevron shows or hides the replace row, as the command does.
            if (_widget_action(builder, find->replace_mode ? "chevron-down" : "chevron-right", "##toggle replace", "Toggle Replace"))
            {
                find->replace_mode = !find->replace_mode;
            }
            // Enter, Shift+Enter and Escape are the field's however the keymap binds them: a single-line editor commits
            // and reverts with them, and here they walk the matches and close the widget. And the keymap's own find next
            // and previous - F3, Cmd+G - reach the field that has the keyboard only declared here. Declared and handed
            // back, the combo field's way, or they would route past the field to whatever is outside.
            chord_t reserved[3 + 8 + CODE_FIND_APP_TOGGLES] = {{application::key_t::enter, 0}, {application::key_t::enter, application::MODIFIER_SHIFT}, {application::key_t::escape, 0}};
            uint32_t reserved_count = 3;
            for (uint32_t index = 0; index < keymap.count && reserved_count < PYCO_COUNT_OF(reserved) - CODE_FIND_APP_TOGGLES; index++)
            {
                code_command_t command = keymap.bindings[index].command;
                if (command == code_command_t::find_next || command == code_command_t::find_previous || command == code_command_t::toggle_find_in_selection ||
                    command == code_command_t::toggle_find_regex)
                {
                    reserved[reserved_count++] = {keymap.bindings[index].key, keymap.bindings[index].modifiers};
                }
            }
            bool no_results = find->query[0] && !walk->matches.length && walk->complete; // a refused pattern among them: the danger border beside its words
            const char *in_selection_chord = _chord_named(builder, keymap, code_command_t::toggle_find_in_selection);
            const char *regex_chord = _chord_named(builder, keymap, code_command_t::toggle_find_regex);
            // The field's toggles, `text_field`'s door. Their chords are the keymap's - any binding of the command, a person's
            // own keymap's too - so the strip reads them below, and the toggles carry none of their own.
            field_toggle_t toggles[4 + CODE_FIND_APP_TOGGLES] = {
                {.id = "case", .letters = "Aa", .tooltip = "Match case", .on = find->match_case},
                {.id = "word", .letters = "ab", .tooltip = "Whole word", .on = find->whole_word},
                {.id = "regex", .letters = ".*", .tooltip = regex_chord ? format(builder, "Regular expression (%s)", regex_chord) : "Regular expression", .on = find->regex},
                {.id = "selection", .letters = "Sel", .tooltip = in_selection_chord ? format(builder, "Find in selection (%s)", in_selection_chord) : "Find in selection", .on = find->in_selection}};
            // **The app's own toggles** after the four, at most CODE_FIND_APP_TOGGLES: their chords reserved in the query and
            // named in their tooltips, as `text_field`'s are.
            uint32_t app_toggles = frame->options.find_toggles ? minimum(frame->options.find_toggle_count, CODE_FIND_APP_TOGGLES) : 0;
            _field_toggle_chords(builder, frame->options.find_toggles, app_toggles, reserved, &reserved_count, toggles + 4);
            _field_decorations_t decorations = {};
            decorations.invalid = no_results; // the danger border, beside "No results"
            decorations.toggles = toggles;    // inside the field's trailing edge, where two buttons beside it took the widget's width
            decorations.toggle_count = 4 + app_toggles;
            uint32_t search_icon = 0;
            if (icon_index(builtin_icons(), "search", &search_icon))
            {
                decorations.leading_set = &builtin_icons();
                decorations.leading_icon = search_icon;
            }
            _field_t field = _field_begin(builder, _label(builder, "##query", nullptr), query_width, 0.0f, decorations, source);
            _editing_options_t editing = {};
            editing.placeholder = "Find";
            editing.select_all_on_focus = true;
            editing.reserved = reserved;
            editing.reserved_count = reserved_count;
            editing.label = "Find";
            _editing_result_t typed = _editing(builder, "value", 0, find->query, sizeof(find->query), editing);
            _field_result_t options = _field_end(builder, field, decorations, source);
            if (options.toggled & 1u)
            {
                find->match_case = !find->match_case;
            }
            if (options.toggled & 2u)
            {
                find->whole_word = !find->whole_word;
            }
            if (options.toggled & 4u)
            {
                find->regex = !find->regex;
            }
            bool scope_toggled = (options.toggled & 8u) != 0;
            // The app's toggles pressed, or chorded in the query: theirs to flip, said through the event.
            frame->find_toggled = ((options.toggled >> 4) ^ _field_toggles_chorded(toggles + 4, app_toggles, typed.unhandled, typed.unhandled_count)) & ((1u << app_toggles) - 1u);
            uint64_t query_value = child_id(id(builder, "##query"), "value");
            if (find->_focus_query)
            {
                focus(builder, query_value);
                find->_focus_query = false;
            }
            for (uint32_t index = 0; index < typed.unhandled_count; index++)
            {
                const key_event_t &event = typed.unhandled[index];
                if (event.key == application::key_t::escape && event.modifiers == 0)
                {
                    _ask(frame, _code_find_action_t::close);
                    focus(builder, frame->id); // the keyboard goes back to the view, as a rename's does to its tree
                }
                else if (event.key == application::key_t::enter && (event.modifiers == 0 || event.modifiers == application::MODIFIER_SHIFT))
                {
                    _ask(frame, event.modifiers == 0 ? _code_find_action_t::next : _code_find_action_t::previous);
                }
                else
                {
                    bool app_chord = false;
                    for (uint32_t toggle = 0; toggle < app_toggles; toggle++)
                    {
                        const chord_t &chord = toggles[4 + toggle].chord;
                        app_chord = app_chord || (chord.key != application::key_t::none && chord.key == event.key && chord.modifiers == event.modifiers);
                    }
                    if (app_chord)
                    {
                        continue; // an app toggle's press, counted above
                    }
                    code_command_t command = _code_lookup(keymap, event.key, event.modifiers);
                    if (command == code_command_t::toggle_find_in_selection)
                    {
                        scope_toggled = !scope_toggled; // its chord in the field: the toggle's own press
                        continue;
                    }
                    if (command == code_command_t::toggle_find_regex)
                    {
                        find->regex = !find->regex; // the same, for the pattern's toggle
                        continue;
                    }
                    _ask(frame, command == code_command_t::find_previous ? _code_find_action_t::previous : _code_find_action_t::next);
                }
            }
            // Find in selection, pressed or chorded here: off, or on with the scope taken again from the selection at the
            // next frame's top (`_scope_keep`).
            if (scope_toggled)
            {
                if (find->in_selection)
                {
                    find->in_selection = false;
                }
                else
                {
                    _code_find_scope_again(frame);
                }
            }

            if (_find_key(*find) != asked && find->query[0])
            {
                frame->state->find_walk->widget.following = true; // typed, or a toggle pressed: the next top selects the nearest match
            }
            const char *count = nullptr;
            const char *notice = find->query[0] && walk->notice[0] ? walk->notice : nullptr;
            if (!find->query[0])
            {
                count = "";
            }
            else
            {
                // **The app's places counted with the text's matches** (`find_places`): the whole, and on a match the places
                // before it - each held to MAXIMUM_FIND_MATCHES, the count saying "+" where it was.
                bool places = _places_used(*frame);
                int32_t shown = walk->matches.length ? _code_find_shown(*frame->document, *frame->view, *walk) : -1;
                uint64_t earlier = 0;
                bool capped = false;
                uint64_t placed = places ? _places_counted(*frame, shown < 0 ? 0 : walk->matches.data[shown].begin, &earlier, &capped) : 0;
                uint64_t all = minimum((uint64_t)walk->matches.length + placed, (uint64_t)MAXIMUM_FIND_MATCHES);
                bool through = walk->complete && (!places || frame->options.find_places_complete);
                if (!all && find->replaced)
                {
                    count = format(builder, "%u replaced", find->replaced); // what a replace all left, in the count's place: the rows' width kept
                }
                else if (!all)
                {
                    count = through ? "No results" : "searching...";
                }
                else
                {
                    const char *more = through && !walk->overflowed && !capped && (uint64_t)walk->matches.length + placed <= MAXIMUM_FIND_MATCHES ? "" : "+";
                    uint64_t at = shown < 0 ? 0 : minimum((uint64_t)shown + 1 + earlier, all);
                    count = shown < 0 ? format(builder, "? of %llu%s", (unsigned long long)all, more) : format(builder, "%llu of %llu%s", (unsigned long long)at, (unsigned long long)all, more);
                }
            }
            // As wide as the longest it says while counting, at this size - so the arrows beside it hold still - and
            // what is longer ("No results", "searching...") is cut at its end.
            float32_t pixels = maximum(scale(builder), 0.001f);
            pyco::text::text_style_t counted = {};
            counted.face = face(builder);
            counted.pixel_size = font_size(builder) * pixels;
            float32_t count_width = pyco::text::measure(text_context(context(builder)), counted, string("999 of 999+")).x / pixels;
            if (notice)
            {
                // A refused pattern's words, or why replace all wrote nothing, in the count's place - wider than a count,
                // as far as three of them, and cut at its end past that; in the error's color.
                float32_t notice_width = minimum(pyco::text::measure(text_context(context(builder)), counted, string(notice)).x / pixels, 3.0f * count_width);
                text(builder, notice, {.truncate = pyco::text::truncate_t::end, .width = fixed(ceilf(notice_width) + 2.0f), .style = {.text = solid(theme(builder).error)}});
            }
            else
            {
                text_muted(builder, count, {.truncate = pyco::text::truncate_t::end, .width = fixed(ceilf(count_width) + 2.0f)});
                snprintf(frame->state->find_walk->widget.said_count, sizeof(frame->state->find_walk->widget.said_count), "%s", count);
                // What the app says of its places (a file too large to search, say), beside the count while they are used:
                // copied into the frame, bounded at a code point's start, and cut at its end past twice the count's width.
                const char *places_notice = _places_used(*frame) && frame->options.find_places_notice ? frame->options.find_places_notice : nullptr;
                if (places_notice && places_notice[0])
                {
                    const uint32_t kept = 160;
                    uint32_t length = (uint32_t)strnlen(places_notice, kept + 1);
                    if (length > kept)
                    {
                        // Longer than kept: every byte up to the cut is the string's own (its end lies past it), and the cut
                        // moves back over a sequence's continuation bytes, at most three, so no character is drawn by halves.
                        length = kept;
                        for (uint32_t back = 0; back < 3 && length > 0 && ((uint8_t)places_notice[length] & 0xc0) == 0x80; back++)
                        {
                            length--;
                        }
                    }
                    const char *said = format(builder, "%.*s", (int)length, places_notice);
                    float32_t said_width = minimum(pyco::text::measure(text_context(context(builder)), counted, string(said)).x / pixels, 2.0f * count_width);
                    text_muted(builder, said, {.truncate = pyco::text::truncate_t::end, .width = fixed(ceilf(said_width) + 2.0f)});
                }
            }
            const char *previous_tip = _keyed(builder, "Previous match", application::key_t::enter, application::MODIFIER_SHIFT, _chord_named(builder, keymap, code_command_t::find_previous));
            const char *next_tip = _keyed(builder, "Next match", application::key_t::enter, 0, _chord_named(builder, keymap, code_command_t::find_next));
            if (_widget_action(builder, "chevron-up", "##previous", previous_tip))
            {
                _ask(frame, _code_find_action_t::previous);
            }
            if (_widget_action(builder, "chevron-down", "##next", next_tip))
            {
                _ask(frame, _code_find_action_t::next);
            }
            if (_widget_action(builder, "x", "##close", _keyed(builder, "Close", application::key_t::escape, 0, nullptr)))
            {
                _ask(frame, _code_find_action_t::close);
                focus(builder, frame->id);
            }
            end_box(builder); // the query row

            if (find->replace_mode)
            {
                begin_box(builder, {.id = "replace", .direction = direction_t::row, .gap = points(FIND_STRIP_GAP), .align_y = alignment_t::center});
                // Under the query field, past the chevron's square: the two fields stand in one column.
                box(builder, {.width = fixed(control_height(builder)), .height = fixed(1.0f)});
                _field_decorations_t plain = {};
                _field_t replacement = _field_begin(builder, _label(builder, "##replacement", nullptr), query_width, 0.0f, plain, source);
                _editing_options_t value = {};
                value.placeholder = "Replace";
                value.label = "Replace";
                // The same two chords as the query field, for the same reason: in this row Enter
                // replaces the match and Escape closes the widget, and neither is what a
                // single-line editor would do with them (commit and revert).
                chord_t owned[] = {{application::key_t::enter, 0}, {application::key_t::escape, 0}};
                value.reserved = owned;
                value.reserved_count = PYCO_COUNT_OF(owned);
                _editing_result_t written = _editing(builder, "value", 0, find->replacement, sizeof(find->replacement), value);
                _field_end(builder, replacement, plain, source);
                for (uint32_t index = 0; index < written.unhandled_count; index++)
                {
                    if (written.unhandled[index].key == application::key_t::escape)
                    {
                        _ask(frame, _code_find_action_t::close);
                        focus(builder, frame->id);
                    }
                    else
                    {
                        _ask(frame, _code_find_action_t::replace);
                    }
                }
                if (button(builder, "Replace", {.kind = button_kind_t::secondary, .disabled = frame->read_only, .tooltip = _keyed(builder, "Replace", application::key_t::enter, 0, nullptr)}))
                {
                    _ask(frame, _code_find_action_t::replace);
                }
                if (button(builder, "Replace all", {.kind = button_kind_t::secondary, .disabled = frame->read_only}))
                {
                    _ask(frame, _code_find_action_t::replace_all);
                }
                end_box(builder);
            }
            pop_control_size(builder);
            end_box(builder); // the widget
            end_box(builder); // its lane
        }

        // ---- the question off the frame ------------------------------------------------------------

        bool code_find_question(const code_find_t &find, allocator_t *allocator, code_find_question_t *out)
        {
            *out = {};
            // The strip's query is a public array: its length bounded by it, and one filling it with no end refused, never
            // read on past it.
            size_t length = strnlen(find.query, sizeof(find.query));
            out->match_case = find.match_case;
            out->whole_word = find.whole_word;
            out->regex = find.regex;
            if (length == sizeof(find.query))
            {
                snprintf(out->reason, sizeof(out->reason), "%s", "the query has no end within the strip's room");
                return false;
            }
            memcpy(out->query, find.query, length);
            out->query[length] = 0;
            if (!length)
            {
                return false; // the strip finds nothing and says nothing
            }
            if (out->regex)
            {
                pyco::text::regex_error_t error = {};
                if (!pyco::text::regex_compile(string(out->query), _code_find_flags(out->match_case, out->whole_word), allocator, &out->pattern, &error))
                {
                    snprintf(out->reason, sizeof(out->reason), "%s", error.message[0] ? error.message : "the pattern was refused"); // the walk's words
                    return false;
                }
            }
            out->asked = true;
            return true;
        }

        // Where the next code point begins after `offset` in a string: the walk's step over an empty match, never landing
        // inside a sequence's bytes.
        static uint32_t _next_codepoint_in(string_t text, uint32_t offset)
        {
            uint32_t next = offset + 1;
            for (uint32_t step = 0; step < 3 && next < text.length && ((uint8_t)text.data[next] & 0xc0) == 0x80; step++)
            {
                next++;
            }
            return minimum(next, text.length);
        }

        uint32_t code_find_in(const code_find_question_t &question, pyco::text::regex_scratch_t *scratch, string_t text, uint32_t from, uint32_t to, pyco::text::match_span_t *matches, uint32_t capacity,
                              uint32_t *next)
        {
            uint32_t end = minimum(to, text.length);
            *next = maximum(from, end);
            if (!capacity || !matches)
            {
                *next = from;
                return 0;
            }
            if (!question.asked || !text.data || from >= end || (question.regex && !scratch))
            {
                return 0;
            }
            uint32_t written = 0;
            uint32_t at = from;
            if (!question.regex)
            {
                // The walk's literal: `find` with the toggles' options, `to` reaching a needle's length less one past the
                // window so a match begun in it is found whole, and the next sought from the match's end.
                // A public struct's array: its length bounded by it, so a question made by hand with no end in it reads
                // nothing past it - and finds nothing, as one with no query does.
                size_t length = strnlen(question.query, sizeof(question.query));
                if (!length || length == sizeof(question.query))
                {
                    return 0;
                }
                string_t needle = {question.query, (uint32_t)length};
                uint32_t reach = (uint32_t)minimum((uint64_t)text.length, (uint64_t)end + (uint64_t)(needle.length - 1u));
                pyco::text::find_options_t options = _find_options(question.match_case, question.whole_word, reach);
                while (at < end)
                {
                    uint32_t found = 0;
                    if (!pyco::text::find(text, needle, at, options, &found) || found >= end)
                    {
                        break;
                    }
                    if (written == capacity)
                    {
                        *next = at; // full: the next call finds this one first
                        return written;
                    }
                    matches[written++] = {found, found + needle.length};
                    at = found + needle.length;
                }
                *next = maximum(at, end); // past the window when its last match ran over it: the next window begins there
                return written;
            }
            // The walk's pattern: begun in the window, ending anywhere in the text, the next sought from its end or a code
            // point on from an empty one.
            pyco::text::find_options_t options = {};
            options.starts_before = end;
            while (at < end)
            {
                pyco::text::regex_match_t match = {};
                if (!pyco::text::regex_find(question.pattern, scratch, text, at, options, &match) || match.begin >= end)
                {
                    break;
                }
                if (written == capacity)
                {
                    *next = at;
                    return written;
                }
                matches[written++] = {match.begin, match.end};
                at = match.end > match.begin ? match.end : _next_codepoint_in(text, match.begin);
            }
            *next = maximum(at, end);
            return written;
        }

        void code_find_question_free(code_find_question_t *question)
        {
            pyco::text::regex_free(&question->pattern);
            *question = {};
        }
    } // namespace ui
} // namespace pyco
