// sources.cpp - the snapshot seam: a version of the text a source takes, and holds until it has
// said what it has to say about it.
//
// A source computes from a copy of the text at version V - on a worker, a second or two - and
// answers about V when the text is at W. A provider's answers are placed through a bridge
// begun at each send; this is that, for any source: git's diff, a session's history, a checker.
// The provider's sends are one source among them, so there is one way a version is kept.
//
// **What a version costs is its bridge**, and the editor keeps one live map however many are held
// (`text::begin_bridge`): so an edit costs nothing per range a source published, and what bounds
// a source is how many versions it may hold, not how much it said.

#include "internal.h"

namespace pyco
{
    namespace ui
    {
        // One counter for the process, as the editor's handles have (text/editor.cpp): a generation
        // names one source of one document, and a handle from another document never matches a slot
        // here.
        static atomic_int64_t g_source_generations;

        static uint32_t _next_generation()
        {
            uint32_t generation = 0;
            while (!generation) // 0 is no source: skipped when the counter comes round to it
            {
                generation = (uint32_t)(atomic_add(&g_source_generations, 1) + 1);
            }
            return generation;
        }

        static _code_source_slot_t *_slot(_code_document_t *state, code_source_t source)
        {
            if (!state || !source.generation || source.index >= state->sources.length)
            {
                return nullptr;
            }
            _code_source_slot_t *slot = &state->sources.data[source.index];
            return slot->generation == source.generation ? slot : nullptr;
        }

        const _code_source_slot_t *_code_source_slot(const code_document_t &document, code_source_t source) { return _slot(document._state, source); }

        code_source_t _code_source_add(_code_document_t *state, uint32_t limit)
        {
            if (!state->sources.allocator)
            {
                list_init(&state->sources, state->allocator, 4);
            }
            uint32_t index = 0;
            if (state->free_source)
            {
                index = state->free_source - 1;
                state->free_source = state->sources.data[index].next_free;
            }
            else
            {
                index = state->sources.length;
                if (!list_push(&state->sources, _code_source_slot_t{}))
                {
                    set_error("ui: the room for a code source was refused"); // {}: no source, which every door answers as one gone
                    return {};
                }
            }
            _code_source_slot_t *slot = &state->sources.data[index];
            *slot = {};
            list_init(&slot->versions, state->allocator, limit + 1);
            slot->limit = limit;
            slot->generation = _next_generation();
            return {index, slot->generation};
        }

        // Every version the slot holds let go - its bridge ended, unless the editor has gone and its
        // bridges with it - and the slot freed and zeroed.
        void _code_source_end(pyco::text::editor_t *editor, _code_document_t *state, code_source_t source)
        {
            _code_source_slot_t *slot = _slot(state, source);
            if (!slot)
            {
                return;
            }
            for (uint32_t index = 0; editor && index < slot->versions.length; index++)
            {
                pyco::text::end_bridge(editor, slot->versions.data[index].bridge);
            }
            list_free(&slot->versions);
            *slot = {}; // a free slot is zeroed
            slot->next_free = state->free_source;
            state->free_source = source.index + 1;
        }

        void _code_sources_free(_code_document_t *state)
        {
            for (uint32_t index = 0; index < state->sources.length; index++)
            {
                list_free(&state->sources.data[index].versions);
            }
            list_free(&state->sources);
            state->free_source = 0;
        }

        const _code_sent_t *_code_source_held(const code_document_t &document, code_source_t source, uint64_t version)
        {
            const _code_source_slot_t *slot = _slot(document._state, source);
            if (!slot || !version)
            {
                return nullptr;
            }
            for (uint32_t index = slot->versions.length; index; index--) // the newest first: that is what most answers are about
            {
                const _code_sent_t &sent = slot->versions.data[index - 1];
                if (sent.version == version)
                {
                    return pyco::text::bridge_held(document.editor, sent.bridge) ? &sent : nullptr;
                }
            }
            return nullptr;
        }

