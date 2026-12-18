// proposal.cpp - an edit written against a version that has moved. An agent
// reads the file, thinks, and answers three seconds later; by then the person has typed and the
// bytes it named are somewhere else, or are no longer what it read. The buffer's edit journal
// already says where text *went* - it is what keeps a squiggle on its word - and this file adds
// the half a write needs and a decoration does not:
//
//     A mapped position says where the text went. It does not say the text is still what it was.
//
// So a hunk is mapped and then **verified** against what is there now. A hunk that names its
// bytes rather than their offsets - which is how every agent tool addresses an edit, because a
// model that has read a file can quote it and cannot count bytes in it - is *located* by them
// instead, here and in the fallback a rolled journal drops to. Nothing in this file knows what an
// agent is: a formatter's output, a refactoring and a language server's edit are the same shape.

#include "internal.h"
#include <string.h> // memcmp

namespace pyco
{
    namespace text
    {
        // ---- locating a hunk by its text -----------------------------------------------------

        // How many places `needle` occurs in the buffer, counted no further than two, with the
        // first in `at`. The second search starts one byte past the first match and not past its
        // end: two occurrences that overlap are still two places the hunk could belong, and
        // `ambiguous` is the honest answer for them.
        static uint32_t _occurrences(const buffer_t &buffer, string_t needle, uint32_t *at)
        {
            if (!needle.length || needle.length > buffer_length(buffer))
            {
                return 0;
            }
            find_options_t options = {};
            uint32_t first = 0;
            if (!buffer_find(buffer, needle, 0, options, &first))
            {
                return 0;
            }
            *at = first;
            uint32_t second = 0;
            return buffer_find(buffer, needle, first + 1, options, &second) ? 2 : 1;
        }

        // The bytes now at [begin, end), compared with what the hunk believes is there. Over the
        // cursor rather than buffer_at per byte: that is a descent per byte, and a hunk's expected
        // text is a whole function as often as it is a word.
        static bool _matches(const buffer_t &buffer, uint32_t begin, uint32_t end, string_t expected)
        {
            if (end < begin || end - begin != expected.length)
            {
                return false;
            }
            if (!expected.length)
            {
                return true;
            }
            buffer_cursor_t cursor = buffer_chunks(buffer, begin, end);
            string_t chunk = {};
            uint32_t at = 0;
            while (buffer_next_chunk(&cursor, &chunk))
            {
                if (at + chunk.length > expected.length || memcmp(chunk.data, expected.data + at, chunk.length) != 0)
                {
                    return false;
                }
                at += chunk.length;
            }
            return at == expected.length;
        }

        // ---- the resolved set ----------------------------------------------------------------

        // One hunk's answer, held until every hunk has one. A rebase that fails leaves every hunk
        // exactly as the caller wrote it: the documented recovery from a conflict is to drop the
        // hunk it names and rebase what is left, and a proposal half-rewritten into current
        // coordinates under a version that still says the old one would map those hunks through
        // the journal a second time - silently wrong offsets, which is the worst shape a wrong
        // answer can take. `original` is what the overlap branch writes back, which commits the
        // sorted order and nothing else; every other failure writes nothing at all.
        struct _resolved_t
        {
            proposed_edit_t edit;     // begin and end resolved, `anchored` cleared
            proposed_edit_t original; // exactly as the caller handed it over
            uint32_t index;           // where the caller put it: the sort's last tie-break
        };

        // A **total** order, so that an unstable sort cannot decide the verdict. Sorting by
        // `begin` alone leaves two hunks at one offset in either order, and the overlap check then
        // answers "applies" or "overlapping" depending on nothing the caller can see: an insertion
        // at 5 before a replacement of [5, 10) is touching, and the same pair the other way round
        // reads as an overlap. The `end` tie-break puts the insertion first, and the index
        // tie-break settles two insertions at one offset - whose order is the order they are
        // written in.
        static bool _orders_after(const _resolved_t &left, const _resolved_t &right)
        {
            if (left.edit.begin != right.edit.begin)
            {
                return left.edit.begin > right.edit.begin;
            }
            if (left.edit.end != right.edit.end)
            {
                return left.edit.end > right.edit.end;
            }
            return left.index > right.index;
        }

