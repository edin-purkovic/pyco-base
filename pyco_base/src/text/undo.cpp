// undo.cpp - the editing core's history: a command's edits recorded as
// their own inverses, with the carets either side of them, so undo and redo put the text and
// the person's carets back together. Consecutive typing at one caret joins one transaction
// until a pause, a motion or another command ends it; deletions join the same way in their own
// direction. The bytes both taken out and put in live in one pool the limit is measured on.

#include "internal.h"
#include <string.h> // memcpy, memmove

namespace pyco
{
    namespace text
    {
        void _undo_init(undo_t *undo, allocator_t *allocator)
        {
            *undo = {};
            undo->allocator = allocator;
            list_init(&undo->edits, allocator, 16);
            list_init(&undo->text, allocator, 256);
            list_init(&undo->carets, allocator, 16);
            list_init(&undo->transactions, allocator, 16);
        }

        void _undo_free(undo_t *undo)
        {
            list_free(&undo->edits);
            list_free(&undo->text);
            list_free(&undo->carets);
            list_free(&undo->transactions);
            allocator_t *allocator = undo->allocator;
            *undo = {};
            undo->allocator = allocator;
        }

        void _undo_clear(undo_t *undo)
        {
            list_clear(&undo->edits);
            list_clear(&undo->text);
            list_clear(&undo->carets);
            list_clear(&undo->transactions);
            undo->applied = 0;
            undo->dropped = 0;
            undo->open = false;
            undo->group_open = false;
        }

        static uint32_t _text_end(const undo_t &undo, uint32_t transaction_count)
        {
            if (!transaction_count)
            {
                return 0;
            }
            const undo_transaction_t &last = undo.transactions.data[transaction_count - 1];
            if (!last.edit_count)
            {
                return last.first_edit < undo.edits.length ? undo.edits.data[last.first_edit].removed_offset : undo.text.length;
            }
            const undo_edit_t &edit = undo.edits.data[last.first_edit + last.edit_count - 1];
            uint32_t removed_end = edit.removed_offset + edit.removed_length;
            uint32_t inserted_end = edit.inserted_offset + edit.inserted_length;
            return maximum(removed_end, inserted_end);
        }

        // Keeps the first `count` transactions and drops what the pools held for the rest: what a
        // new edit does to the redo history it is about to make unreachable.
        void _undo_truncate(undo_t *undo, uint32_t count)
        {
            if (count >= undo->transactions.length)
            {
                return;
            }
            if (!count)
            {
                list_clear(&undo->edits);
                list_clear(&undo->text);
                list_clear(&undo->carets);
                list_clear(&undo->transactions);
                undo->applied = minimum(undo->applied, 0u);
                return;
            }
            const undo_transaction_t &last = undo->transactions.data[count - 1];
            undo->edits.length = last.first_edit + last.edit_count;
            undo->text.length = _text_end(*undo, count);
            undo->carets.length = maximum(last.first_caret_before + last.caret_count_before, last.first_caret_after + last.caret_count_after);
            undo->transactions.length = count;
            undo->applied = minimum(undo->applied, count);
        }

