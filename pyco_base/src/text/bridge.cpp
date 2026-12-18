// bridge.cpp - a version of the text, mapped to now. What an answer about an
// older text is placed through: kept at every command's end, as the marks are, so it never runs
// out and no journal is read.
//
// **Exact, by being the same function.** For one record and one side `map_offset` is identity in
// front of the record, one place across the stretch it deleted, and a shift behind it - three
// pieces - and a function made of pieces that each shift or collapse, composed with another such,
// is another such. So a map from a version to now is a sorted list of pieces, adjacent equal ones
// merged, and what it answers is what folding `map_offset` over every record since answers: not an
// approximation of it, the function itself. The collapse a summary would make - "the stretch
// [a, b) became n bytes" - is not used, because it is not that function: delete [10, 20), insert
// two bytes at 10, and 20 `before` is 10 record by record and 12 by the summary.
//
// **Composed where a record acts, a run at a time.** A record changes a map only from where it
// acts on; in front of that the map is what it was. In a run going up - each record at or past
// where the one before it ended - each one acts above everything before it, so composed after
// them it touches only the tail of what they map to; in a run going down, composed in front of
// the ones after it, it touches only the tail of what they take. Either order is the same function
// - composition does not care how it is bracketed - so a batch that changes direction, or comes in
// any order at all, is answered exactly, and the run decides only what it costs: a run's records
// in their count, and the run onto the map in the map's pieces. No rule about touching records -
// `_map_positions`' - is needed a second time here, because none decides an answer.
#include "internal.h"

namespace pyco
{
    namespace text
    {
        static constexpr int64_t _BRIDGE_END = INT64_MAX; // the last piece runs to here

        // A piece that continues the one before it - the same shift or the same place - is that
        // piece: a map stays as short as what it says.
        static void _push(list_t<_bridge_piece_t> *pieces, _bridge_piece_t piece)
        {
            if (pieces->length)
            {
                const _bridge_piece_t &last = *list_last(pieces);
                if (last.constant == piece.constant && last.value == piece.value)
                {
                    return;
                }
            }
            list_push(pieces, piece);
        }

        static void _identity(list_t<_bridge_piece_t> *pieces)
        {
            list_clear(pieces);
            list_push(pieces, _bridge_piece_t{0, 0, false});
        }

        // The piece an offset is in: the last one starting at or before it. A list nothing was ever
        // written to is the identity.
        static _bridge_piece_t _piece_at(const list_t<_bridge_piece_t> &pieces, int64_t offset)
        {
            if (!pieces.length)
            {
                return {0, 0, false};
            }
            uint32_t low = 1;
            uint32_t high = pieces.length;
            while (low < high)
            {
                uint32_t middle = low + (high - low) / 2;
                if (pieces.data[middle].start <= offset)
                {
                    low = middle + 1;
                }
                else
                {
                    high = middle;
                }
            }
            return pieces.data[low - 1]; // the first piece answers for everything in front of it too
        }

        static int64_t _apply(const _bridge_piece_t &piece, int64_t offset) { return piece.constant ? piece.value : offset + piece.value; }