        // Shell sort. A proposal is usually a handful of hunks already in document order, where
        // this is a pass - and a replace-all's is neither, where an insertion sort's worst case
        // over ten thousand hunks is a hundred million comparisons.
        static void _sort_resolved(_resolved_t *resolved, uint32_t count)
        {
            for (uint32_t gap = count / 2; gap; gap /= 2)
            {
                for (uint32_t index = gap; index < count; index++)
                {
                    _resolved_t moving = resolved[index];
                    uint32_t hole = index;
                    while (hole >= gap && _orders_after(resolved[hole - gap], moving))
                    {
                        resolved[hole] = resolved[hole - gap];
                        hole -= gap;
                    }
                    resolved[hole] = moving;
                }
            }
        }

        // ---- rebasing ------------------------------------------------------------------------

        static proposal_status_t _conflicted(proposal_t *proposal, uint32_t index, proposal_conflict_t why)
        {
            proposal->rebased = false;
            proposal->status = proposal_status_t::conflicted;
            proposal->conflicted_index = index;
            proposal->conflict = why;
            return proposal->status;
        }

        // `expected` located in the buffer as it stands, which is what both the anchored hunk and
        // the content fallback do and the only difference between them is why they are here.
        static bool _resolve_by_text(const buffer_t &buffer, proposal_t *proposal, uint32_t index, const proposed_edit_t &edit, uint32_t *begin, uint32_t *end)
        {
            if (!edit.expected.length)
            {
                _conflicted(proposal, index, proposal_conflict_t::missing);
                return false;
            }
            uint32_t at = 0;
            uint32_t found = _occurrences(buffer, edit.expected, &at);
            if (!found)
            {
                _conflicted(proposal, index, proposal_conflict_t::missing);
                return false;
            }
            if (found > 1)
            {
                // Every agent tool answers this by asking for more context, and so does this one:
                // the seam cannot pick, and picking wrongly writes to the wrong place.
                _conflicted(proposal, index, proposal_conflict_t::ambiguous);
                return false;
            }
            *begin = at;
            *end = at + edit.expected.length;
            return true;
        }