        // Drops the oldest transactions until the pool fits the limit, and rebases what is left.
        // The newest transaction is never dropped: an edit larger than the whole limit - one huge
        // paste - is still worth being able to undo, so the bound is exceeded by that one rather
        // than the history being thrown away.
        static void _undo_trim(undo_t *undo, uint32_t limit)
        {
            uint32_t bound = limit ? limit : UNDO_LIMIT;
            if (undo->text.length <= bound || undo->transactions.length < 2)
            {
                return;
            }
            uint32_t first = 0;
            while (first + 1 < undo->transactions.length && undo->text.length - _text_end(*undo, first) > bound)
            {
                first++;
            }
            if (!first)
            {
                return;
            }
            const undo_transaction_t &kept = undo->transactions.data[first];
            uint32_t edit_base = kept.first_edit;
            uint32_t text_base = _text_end(*undo, first);
            uint32_t caret_base = minimum(kept.first_caret_before, kept.first_caret_after);
            memmove(undo->edits.data, undo->edits.data + edit_base, (undo->edits.length - edit_base) * sizeof(undo_edit_t));
            undo->edits.length -= edit_base;
            memmove(undo->text.data, undo->text.data + text_base, undo->text.length - text_base);
            undo->text.length -= text_base;
            memmove(undo->carets.data, undo->carets.data + caret_base, (undo->carets.length - caret_base) * sizeof(caret_t));
            undo->carets.length -= caret_base;
            memmove(undo->transactions.data, undo->transactions.data + first, (undo->transactions.length - first) * sizeof(undo_transaction_t));
            undo->transactions.length -= first;
            for (uint32_t index = 0; index < undo->edits.length; index++)
            {
                undo->edits.data[index].removed_offset -= text_base;
                undo->edits.data[index].inserted_offset -= text_base;
            }
            for (uint32_t index = 0; index < undo->transactions.length; index++)
            {
                undo_transaction_t *transaction = &undo->transactions.data[index];
                transaction->first_edit -= edit_base;
                transaction->first_caret_before -= caret_base;
                transaction->first_caret_after -= caret_base;
            }
            undo->applied = undo->applied > first ? undo->applied - first : 0;
            undo->dropped += first;
        }

        // Into room `_undo_reserve` had, so no caret pushed here is refused.
        static void _push_carets(undo_t *undo, const caret_t *carets, uint32_t count, uint32_t *first, uint32_t *written)
        {
            *first = undo->carets.length;
            for (uint32_t index = 0; index < count; index++)
            {
                list_push(&undo->carets, carets[index]);
            }
            *written = count;
        }

        // Against the lengths as they are, before `_undo_begin` cuts the redo history: the cut only
        // shortens them, so the room had here is room enough after it, and a refusal has cut nothing.
        bool _undo_reserve(undo_t *undo, uint32_t carets, uint32_t edits, uint64_t bytes)
        {
            if (!list_reserve_more(&undo->transactions, 1) || !list_reserve(&undo->carets, (uint32_t)minimum<uint64_t>((uint64_t)undo->carets.length + carets, UINT32_MAX)) ||
                !list_reserve(&undo->edits, (uint32_t)minimum<uint64_t>((uint64_t)undo->edits.length + edits, UINT32_MAX)) ||
                !list_reserve(&undo->text, (uint32_t)minimum<uint64_t>(undo->text.length + bytes, UINT32_MAX)))
            {
                set_error("undo: the room to record %u edit(s) of %llu bytes was refused", edits, (unsigned long long)bytes);
                return false;
            }
            return true;
        }

        void _undo_begin(undo_t *undo, caret_set_t set, undo_kind_t kind, const caret_t *carets, uint32_t count, float64_t time, float64_t interval)
        {
            _undo_truncate(undo, undo->applied); // the redo history goes: this edit is a new future
            if (undo->group_depth && undo->group_open && undo->transactions.length)
            {
                // Inside a group every command joins the transaction the group opened, whatever it
                // is and however long it took: the carets it ends on are rewritten by each one, and
                // the carets it began with are the ones from before the first.
                undo_transaction_t *last = list_last(&undo->transactions);
                undo->carets.length = last->first_caret_after;
                last->caret_count_after = 0;
                last->time = time;
                undo->open = true;
                return;
            }
            // Inside a group nothing coalesces onto what came before it: a group opened right after
            // a typing run, whose first command is itself typing, is a step of its own and not the
            // tail of that run - which is exactly what a completion accepted mid-word is.
            if (undo->group_depth)
            {
                kind = undo_kind_t::none;
            }
            float64_t window = interval > 0.0 ? interval : UNDO_COALESCE_INTERVAL;
            if (kind != undo_kind_t::none && undo->transactions.length && undo->applied == undo->transactions.length)
            {
                undo_transaction_t *last = list_last(&undo->transactions);
                // Two views typing into one document are two runs, however close together: one
                // step back must never take another view's typing with this one's.
                if (last->kind == kind && _same_set(last->set, set) && time - last->time <= window)
                {
                    // it joins the transaction already there: the carets it ends on are rewritten
                    undo->carets.length = last->first_caret_after;
                    last->caret_count_after = 0;
                    last->time = time;
                    undo->open = true;
                    return;
                }
            }
            undo_transaction_t transaction = {};
            transaction.first_edit = undo->edits.length;
            transaction.kind = kind; // none inside a group, so nothing coalesces onto its transaction after it either
            transaction.time = time;
            transaction.set = set;
            _push_carets(undo, carets, count, &transaction.first_caret_before, &transaction.caret_count_before);
            transaction.first_caret_after = undo->carets.length;
            list_push(&undo->transactions, transaction);
            undo->applied = undo->transactions.length;
            undo->open = true;
            undo->group_open = undo->group_depth != 0;
        }