        // `outer` after `inner`, into `out`: inner's pieces in order, each split where its outputs
        // cross from one of outer's pieces into the next. Every map is monotone - a later offset
        // never maps in front of an earlier one - so the outer piece reached only moves forward, and
        // the pass is the two lists' lengths.
        // Its room had first: an inner piece is cut where its outputs cross into the next
        // outer piece, and each outer piece is crossed into once, so the result holds at most both
        // lists' pieces and the identity - and false, nothing pushed, when that room is refused.
        static bool _compose(const list_t<_bridge_piece_t> &outer, const list_t<_bridge_piece_t> &inner, list_t<_bridge_piece_t> *out)
        {
            list_clear(out);
            if (!list_reserve(out, (uint32_t)minimum<uint64_t>((uint64_t)outer.length + inner.length + 1, UINT32_MAX)))
            {
                return false;
            }
            if (!inner.length)
            {
                for (uint32_t index = 0; index < outer.length; index++)
                {
                    _push(out, outer.data[index]);
                }
                if (!out->length)
                {
                    _identity(out);
                }
                return true;
            }
            _bridge_piece_t identity = {0, 0, false};
            const _bridge_piece_t *pieces = outer.length ? outer.data : &identity;
            uint32_t count = outer.length ? outer.length : 1u;
            // The outer piece the first output is in, searched for: a composition that starts high
            // in a long map - a record's tail onto it - pays for the pieces it reaches, not for the
            // ones in front of them.
            int64_t start = _apply(inner.data[0], inner.data[0].start);
            uint32_t low = 1;
            uint32_t high = count;
            while (low < high)
            {
                uint32_t middle = low + (high - low) / 2;
                if (pieces[middle].start <= start)
                {
                    low = middle + 1;
                }
                else
                {
                    high = middle;
                }
            }
            uint32_t at = low - 1;
            for (uint32_t index = 0; index < inner.length; index++)
            {
                const _bridge_piece_t &piece = inner.data[index];
                int64_t end = index + 1 < inner.length ? inner.data[index + 1].start : _BRIDGE_END;
                int64_t first = _apply(piece, piece.start);
                while (at + 1 < count && pieces[at + 1].start <= first)
                {
                    at++;
                }
                if (piece.constant)
                {
                    const _bridge_piece_t &where = pieces[at];
                    _push(out, {piece.start, _apply(where, piece.value), true});
                    continue;
                }
                int64_t from = piece.start;
                for (;;)
                {
                    const _bridge_piece_t &where = pieces[at];
                    _push(out, {from, where.constant ? where.value : piece.value + where.value, where.constant});
                    int64_t limit = at + 1 < count ? pieces[at + 1].start - piece.value : _BRIDGE_END; // the first input whose output reaches the next outer piece
                    if (limit >= end)
                    {
                        break;
                    }
                    from = limit;
                    at++;
                }
            }
            return true;
        }

        // One record as pieces - `map_offset`'s four cases in three: identity in front of it, the
        // place the stretch it deleted collapses to, and a shift by what it added and took behind it.
        // A position exactly where the record began is in the collapsed stretch on its side, or, for
        // an insertion, in front of it (`before`) or behind it (`after`).
        static bool _record_forward(const edit_record_t &record, map_side_t side, list_t<_bridge_piece_t> *out)
        {
            int64_t offset = record.offset;
            int64_t removed = record.removed_length;
            int64_t inserted = record.inserted_length;
            bool before = side == map_side_t::before;
            int64_t collapse = removed ? offset : (before ? offset + 1 : offset); // where the collapsed stretch begins
            int64_t behind = offset + removed + (!removed && before ? 1 : 0);     // where the shift begins
            int64_t place = before ? offset : offset + inserted;                  // where the stretch collapses to
            list_clear(out);
            if (!list_reserve(out, 3)) // three pieces at most, had first
            {
                return false;
            }
            if (collapse > 0)
            {
                _push(out, {0, 0, false});
            }
            if (behind > collapse)
            {
                _push(out, {collapse, place, true});
            }
            _push(out, {behind, inserted - removed, false});
            return true;
        }

        // ... and back, `unmap_offset`'s three cases: in front of it, where it was; inside what it
        // inserted, no preimage, and the edit's own offset the nearest place that existed; behind
        // it, shifted back.
        static bool _record_back(const edit_record_t &record, list_t<_bridge_piece_t> *out)
        {
            int64_t offset = record.offset;
            int64_t inserted = record.inserted_length;
            list_clear(out);
            if (!list_reserve(out, 3)) // three pieces at most, had first
            {
                return false;
            }
            if (offset > 0)
            {
                _push(out, {0, 0, false});
            }
            if (inserted)
            {
                _push(out, {offset, offset, true});
            }
            _push(out, {offset + inserted, (int64_t)record.removed_length - inserted, false});
            return true;
        }