        proposal_status_t proposal_rebase(const buffer_t &buffer, proposal_t *proposal)
        {
            if (!proposal)
            {
                return proposal_status_t::conflicted;
            }
            proposal->conflicted_index = 0;
            proposal->conflict = proposal_conflict_t::none;
            proposal->rebased = false;
            if (!proposal->edits.length)
            {
                // A proposal with no hunks applies vacuously. An agent that looked and found
                // nothing to change says so this way, and it is not an error.
                proposal->version = buffer.version;
                proposal->status = proposal_status_t::applicable;
                proposal->rebased = true;
                return proposal->status;
            }

            const edit_record_t *records = nullptr;
            uint32_t count = 0;
            bool journal = buffer_edits_since(buffer, proposal->version, &records, &count);
            uint32_t length = buffer_length(buffer);
            bool moved = false;

            // Scratch, never the caller's list: see _resolved_t.
            allocator_t *scratch = allocator_temporary();
            _resolved_t *resolved = allocate_array<_resolved_t>(scratch, proposal->edits.length);
            if (!resolved)
            {
                // Never the status an earlier rebase left: that answered for a buffer that has
                // moved since, and these hunks were not checked against this one.
                set_error("proposal_rebase: the room to rebase %u hunk(s) was refused", proposal->edits.length);
                proposal->status = proposal_status_t::refused;
                return proposal->status;
            }

            for (uint32_t index = 0; index < proposal->edits.length; index++)
            {
                proposed_edit_t edit = proposal->edits.data[index];
                uint32_t begin = 0;
                uint32_t end = 0;
                if (!edit.anchored)
                {
                    // Asked once, before the two paths, so that they cannot answer it differently.
                    // An empty range holds no bytes, so a non-empty `expected` on one is a hunk
                    // describing text that is not where it says it is - which the journal path
                    // would call `edited` by arithmetic and the fallback would silently turn into
                    // a *replacement* of the quoted text, deleting the very context it named.
                    // "Insert after X" is a replacement of X with X and the new text.
                    edit.end = maximum(edit.begin, edit.end);
                    if (edit.begin == edit.end && edit.expected.length)
                    {
                        return _conflicted(proposal, index, proposal_conflict_t::edited);
                    }
                }
                if (edit.anchored)
                {
                    // Located against the buffer as it is now, which needs no journal at all: the
                    // text it quotes *is* the address, and where that text is now is where the
                    // hunk belongs. Resolving it in the version it was written against and mapping
                    // forward is a longer road to the same place, and a road that is closed
                    // whenever the journal no longer reaches back that far.
                    if (!_resolve_by_text(buffer, proposal, index, edit, &begin, &end))
                    {
                        return proposal->status;
                    }
                    edit.anchored = false;
                    // It had no offset to have moved from, so it says the document moved only when
                    // the document did: the versions differing is what makes that true.
                    moved = moved || proposal->version != buffer.version;
                }
                else if (journal)
                {
                    begin = edit.begin;
                    end = edit.end;
                    if (!map_range(records, count, &begin, &end))
                    {
                        return _conflicted(proposal, index, proposal_conflict_t::removed);
                    }
                    // Past the end of the document it is about. map_range carries an offset beyond
                    // the text through untouched, so clamping quietly would turn a hunk that named
                    // bytes nobody has into an append at the end of the file - and with no
                    // `expected` there is nothing left to catch it.
                    if (begin > length || end > length)
                    {
                        return _conflicted(proposal, index, proposal_conflict_t::removed);
                    }
                    // The step no existing consumer has. map_range answers where the range went,
                    // which is exact about offsets - and a hunk whose range was edited *inside*
                    // comes back grown rather than refused, because that is the right answer for a
                    // squiggle and the wrong one for a replacement.
                    if (edit.expected.length && !_matches(buffer, begin, end, edit.expected))
                    {
                        return _conflicted(proposal, index, proposal_conflict_t::edited);
                    }
                    moved = moved || begin != edit.begin || end != edit.end;
                }
                else
                {
                    // The content fallback, for a version the journal no longer reaches. Re-asking
                    // an agent costs a model call rather than an atomic increment, and a
                    // replace-all or a format-on-save between its read and its write rolls the
                    // journal in one command - so a hunk that quoted its text is found wherever it
                    // went, exactly as an anchored one is. Only a hunk that gave nothing to find
                    // it by is unreachable, which is then what the word means.
                    if (!edit.expected.length)
                    {
                        proposal->status = proposal_status_t::unreachable;
                        proposal->conflicted_index = index;
                        proposal->conflict = proposal_conflict_t::none;
                        return proposal->status;
                    }
                    if (!_resolve_by_text(buffer, proposal, index, edit, &begin, &end))
                    {
                        return proposal->status;
                    }
                    // Always `moved` on this branch, whatever the offsets came out as: the journal
                    // has rolled, so the document has provably changed past recall and a hunk that
                    // happens to land on the same number has not stayed still, it has been found
                    // again.
                    moved = true;
                }
                edit.begin = begin;
                edit.end = end;
                resolved[index].edit = edit;
                resolved[index].original = proposal->edits.data[index];
                resolved[index].index = index;
            }

            _sort_resolved(resolved, proposal->edits.length);
            for (uint32_t index = 1; index < proposal->edits.length; index++)
            {
                // Touching is allowed and overlapping is not: two hunks that share a byte cannot
                // both be applied, and applying either silently would be the wrong one half the
                // time. The adjacent pair is enough rather than lucky - sorted by `begin` with
                // every end at or after its begin, a hunk clearing its predecessor clears all of
                // them. Reported rather than asserted, because the input is a model's and an abort
                // is not an answer an app can act on. The index is into the list as it stands when
                // this returns, which is sorted - the same rule every other failure here follows.
                if (resolved[index].edit.begin < resolved[index - 1].edit.end)
                {
                    // The **order** is committed and the hunks are not. Overlapping is the one
                    // conflict that is about a *pair*, and the pair is only nameable as
                    // `conflicted_index` and the one before it in the sorted order - reporting the
                    // caller's original index would name one hunk and leave no way to find its
                    // partner. But writing the *resolved* hunks here would put them in current
                    // coordinates under a version that still says the old one, which is precisely
                    // the state this file's scratch array exists to prevent: the recovery this
                    // conflict most invites - drop one of the pair, rebase what is left - would
                    // then map the survivor through the journal a second time and write to the
                    // wrong place, silently, whenever the hunk carried no `expected` to catch it.
                    // So the caller's own hunks are written back, permuted: nothing is in
                    // stale-coordinate limbo and the pair is still where the field comment says.
                    for (uint32_t at = 0; at < proposal->edits.length; at++)
                    {
                        proposal->edits.data[at] = resolved[at].original;
                    }
                    return _conflicted(proposal, index, proposal_conflict_t::overlapping);
                }
            }
            for (uint32_t index = 0; index < proposal->edits.length; index++)
            {
                proposal->edits.data[index] = resolved[index].edit;
            }
            proposal->version = buffer.version;
            proposal->status = moved ? proposal_status_t::moved : proposal_status_t::applicable;
            proposal->rebased = true;
            return proposal->status;
        }