        // Ends the run that typing or deleting was joining: a motion or a selection change means
        // the next character belongs to its own step, whatever the clock says. Only the set's own
        // run: another view's caret moving says nothing about this one's typing.
        void _undo_break(undo_t *undo, caret_set_t set)
        {
            if (undo->transactions.length && undo->applied == undo->transactions.length && _same_set(list_last(&undo->transactions)->set, set))
            {
                list_last(&undo->transactions)->kind = undo_kind_t::none;
            }
        }

        void _undo_record(undo_t *undo, const buffer_t &buffer, uint32_t offset, uint32_t removed_end, string_t inserted)
        {
            if (!undo->open || !undo->transactions.length)
            {
                return;
            }
            // Both copied in, not pushed a byte at a time: the removed bytes read
            // straight out of the buffer - this is asked before the edit takes them - and nothing
            // allocated to carry them here.
            uint32_t removed_length = removed_end - offset;
            undo_edit_t edit = {};
            edit.offset = offset;
            edit.removed_offset = undo->text.length;
            edit.removed_length = removed_length;
            edit.inserted_offset = undo->text.length + removed_length;
            edit.inserted_length = inserted.length;
            PYCO_ASSERT(undo->text.capacity - undo->text.length >= removed_length + inserted.length); // `_undo_reserve`'s, asked for the whole command
            buffer_read(buffer, offset, removed_end, undo->text.data + undo->text.length, removed_length);
            if (inserted.length)
            {
                memcpy(undo->text.data + edit.inserted_offset, inserted.data, inserted.length);
            }
            undo->text.length += removed_length + inserted.length;
            list_push(&undo->edits, edit);
            list_last(&undo->transactions)->edit_count = undo->edits.length - list_last(&undo->transactions)->first_edit;
        }

        void _undo_end(undo_t *undo, const caret_t *carets, uint32_t count, uint32_t limit)
        {
            if (!undo->open || !undo->transactions.length)
            {
                undo->open = false;
                return;
            }
            undo_transaction_t *transaction = list_last(&undo->transactions);
            if (undo->group_depth)
            {
                // A group's transaction stays open until the group ends, so an empty command inside
                // one is not a step of its own and the trim waits for the whole of it.
                _push_carets(undo, carets, count, &transaction->first_caret_after, &transaction->caret_count_after);
                undo->open = false;
                return;
            }
            if (!transaction->edit_count) // the command changed nothing: it leaves no step to undo
            {
                undo->carets.length = transaction->first_caret_before;
                undo->transactions.length--;
                undo->applied = undo->transactions.length;
                undo->open = false;
                return;
            }
            _push_carets(undo, carets, count, &transaction->first_caret_after, &transaction->caret_count_after);
            undo->open = false;
            _undo_trim(undo, limit);
        }

        // The group's one transaction closed: a group that edited nothing leaves the history
        // exactly as it found it, and one that edited something is trimmed like any other step.
        void _undo_group_end(undo_t *undo, uint32_t limit)
        {
            if (!undo->group_open)
            {
                return;
            }
            undo->group_open = false;
            if (!undo->transactions.length)
            {
                return;
            }
            undo_transaction_t *transaction = list_last(&undo->transactions);
            if (!transaction->edit_count)
            {
                undo->carets.length = transaction->first_caret_before;
                undo->transactions.length--;
                undo->applied = undo->transactions.length;
                return;
            }
            _undo_trim(undo, limit);
        }