        // Where a map begins to be other than the identity: its first piece, or the second when the
        // first is the identity in front of it.
        static int64_t _acts_from(const list_t<_bridge_piece_t> &map) { return map.length > 1 && !map.data[0].constant && !map.data[0].value ? map.data[1].start : 0; }

        static bool _splice(list_t<_bridge_piece_t> *map, uint32_t kept, const list_t<_bridge_piece_t> &tail)
        {
            if (!list_reserve(map, (uint32_t)minimum<uint64_t>((uint64_t)kept + tail.length, UINT32_MAX))) // before a piece is cut
            {
                return false;
            }
            map->length = kept;
            for (uint32_t index = 0; index < tail.length; index++)
            {
                _push(map, tail.data[index]);
            }
            return true;
        }

        // `map` := `record` after `map`. Only the pieces whose outputs reach where the record acts
        // can change - every map is monotone, so they are a tail - and the rest are kept as they are.
        static bool _then(list_t<_bridge_piece_t> *map, const list_t<_bridge_piece_t> &record, list_t<_bridge_piece_t> *scratch)
        {
            int64_t acts = _acts_from(record);
            uint32_t from = map->length;
            while (from > 1 && _apply(map->data[from - 1], map->data[from - 1].start) >= acts)
            {
                from--;
            }
            from = from ? from - 1 : 0; // the piece that may straddle it is composed too
            list_t<_bridge_piece_t> tail = *map;
            tail.data += from;
            tail.length -= from;
            return _compose(record, tail, scratch) && _splice(map, from, *scratch);
        }

        // `map` := `map` after `record`. In front of where the record acts it is the identity, so
        // the map's own pieces stand there; from there on, the map composed onto the record's tail.
        static bool _before(list_t<_bridge_piece_t> *map, const list_t<_bridge_piece_t> &record, list_t<_bridge_piece_t> *scratch)
        {
            int64_t acts = _acts_from(record);
            list_t<_bridge_piece_t> tail = record;
            uint32_t skip = record.length > 1 && acts ? 1u : 0u;
            tail.data += skip;
            tail.length -= skip;
            if (!_compose(*map, tail, scratch))
            {
                return false;
            }
            uint32_t kept = 0; // the pieces beginning in front of it, searched for
            uint32_t high = map->length;
            while (kept < high)
            {
                uint32_t middle = kept + (high - kept) / 2;
                if (map->data[middle].start < acts)
                {
                    kept = middle + 1;
                }
                else
                {
                    high = middle;
                }
            }
            return _splice(map, kept, *scratch);
        }

        static bool _record_map(const edit_record_t &record, bool back, map_side_t side, list_t<_bridge_piece_t> *out)
        {
            return back ? _record_back(record, out) : _record_forward(record, side, out);
        }

        // One run's map, into `out`: up - forward, each record after the ones before it; back, each
        // one undone first - or down, the same from its far end. Each step touches the tail it acts
        // on, so the run costs its records.
        static bool _run_map(const edit_record_t *records, uint32_t count, bool down, bool back, map_side_t side, list_t<_bridge_piece_t> *out, list_t<_bridge_piece_t> *record, list_t<_bridge_piece_t> *scratch)
        {
            _identity(out);
            for (uint32_t step = 0; step < count; step++)
            {
                uint32_t index = down ? count - 1 - step : step;
                if (!_record_map(records[index], back, side, record))
                {
                    return false;
                }
                bool composed = down == back ? _then(out, *record, scratch) : _before(out, *record, scratch); // forward going up and back going down, or forward going down and back going up
                if (!composed)
                {
                    return false;
                }
            }
            return true;
        }

        static void _swap(list_t<_bridge_piece_t> *first, list_t<_bridge_piece_t> *second)
        {
            list_t<_bridge_piece_t> held = *first;
            *first = *second;
            *second = held;
        }