        // ---- applying ------------------------------------------------------------------------

        bool proposal_apply(editor_t *editor, caret_set_t set, const proposal_t &proposal)
        {
            if (!editor || !editor->allocator || editor->options.read_only)
            {
                return false;
            }
            if (!proposal.rebased || (proposal.status != proposal_status_t::applicable && proposal.status != proposal_status_t::moved))
            {
                return false;
            }
            if (proposal.version != editor->buffer.version)
            {
                // The rebase is not optional and cannot be skipped by accident: these offsets are
                // about a document this is not. It is also what makes two agents safe without a
                // queue - the first to apply wins and the second is told to look again.
                return false;
            }
            if (!proposal.edits.length)
            {
                return true; // applied, and it asked for nothing
            }
            // Everything that can refuse a hunk is asked **here**, once, for every hunk - and then
            // the hunks are applied with nothing left that can say no. A hunk refused halfway
            // through the loop below would be the partial application a proposal must never
            // perform, and the loop cannot roll back: it is one undo transaction, not a savepoint.
            allocator_t *scratch = allocator_temporary();
            string_t *filtered = allocate_array<string_t>(scratch, proposal.edits.length);
            _replacement_t *replacements = allocate_array<_replacement_t>(scratch, proposal.edits.length);
            if (!filtered || !replacements)
            {
                set_error("proposal_apply: the room for %u hunk(s) was refused", proposal.edits.length);
                return false; // a scratch arena's blocks: the host's rewind takes what was had
            }
            for (uint32_t index = 0; index < proposal.edits.length; index++)
            {
                const proposed_edit_t &edit = proposal.edits.data[index];
                filtered[index] = edit.text;
                // The single-line strip and the caller's own filter: an agent writing letters into
                // a field that takes digits is refused exactly as a person is, and filter_t::accept
                // is asked once per hunk because it is the app's code and is not promised to be
                // pure. A hunk whose text the filter leaves empty is a refusal and not an erasure.
                bool refused = false; // declined or refused, the proposal is not applied; a refusal was said
                if (edit.text.length && !_editor_filter(*editor, edit.text, &filtered[index], &refused))
                {
                    return false;
                }
            }
            // One command, so one undo step - the person takes the whole of it back with one
            // Command+Z, the only behaviour anyone expects of an edit that arrived as one thing -
            // and one move of every set through all of it. Last hunk first, because they are
            // sorted and non-overlapping: every earlier hunk's offsets are then untouched and
            // nothing has to be adjusted as it goes. The cap, the buffer's limit and the command's
            // room are asked by `_editor_replace_all` once over the finished document, before any
            // hunk is written - the hunks are non-overlapping and in the buffer's own coordinates,
            // so the sum is exact; per hunk it would be wrong, since applying last first can carry
            // the text past a cap the result is inside - so no hunk is refused halfway.
            uint32_t count = 0;
            for (uint32_t index = proposal.edits.length; index; index--)
            {
                const proposed_edit_t &edit = proposal.edits.data[index - 1];
                if (edit.begin == edit.end && !filtered[index - 1].length)
                {
                    continue; // asks for nothing
                }
                replacements[count++] = {edit.begin, edit.end, filtered[index - 1]};
            }
            return _editor_replace_all(editor, set, replacements, count, true);
        }
    } // namespace text
} // namespace pyco