        // Can a transaction be replayed before any of it is - the text's peak while it is, bounded
        // by its length and everything the step writes back - and is everything it writes had?
        // Refused whole otherwise: a step half replayed is a text no state of the history had. The
        // buffer's room for every edit of the step and the records it appends to `written` are
        // reserved here, before the first is written back, so each replay below holds;
        // the add buffer, which every byte written back joins, is compacted by that reservation
        // when it must be.
        static bool _undo_room(const undo_t &undo, buffer_t *buffer, const undo_transaction_t &transaction, bool backwards, list_t<edit_record_t> *written)
        {
            uint64_t inserted = 0;
            uint64_t feeds = 0;
            for (uint32_t index = 0; index < transaction.edit_count; index++)
            {
                const undo_edit_t &edit = undo.edits.data[transaction.first_edit + index];
                string_t back = backwards ? string_t{undo.text.data + edit.removed_offset, edit.removed_length} : string_t{undo.text.data + edit.inserted_offset, edit.inserted_length};
                inserted += back.length;
                feeds += _count_feeds(back);
            }
            if (!_text_room(buffer_length(*buffer), 0, 0, inserted))
            {
                set_error("undo: the step would carry the text past BUFFER_MAXIMUM_LENGTH");
                return false;
            }
            if (!_buffer_reserve(buffer, transaction.edit_count, inserted, feeds))
            {
                return false;
            }
            if (!list_reserve(written, (uint32_t)minimum<uint64_t>((uint64_t)written->length + transaction.edit_count, UINT32_MAX)))
            {
                set_error("undo: the room for the step's %u record(s) was refused", transaction.edit_count);
                return false;
            }
            return true;
        }

        static void _written(list_t<edit_record_t> *written, uint32_t offset, uint32_t removed, uint32_t inserted)
        {
            edit_record_t record = {};
            record.offset = offset;
            record.removed_length = removed;
            record.inserted_length = inserted;
            list_push(written, record);
        }

        bool _undo_step(undo_t *undo, buffer_t *buffer, bool backwards, list_t<edit_record_t> *written, undo_transaction_t *stepped)
        {
            if (backwards)
            {
                if (!undo->applied)
                {
                    return false;
                }
                const undo_transaction_t &transaction = undo->transactions.data[undo->applied - 1];
                if (!_undo_room(*undo, buffer, transaction, true, written))
                {
                    return false;
                }
                for (uint32_t index = transaction.edit_count; index > 0; index--)
                {
                    const undo_edit_t &edit = undo->edits.data[transaction.first_edit + index - 1];
                    bool inserted = buffer_replace(buffer, edit.offset, edit.offset + edit.inserted_length, {undo->text.data + edit.removed_offset, edit.removed_length});
                    PYCO_ASSERT(inserted); // asked and reserved above, for the whole step
                    _written(written, edit.offset, edit.inserted_length, edit.removed_length);
                }
                *stepped = transaction;
                undo->applied--;
                return true;
            }
            if (undo->applied >= undo->transactions.length)
            {
                return false;
            }
            const undo_transaction_t &transaction = undo->transactions.data[undo->applied];
            if (!_undo_room(*undo, buffer, transaction, false, written))
            {
                return false;
            }
            for (uint32_t index = 0; index < transaction.edit_count; index++)
            {
                const undo_edit_t &edit = undo->edits.data[transaction.first_edit + index];
                bool inserted = buffer_replace(buffer, edit.offset, edit.offset + edit.removed_length, {undo->text.data + edit.inserted_offset, edit.inserted_length});
                PYCO_ASSERT(inserted); // asked and reserved above, for the whole step
                _written(written, edit.offset, edit.removed_length, edit.inserted_length);
            }
            *stepped = transaction;
            undo->applied++;
            return true;
        }
    } // namespace text
} // namespace pyco