        void _bridge_map_init(_bridge_map_t *map, allocator_t *allocator)
        {
            *map = {};
            list_init(&map->before, allocator, 4);
            list_init(&map->after, allocator, 4);
            list_init(&map->back, allocator, 4);
            _identity(&map->before);
            _identity(&map->after);
            _identity(&map->back);
        }

        void _bridge_map_free(_bridge_map_t *map)
        {
            list_free(&map->before);
            list_free(&map->after);
            list_free(&map->back);
            *map = {};
        }

        bool _bridge_map_add(_bridge_map_t *map, const edit_record_t *records, uint32_t count, allocator_t *scratch)
        {
            if (!count)
            {
                return true;
            }
            allocator_t *kept = map->before.allocator ? map->before.allocator : scratch;
            list_t<_bridge_piece_t> run = {};
            list_t<_bridge_piece_t> record = {};
            list_t<_bridge_piece_t> step = {};
            list_t<_bridge_piece_t> composed = {};
            list_init(&run, scratch, 16);
            list_init(&record, scratch, 4);
            list_init(&step, scratch, 16);
            list_init(&composed, kept, 16);
            uint32_t first = 0;
            bool held = true;
            while (held && first < count)
            {
                // The longest run from here one way: up while each record begins at or past the one
                // before it, down while each begins in front of it. Only the cost hangs on it.
                uint32_t last = first + 1;
                bool down = last < count && records[last].offset < records[first].offset;
                while (last < count && (down ? records[last].offset < records[last - 1].offset : records[last].offset >= records[last - 1].offset))
                {
                    last++;
                }
                list_t<_bridge_piece_t> *maps[3] = {&map->before, &map->after, &map->back};
                for (uint32_t which = 0; held && which < 3; which++)
                {
                    bool back = which == 2;
                    held = _run_map(records + first, last - first, down, back, which == 1 ? map_side_t::after : map_side_t::before, &run, &record, &step) &&
                           (back ? _compose(*maps[which], run, &composed) : _compose(run, *maps[which], &composed)); // back: now back to the run's start, then on back
                    if (held)
                    {
                        _swap(maps[which], &composed);
                    }
                }
                first = last;
            }
            list_free(&run);
            list_free(&record);
            list_free(&step);
            list_free(&composed);
            return held;
        }

        int64_t _bridge_forward(const _bridge_map_t &map, uint32_t offset, map_side_t side)
        {
            const list_t<_bridge_piece_t> &pieces = side == map_side_t::before ? map.before : map.after;
            return _apply(_piece_at(pieces, offset), offset);
        }

        int64_t _bridge_backward(const _bridge_map_t &map, uint32_t offset, bool *exact)
        {
            _bridge_piece_t piece = _piece_at(map.back, offset);
            if (exact)
            {
                *exact = !piece.constant;
            }
            return _apply(piece, offset);
        }

        // The last input a list of pieces puts at or before `offset`: the last piece whose first output
        // is - the outputs never go back, so a search finds it - and in it, the last input before the
        // next piece that a shift keeps at or before `offset`, or the whole of it when it is a place.
        static bool _last_in(const list_t<_bridge_piece_t> &pieces, int64_t offset, int64_t *out)
        {
            if (!pieces.length)
            {
                *out = offset; // the identity
                return offset >= 0;
            }
            uint32_t low = 0;
            uint32_t high = pieces.length;
            while (low < high)
            {
                uint32_t middle = low + (high - low) / 2;
                if (_apply(pieces.data[middle], pieces.data[middle].start) <= offset)
                {
                    low = middle + 1;
                }
                else
                {
                    high = middle;
                }
            }
            if (!low)
            {
                return false; // even the first input is put past it
            }
            const _bridge_piece_t &piece = pieces.data[low - 1];
            int64_t end = low < pieces.length ? pieces.data[low].start : _BRIDGE_END;
            *out = piece.constant ? end - 1 : minimum(end - 1, offset - piece.value); // a place is never the last piece: one ends every record
            return true;
        }