        void _code_source_release(code_document_t *document, code_source_t source, uint64_t oldest)
        {
            _code_source_slot_t *slot = _slot(document->_state, source);
            if (!slot)
            {
                return;
            }
            uint32_t kept = 0;
            for (uint32_t index = 0; index < slot->versions.length; index++)
            {
                _code_sent_t sent = slot->versions.data[index];
                if (sent.version < oldest || !pyco::text::bridge_held(document->editor, sent.bridge))
                {
                    pyco::text::end_bridge(&document->editor, sent.bridge);
                    continue;
                }
                slot->versions.data[kept++] = sent; // in the order taken: the bound ends the oldest first
            }
            slot->versions.length = kept;
        }

        // ---- the public calls ------------------------------------------------------------------------

        code_source_t add_code_source(code_document_t *document)
        {
            _code_document_t *state = _code_ensure(document, nullptr);
            return state ? _code_source_add(state, SOURCE_VERSIONS_HELD) : code_source_t{}; // refused: no source, said
        }

        void remove_code_source(code_document_t *document, code_source_t source) { _code_source_end(&document->editor, document->_state, source); }

        bool code_source_alive(const code_document_t &document, code_source_t source) { return _slot(document._state, source) != nullptr; }

        bool take_code_version(code_document_t *document, code_source_t source, uint64_t *version)
        {
            *version = 0;
            _code_source_slot_t *slot = _slot(document->_state, source); // a reader: a source alive was made with the state

            if (!slot)
            {
                return false;
            }
            const pyco::text::buffer_t &buffer = document->editor.buffer;
            *version = buffer.version;
            // The same version taken twice is one bridge.
            if (slot->versions.length && slot->versions.data[slot->versions.length - 1].version == buffer.version &&
                pyco::text::bridge_held(document->editor, slot->versions.data[slot->versions.length - 1].bridge))
            {
                return true;
            }
            // The record's room, then the bridge: each refusal is said where it is made, and takes
            // nothing.
            if (!list_reserve_more(&slot->versions, 1))
            {
                set_error("ui: take_code_version: the room to hold version %llu was refused", (unsigned long long)buffer.version);
                *version = 0;
                return false;
            }
            _code_sent_t sent = {};
            sent.version = buffer.version;
            sent.bridge = pyco::text::begin_bridge(&document->editor);
            if (!pyco::text::bridge_held(document->editor, sent.bridge))
            {
                *version = 0;
                return false;
            }
            sent.length = pyco::text::buffer_length(buffer);
            list_push(&slot->versions, sent);
            while (slot->versions.length > slot->limit)
            {
                pyco::text::end_bridge(&document->editor, slot->versions.data[0].bridge); // past the bound: an answer about it is that far gone
                list_remove_ordered(&slot->versions, 0);
            }
            return true;
        }

        bool take_code_snapshot(code_document_t *document, code_source_t source, allocator_t *allocator, code_snapshot_t *out)
        {
            *out = {};
            // The copy first: a refused one takes nothing, and error() says so. Then the
            // version kept - its bridge from this text to now - before the copy is handed on: an
            // answer may come back before the call that took it returns, as a synchronous provider's
            // does.
            const pyco::text::buffer_t &buffer = document->editor.buffer;
            if (!_slot(document->_state, source))
            {
                return false; // no source alive - none can be without the state - so no version to take
            }
            allocator_t *chosen = allocator ? allocator : document->_state->allocator;
            string_t text = pyco::text::buffer_text(buffer, 0, pyco::text::buffer_length(buffer), chosen);
            if (!text.data)
            {
                return false;
            }
            if (!take_code_version(document, source, &out->version))
            {
                free(chosen, (void *)text.data, (size_t)text.length + 1);
                return false;
            }
            out->text = text;
            out->allocator = chosen;
            return true;
        }

        void free_code_snapshot(code_snapshot_t *snapshot)
        {
            if (snapshot->text.data)
            {
                free(snapshot->allocator, (void *)snapshot->text.data, (size_t)snapshot->text.length + 1);
            }
            *snapshot = {};
        }

        bool publish_code_source(code_document_t *document, code_source_t source, uint64_t version)
        {
            _code_source_slot_t *slot = _slot(document->_state, source);
            if (!slot || !_code_source_held(*document, source, version)) // an older version than the last publish is not held: that publish let it go
            {
                return false;
            }
            slot->published = version;
            _code_source_release(document, source, version); // nothing it says from now on can be about an older one
            return true;
        }