        bool _bridge_last(const _bridge_map_t &map, int64_t offset, map_side_t side, int64_t *out) { return _last_in(side == map_side_t::before ? map.before : map.after, offset, out); }

        static bool _is_identity(const _bridge_map_t &map)
        {
            return map.before.length <= 1 && map.after.length <= 1 && map.back.length <= 1 && _piece_at(map.before, 0).value == 0 && !_piece_at(map.before, 0).constant &&
                   _piece_at(map.after, 0).value == 0 && !_piece_at(map.after, 0).constant && _piece_at(map.back, 0).value == 0 && !_piece_at(map.back, 0).constant;
        }

        // ---- the editor's ----------------------------------------------------------------------

        static _bridge_slot_t *_bridge(editor_t *editor, bridge_t bridge)
        {
            if (!editor || !bridge.generation || bridge.index >= editor->_bridges.length)
            {
                return nullptr;
            }
            _bridge_slot_t *slot = &editor->_bridges.data[bridge.index];
            return slot->generation == bridge.generation ? slot : nullptr;
        }

        static const _bridge_slot_t *_bridge(const editor_t &editor, bridge_t bridge)
        {
            if (!bridge.generation || bridge.index >= editor._bridges.length)
            {
                return nullptr;
            }
            const _bridge_slot_t *slot = &editor._bridges.data[bridge.index];
            return slot->generation == bridge.generation ? slot : nullptr;
        }

        // The live map folded into every bridge held - each one's frozen part followed by it - and
        // begun again from the identity: what a bridge begun now starts from, and the only time a
        // bridge's own pieces are written.
        // **A bridge refused room is ended**: the live map is every bridge's, so a fold
        // refused part way leaves no bridge it can be trusted for, and every one is ended - its
        // answers false, as for a bridge that has fallen off - and said. The edit it followed stands.
        static void _bridges_refused(editor_t *editor, const char *where)
        {
            set_error("%s: the room to carry the bridges through an edit was refused: every bridge is ended", where);
            _bridges_end(editor);
        }

        static void _freeze(editor_t *editor)
        {
            if (_is_identity(editor->_live))
            {
                return;
            }
            list_t<_bridge_piece_t> composed = {};
            list_init(&composed, editor->allocator);
            bool held = true;
            for (uint32_t index = 0; held && index < editor->_bridges.length; index++)
            {
                _bridge_slot_t *slot = &editor->_bridges.data[index];
                if (!slot->generation)
                {
                    continue;
                }
                held = _compose(editor->_live.before, slot->frozen.before, &composed);
                if (held)
                {
                    _swap(&slot->frozen.before, &composed);
                    held = _compose(editor->_live.after, slot->frozen.after, &composed);
                }
                if (held)
                {
                    _swap(&slot->frozen.after, &composed);
                    held = _compose(slot->frozen.back, editor->_live.back, &composed);
                }
                if (held)
                {
                    _swap(&slot->frozen.back, &composed);
                }
            }
            list_free(&composed);
            if (!held)
            {
                _bridges_refused(editor, "begin_bridge"); // the live map goes back to the identity with the last of them
                return;
            }
            _identity(&editor->_live.before);
            _identity(&editor->_live.after);
            _identity(&editor->_live.back);
        }

        static void _bridge_free(editor_t *editor, uint32_t index)
        {
            _bridge_slot_t *slot = &editor->_bridges.data[index];
            _bridge_map_free(&slot->frozen);
            *slot = {}; // a free slot is zeroed
            slot->next_free = editor->_free_bridge;
            editor->_free_bridge = index + 1;
            editor->_bridge_count--;
            if (!editor->_bridge_count)
            {
                _bridge_map_free(&editor->_live); // nothing listens: the live map goes back to the identity and costs nothing
                _bridge_map_init(&editor->_live, editor->allocator);
            }
        }