        uint64_t code_source_published(const code_document_t &document, code_source_t source)
        {
            const _code_source_slot_t *slot = _slot(document._state, source);
            return slot && _code_source_held(document, source, slot->published) ? slot->published : 0;
        }

        bool code_source_offset(const code_document_t &document, code_source_t source, uint64_t version, uint32_t offset, pyco::text::map_side_t side, uint32_t *out)
        {
            const _code_sent_t *sent = _code_source_held(document, source, version);
            if (!sent)
            {
                return false;
            }
            uint32_t at = 0;
            if (!pyco::text::bridge_map(document.editor, sent->bridge, minimum(offset, sent->length), side, &at))
            {
                return false;
            }
            *out = minimum(at, pyco::text::buffer_length(document.editor.buffer));
            return true;
        }

        // ---- ranges of a version, read now ----------------------------------
        //
        // A change range and a styled range are the same thing to read: `begin, end` in bytes of the
        // version a source published for, sorted and apart. So one check at the publish, one search for
        // the first that can reach a window, and one walk placing each through the version's bridge.

        // The order is the contract a search stands on, so it is checked at the publish, once, rather
        // than trusted at every frame: a list out of order would be drawn wrong and say nothing.
        template <typename ranged_t>
        static bool _ranges_valid(const char *publisher, const ranged_t *ranges, uint32_t count, uint32_t length)
        {
            for (uint32_t index = 0; index < count; index++)
            {
                const ranged_t &range = ranges[index];
                if (range.end < range.begin || range.end > length || (index && range.begin < ranges[index - 1].end))
                {
                    set_error("ui: %s: range %u is [%u, %u) after one ending at %u, in a text of %u bytes: ranges must be sorted, not overlapping and inside the version's text", publisher, index,
                              range.begin, range.end, index ? ranges[index - 1].end : 0u, length);
                    return false;
                }
            }
            return true;
        }

        // The first that can reach a window beginning at `from` now: one ending before where `from`
        // was, then, ends before it now - a bridge never carries a place back past where it came from.
        // An empty one exactly there may still be at it, so it is kept.
        template <typename ranged_t>
        static bool _ranges_first(const pyco::text::editor_t &editor, const _code_sent_t &sent, const ranged_t *ranges, uint32_t count, uint32_t from, uint32_t *index)
        {
            uint32_t then = 0;
            if (!pyco::text::bridge_unmap(editor, sent.bridge, from, &then))
            {
                return false;
            }
            uint32_t low = 0;
            uint32_t high = count;
            while (low < high)
            {
                uint32_t middle = low + (high - low) / 2;
                if (ranges[middle].end < then)
                {
                    low = middle + 1;
                }
                else
                {
                    high = middle;
                }
            }
            *index = low;
            return true;
        }

        // The next range placed now, from `*index` on: an empty one at its place before any text
        // written there since, the others through `map_range` - and false once one begins at or past
        // `until`, which every one after it does too. A range deleted since is passed, and so is every
        // range up to the last byte then put where it collapsed: one search past them, never a walk
        // (the token layers' rule).
        template <typename ranged_t>
        static bool _ranges_next(const pyco::text::editor_t &editor, const _code_sent_t &sent, const ranged_t *ranges, uint32_t count, uint32_t until, uint32_t *index, uint32_t *at, uint32_t *from,
                                 uint32_t *to)
        {
            uint32_t length = pyco::text::buffer_length(editor.buffer);
            while (*index < count)
            {
                const ranged_t &range = ranges[*index];
                *at = (*index)++;
                uint32_t begin = range.begin;
                uint32_t end = range.end;
                if (begin == end)
                {
                    pyco::text::bridge_map(editor, sent.bridge, begin, pyco::text::map_side_t::before, &begin);
                    end = begin;
                }
                else if (!pyco::text::bridge_map_range(editor, sent.bridge, &begin, &end))
                {
                    uint32_t reach = 0;
                    if (pyco::text::bridge_last_at(editor, sent.bridge, end, pyco::text::map_side_t::before, &reach))
                    {
                        uint32_t top = count;
                        while (*index < top)
                        {
                            uint32_t middle = *index + (top - *index) / 2;
                            if (ranges[middle].end <= reach) // the ends rise with the begins: ranges in order and apart
                            {
                                *index = middle + 1;
                            }
                            else
                            {
                                top = middle;
                            }
                        }
                    }
                    continue;
                }
                begin = minimum(begin, length);
                end = minimum(end, length);
                if (begin >= until)
                {
                    *index = count; // it begins past the window, and every one after it does too
                    return false;
                }
                *from = begin;
                *to = end;
                return true;
            }
            return false;
        }

        // The offset a window of lines ends before: the next line's start, or past the text's end for
        // the last - so an empty range at the very end is still on the last line.
        static uint32_t _lines_until(const pyco::text::buffer_t &buffer, uint32_t last_line)
        {
            return last_line + 1 < pyco::text::buffer_line_count(buffer) ? pyco::text::buffer_line_offset(buffer, last_line + 1) : pyco::text::buffer_length(buffer) + 1;
        }

        // ---- change ranges ------------------------------------------------------

        bool publish_code_changes(code_document_t *document, code_source_t source, uint64_t version, const code_change_range_t *ranges, uint32_t count)
        {
            _code_source_slot_t *slot = _slot(document->_state, source);
            const _code_sent_t *sent = slot ? _code_source_held(*document, source, version) : nullptr;
            if (!sent || (count && !ranges))
            {
                return false; // a stale source, or a version it does not hold: nothing it says can be placed
            }
            if (!_ranges_valid("publish_code_changes", ranges, count, sent->length))
            {
                return false;
            }
            bool painted = false;
            for (uint32_t index = 0; index < count; index++)
            {
                painted = painted || ranges[index].paint.kind != paint_kind_t::unset;
            }
            publish_code_source(document, source, version);
            slot->changes = ranges;
            slot->change_count = count;
            slot->changes_version = version;
            slot->changes_painted = painted;
            return true;
        }

        void make_code_changes(const pyco::text::diff_t &diff, allocator_t *allocator, list_t<code_change_range_t> *out, paint_t paint)
        {
            list_init(out, allocator, diff.hunks.length ? diff.hunks.length : 1);
            for (uint32_t index = 0; index < diff.hunks.length; index++)
            {
                const pyco::text::diff_range_t &hunk = diff.hunks.data[index];
                code_change_t kind = hunk.old_begin == hunk.old_end ? code_change_t::added : hunk.new_begin == hunk.new_end ? code_change_t::removed
                                                                                                                            : code_change_t::modified;
                list_push(out, code_change_range_t{hunk.new_begin, hunk.new_end, kind, paint}); // a removal's new side is already empty, at the line after
            }
        }

        bool _code_changes_begin(const code_document_t &document, code_source_t source, uint32_t first_line, uint32_t last_line, _code_change_walk_t *walk)
        {
            *walk = {};
            const _code_source_slot_t *slot = _slot(document._state, source);
            const _code_sent_t *sent = slot && slot->change_count ? _code_source_held(document, source, slot->changes_version) : nullptr;
            if (!sent || !_ranges_first(document.editor, *sent, slot->changes, slot->change_count, pyco::text::buffer_line_offset(document.editor.buffer, first_line), &walk->index))
            {
                return false; // nothing published, or published for a version let go: drawn as nothing
            }
            walk->slot = slot;
            walk->sent = sent;
            walk->first_line = first_line;
            walk->last_line = last_line;
            walk->until = _lines_until(document.editor.buffer, last_line);
            return true;
        }

        bool _code_changes_next(const code_document_t &document, _code_change_walk_t *walk, _code_change_place_t *out)
        {
            const pyco::text::buffer_t &buffer = document.editor.buffer;
            const _code_source_slot_t *slot = walk->slot;
            uint32_t at = 0;
            uint32_t from = 0;
            uint32_t to = 0;
            while (slot && _ranges_next(document.editor, *walk->sent, slot->changes, slot->change_count, walk->until, &walk->index, &at, &from, &to))
            {
                const code_change_range_t &range = slot->changes[at];
                // A wedge is on the line its place is the start of; a bar on the lines its bytes are on.
                uint32_t first = 0;
                uint32_t last = 0;
                if (from == to)
                {
                    first = pyco::text::buffer_line_of(buffer, from);
                    last = first;
                }
                else
                {
                    _code_diagnostic_lines(buffer, from, to, &first, &last);
                }
                if (last < walk->first_line || range.kind == code_change_t::none)
                {
                    continue;
                }
                *out = {first, last, range.kind, range.paint};
                return true;
            }
            return false;
        }