        bridge_t begin_bridge(editor_t *editor)
        {
            if (!editor || !editor->allocator)
            {
                return {};
            }
            if (!editor->_live.before.allocator)
            {
                _bridge_map_init(&editor->_live, editor->allocator);
            }
            _freeze(editor);
            uint32_t index = 0;
            if (editor->_free_bridge)
            {
                index = editor->_free_bridge - 1;
                editor->_free_bridge = editor->_bridges.data[index].next_free;
            }
            else
            {
                index = editor->_bridges.length;
                if (!list_push(&editor->_bridges, _bridge_slot_t{}))
                {
                    set_error("begin_bridge: the room for bridge %u was refused", index + 1);
                    return {};
                }
            }
            _bridge_slot_t *slot = &editor->_bridges.data[index];
            *slot = {};
            _bridge_map_init(&slot->frozen, editor->allocator);
            slot->generation = _next_generation();
            editor->_bridge_count++;
            return {index, slot->generation};
        }

        bool bridge_held(const editor_t &editor, bridge_t bridge) { return _bridge(editor, bridge) != nullptr; }

        bool bridge_map(const editor_t &editor, bridge_t bridge, uint32_t offset, map_side_t side, uint32_t *out)
        {
            const _bridge_slot_t *slot = _bridge(editor, bridge);
            if (!slot || !out)
            {
                return false;
            }
            int64_t frozen = _bridge_forward(slot->frozen, offset, side); // to the last freeze, then on to now
            *out = (uint32_t)_apply(_piece_at(side == map_side_t::before ? editor._live.before : editor._live.after, frozen), frozen);
            return true;
        }

        bool bridge_map_range(const editor_t &editor, bridge_t bridge, uint32_t *begin, uint32_t *end)
        {
            uint32_t from = 0;
            uint32_t to = 0;
            if (!begin || !end || !bridge_map(editor, bridge, *begin, _range_begin_side(*begin, *end), &from) || !bridge_map(editor, bridge, *end, map_side_t::before, &to))
            {
                return false;
            }
            return _range_mapped(*begin >= *end, from, to, begin, end);
        }

        // Every offset of [first, last] moved by one shift, on one side's pieces - and that shift.
        // Asked of what the pieces answer, not of how they are cut: a run of offsets that collapsed to
        // one place starts its own piece, and its first offset can be where the shift in front of it
        // puts that offset too (a deletion's first byte, read `before`), so a collapsed piece holding
        // one offset of the range is the shift's when it says the same. A list nothing was written to
        // is the identity.
        static bool _one_shift(const list_t<_bridge_piece_t> &pieces, int64_t first, int64_t last, int64_t *shift)
        {
            *shift = 0;
            if (!pieces.length)
            {
                return true;
            }
            uint32_t low = 1;
            uint32_t high = pieces.length;
            while (low < high)
            {
                uint32_t middle = low + (high - low) / 2;
                if (pieces.data[middle].start <= first)
                {
                    low = middle + 1;
                }
                else
                {
                    high = middle;
                }
            }
            *shift = _apply(pieces.data[low - 1], first) - first;
            for (uint32_t index = low - 1; index < pieces.length && (index == low - 1 || pieces.data[index].start <= last); index++)
            {
                const _bridge_piece_t &piece = pieces.data[index];
                int64_t from = maximum(piece.start, first);
                int64_t to = minimum((index + 1 < pieces.length ? pieces.data[index + 1].start : _BRIDGE_END) - 1, last);
                if (piece.constant ? (from != to || piece.value != from + *shift) : piece.value != *shift)
                {
                    return false;
                }
            }
            return true;
        }