        // ---- range styles ---------------------------------------------------------

        bool publish_code_styles(code_document_t *document, code_source_t source, uint64_t version, const code_style_range_t *ranges, uint32_t count)
        {
            _code_source_slot_t *slot = _slot(document->_state, source);
            const _code_sent_t *sent = slot ? _code_source_held(*document, source, version) : nullptr;
            if (!sent || (count && !ranges) || !_ranges_valid("publish_code_styles", ranges, count, sent->length))
            {
                return false;
            }
            publish_code_source(document, source, version);
            slot->styles = ranges;
            slot->style_count = count;
            slot->styles_version = version;
            return true;
        }

        bool _code_styles_begin(const code_document_t &document, code_source_t source, uint32_t begin, uint32_t end, _code_style_walk_t *walk)
        {
            *walk = {};
            const _code_source_slot_t *slot = _slot(document._state, source);
            const _code_sent_t *sent = slot && slot->style_count ? _code_source_held(document, source, slot->styles_version) : nullptr;
            if (!sent || !_ranges_first(document.editor, *sent, slot->styles, slot->style_count, begin, &walk->index))
            {
                return false;
            }
            walk->slot = slot;
            walk->sent = sent;
            walk->begin = begin;
            walk->until = end;
            return true;
        }

        bool _code_styles_next(const code_document_t &document, _code_style_walk_t *walk, uint32_t *from, uint32_t *to, const code_range_style_t **style)
        {
            const _code_source_slot_t *slot = walk->slot;
            uint32_t at = 0;
            while (slot && _ranges_next(document.editor, *walk->sent, slot->styles, slot->style_count, walk->until, &walk->index, &at, from, to))
            {
                if (*to <= *from)
                {
                    continue; // nothing to paint
                }
                *style = &slot->styles[at].style;
                return true;
            }
            return false;
        }

        bool _code_change_on(const code_document_t &document, const code_source_t *sources, uint32_t source_count, uint32_t line, _code_change_place_t *out)
        {
            for (uint32_t index = 0; index < source_count; index++)
            {
                _code_change_walk_t walk = {};
                if (_code_changes_begin(document, sources[index], line, line, &walk) && _code_changes_next(document, &walk, out))
                {
                    return true; // the first listed that covers it: a history mode over git's diff
                }
            }
            return false;
        }

        bool code_change_at(const code_document_t &document, const code_source_t *sources, uint32_t source_count, uint32_t line, code_change_at_t *out)
        {
            for (uint32_t index = 0; sources && index < source_count; index++)
            {
                _code_change_place_t place = {};
                if (_code_change_on(document, &sources[index], 1, line, &place))
                {
                    if (out)
                    {
                        *out = {place.first_line, place.last_line, place.kind, place.paint, sources[index]};
                    }
                    return true; // the first listed that covers it, as the bar draws it
                }
            }
            return false;
        }

        bool _code_changes_lane(const code_document_t &document, const code_source_t *sources, uint32_t source_count, const theme_t &tokens)
        {
            bool themed = tokens.editor.change_added.a > 0.0f || tokens.editor.change_modified.a > 0.0f || tokens.editor.change_removed.a > 0.0f;
            for (uint32_t index = 0; index < source_count; index++)
            {
                const _code_source_slot_t *slot = _slot(document._state, sources[index]);
                if (slot && (themed || slot->changes_painted))
                {
                    return true;
                }
            }
            return false; // nothing listed could draw a color: a column of nothing would be noise
        }

        paint_t _code_change_paint(const theme_t &tokens, const _code_change_place_t &change)
        {
            if (change.paint.kind != paint_kind_t::unset)
            {
                return change.paint;
            }
            color_t color = change.kind == code_change_t::added      ? tokens.editor.change_added
                            : change.kind == code_change_t::modified ? tokens.editor.change_modified
                                                                     : tokens.editor.change_removed;
            return color.a > 0.0f ? solid(color) : paint_t{};
        }
    } // namespace ui
} // namespace pyco