        // Whether a map left [begin, end] alone, its ends included - Zed's rule: an edit touches a
        // range when it begins at or before the range's end and ends at or after its begin. An
        // insertion at p bounds the `before` side's pieces at p + 1 - p keeps its place, p + 1 moves
        // - so anything written anywhere from begin through end splits the `before` side over begin
        // through end + 1, at the text's start too. A deletion collapses what it took on both sides:
        // one up to begin splits the `after` side at begin - 1 and begin, one from end the `before`
        // side at end and end + 1. So the range is untouched when each side is one shift there, and
        // the two shifts are then the same: they differ at an offset only where something was
        // written exactly there, which the `before` side has already refused. -> the shift.
        static bool _untouched(const _bridge_map_t &map, int64_t begin, int64_t end, int64_t *shift)
        {
            int64_t before = 0;
            return _one_shift(map.after, begin > 0 ? begin - 1 : 0, end, shift) && _one_shift(map.before, begin, end + 1, &before);
        }

        bool bridge_map_untouched(const editor_t &editor, bridge_t bridge, uint32_t *begin, uint32_t *end)
        {
            const _bridge_slot_t *slot = _bridge(editor, bridge);
            if (!slot || !begin || !end || *begin > *end)
            {
                return false;
            }
            int64_t frozen = 0;
            int64_t live = 0;
            if (!_untouched(slot->frozen, *begin, *end, &frozen) || !_untouched(editor._live, *begin + frozen, *end + frozen, &live))
            {
                return false;
            }
            *begin = (uint32_t)(*begin + frozen + live);
            *end = (uint32_t)(*end + frozen + live);
            return true;
        }

        bool bridge_unmap(const editor_t &editor, bridge_t bridge, uint32_t offset, uint32_t *out, bool *exact)
        {
            const _bridge_slot_t *slot = _bridge(editor, bridge);
            if (!slot || !out)
            {
                return false;
            }
            bool live_exact = true;
            int64_t frozen = _bridge_backward(editor._live, offset, &live_exact); // now back to the last freeze, then on back
            _bridge_piece_t piece = _piece_at(slot->frozen.back, frozen);
            *out = (uint32_t)_apply(piece, frozen);
            if (exact)
            {
                *exact = live_exact && !piece.constant;
            }
            return true;
        }

        bool bridge_last_at(const editor_t &editor, bridge_t bridge, uint32_t offset, map_side_t side, uint32_t *out)
        {
            const _bridge_slot_t *slot = _bridge(editor, bridge);
            int64_t live = 0;
            int64_t last = 0;
            // The live map is applied last, so it is asked first: what reaches `offset` through it is
            // everything at or before `live`, and what reaches that through the frozen part, `last`.
            if (!slot || !out || !_bridge_last(editor._live, offset, side, &live) || !_bridge_last(slot->frozen, live, side, &last))
            {
                return false;
            }
            *out = (uint32_t)minimum(last, (int64_t)UINT32_MAX);
            return true;
        }

        void end_bridge(editor_t *editor, bridge_t bridge)
        {
            if (_bridge(editor, bridge))
            {
                _bridge_free(editor, bridge.index);
            }
        }

        void _bridges_settle(editor_t *editor)
        {
            if (!editor->_bridge_count || !editor->_batch.length)
            {
                return; // nothing listens: nothing is composed
            }
            if (!_bridge_map_add(&editor->_live, editor->_batch.data, editor->_batch.length, editor->allocator))
            {
                _bridges_refused(editor, "editor");
            }
        }

        void _bridges_end(editor_t *editor)
        {
            for (uint32_t index = 0; index < editor->_bridges.length; index++)
            {
                if (editor->_bridges.data[index].generation)
                {
                    _bridge_free(editor, index);
                }
            }
        }

        void _bridges_free(editor_t *editor)
        {
            _bridges_end(editor);
            list_free(&editor->_bridges);
            _bridge_map_free(&editor->_live);
            editor->_free_bridge = 0;
        }
    } // namespace text
} // namespace pyco
