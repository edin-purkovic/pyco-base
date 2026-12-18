// editor.cpp - the editing core: carets with selections over a piece-table
// buffer, every command applied through one door so the keymap, a test and a scripting caller
// take the same path, input filters, IME composition, the clipboard, and the view's cache of
// laid-out lines. Nothing here knows about a window or a frame: a field and a code editor differ
// only in the view drawn over this and in the keymap handed to it.

#include "internal.h"
#include <string.h> // memcpy, memcmp, memchr

namespace pyco
{
    namespace text
    {
        // ---- lines -------------------------------------------------------------------------

        // A line ends with one ending, never with two: the \r of a \r\n goes with its \n and a
        // stray carriage return inside the text stays part of it.
        static uint32_t _strip_ending(const buffer_t &buffer, uint32_t begin, uint32_t end)
        {
            uint32_t stripped = end;
            if (stripped > begin && buffer_at(buffer, stripped - 1) == '\n')
            {
                stripped--;
            }
            if (stripped > begin && buffer_at(buffer, stripped - 1) == '\r')
            {
                stripped--;
            }
            return stripped;
        }

        // The line holding `offset`, without its ending, as the caret commands read it:
        // through a window that moves with the walk, never a copy of the line - so a command
        // on a line of any length reads what its answer needs and allocates nothing.
        static void _line_source(const editor_t &editor, uint32_t offset, _text_source_t *source) { _text_source_line(source, editor.buffer, offset); }

        static uint32_t _line_start(const editor_t &editor, uint32_t line) { return buffer_line_offset(editor.buffer, line); }

        static uint32_t _line_finish(const editor_t &editor, uint32_t line) // before the newline
        {
            uint32_t next = line + 1 < buffer_line_count(editor.buffer) ? buffer_line_offset(editor.buffer, line + 1) : buffer_length(editor.buffer);
            return _strip_ending(editor.buffer, _line_start(editor, line), next);
        }

        // ---- motion ------------------------------------------------------------------------

        static uint32_t _grapheme_left(const editor_t &editor, uint32_t offset)
        {
            if (!offset)
            {
                return 0;
            }
            _text_source_t line;
            _line_source(editor, offset, &line);
            uint32_t result = offset;
            if (offset <= line.begin)
            {
                result = offset - 1;
                if (result > 0 && buffer_at(editor.buffer, result - 1) == '\r' && buffer_at(editor.buffer, result) == '\n')
                {
                    result--; // a \r\n is one step
                }
            }
            else
            {
                result = _source_previous_grapheme(&line, minimum(offset, line.end));
            }
            return result;
        }

        static uint32_t _grapheme_right(const editor_t &editor, uint32_t offset)
        {
            uint32_t length = buffer_length(editor.buffer);
            if (offset >= length)
            {
                return length;
            }
            _text_source_t line;
            _line_source(editor, offset, &line);
            uint32_t result = offset;
            if (offset >= line.end)
            {
                result = offset + 1;
                if (buffer_at(editor.buffer, offset) == '\r' && buffer_at(editor.buffer, offset + 1) == '\n')
                {
                    result++;
                }
            }
            else
            {
                result = _source_next_grapheme(&line, offset);
            }
            return minimum(result, length);
        }

        // The start of the cluster `offset` is in - itself when it already stands at one. A line's
        // start and its end before the newline always do; between a \r and its \n is inside one.
        static uint32_t _grapheme_start(const editor_t &editor, uint32_t offset)
        {
            uint32_t length = buffer_length(editor.buffer);
            if (offset == 0 || offset >= length)
            {
                return minimum(offset, length);
            }
            _text_source_t line;
            _line_source(editor, offset, &line);
            uint32_t result = offset;
            if (offset > line.end)
            {
                result = line.end; // inside the line's ending
            }
            else if (offset > line.begin && offset < line.end)
            {
                result = _source_previous_grapheme(&line, offset + 1); // the cluster holding the byte at `offset`
            }
            return result;
        }

        static uint32_t _word_left(const editor_t &editor, uint32_t offset)
        {
            if (!offset)
            {
                return 0;
            }
            _text_source_t line;
            _line_source(editor, offset, &line);
            uint32_t result = offset;
            if (offset <= line.begin)
            {
                return _grapheme_left(editor, offset); // over the line break, then the word before it
            }
            result = _source_previous_word(&line, minimum(offset, line.end));
            return result;
        }

        static uint32_t _word_right(const editor_t &editor, uint32_t offset)
        {
            uint32_t length = buffer_length(editor.buffer);
            if (offset >= length)
            {
                return length;
            }
            _text_source_t line;
            _line_source(editor, offset, &line);
            uint32_t result = offset;
            if (offset >= line.end)
            {
                return _grapheme_right(editor, offset);
            }
            result = _source_next_word(&line, offset);
            return minimum(result, length);
        }

        static uint32_t _tab_columns(const indentation_t &indentation); // below, with the indentation by columns

        // A grapheme's bytes read for its cells: its first codepoint and the selector after it decide them, and no cluster
        // a font draws runs them past this; a longer one is read only this far.
        constexpr uint32_t _COLUMN_CLUSTER_BYTES = 64;

        // **The columns a grapheme of the line takes**, as the grid lays it out: a tab to the next stop of
        // the indentation's tab width, anything else its cells (`grapheme_cells`: a CJK character or an emoji two, a
        // letter one, a control none). What vertical motion counts in without a view's layout.
        static uint32_t _grapheme_columns(_text_source_t *source, uint32_t position, uint32_t next, uint32_t column, uint32_t tab_columns)
        {
            if (_source_byte(source, position) == '\t')
            {
                return column + tab_columns - column % tab_columns;
            }
            char bytes[_COLUMN_CLUSTER_BYTES];
            uint32_t length = minimum(next - position, _COLUMN_CLUSTER_BYTES);
            for (uint32_t index = 0; index < length; index++)
            {
                bytes[index] = (char)_source_byte(source, position + index);
            }
            return column + grapheme_cells({bytes, length}, 0, nullptr);
        }

        // The column vertical motion aims at: the caret's x in the view's layout when there is
        // one, else the columns from the line's start - each grapheme its cells, a tab to its stop
        // (`_grapheme_columns`). Either way it is the sticky number a run down a ragged column keeps.
        static float32_t _column_of(const editor_t &editor, uint32_t offset, const line_layout_t &layout)
        {
            uint32_t line = buffer_line_of(editor.buffer, offset);
            uint32_t begin = _line_start(editor, line);
            if (layout.line)
            {
                string_t ignored = {};
                const paragraph_t *paragraph = layout.line(layout.user_data, line, &ignored);
                if (paragraph)
                {
                    return caret_rectangle(*paragraph, offset - begin).x;
                }
            }
            _text_source_t source;
            _line_source(editor, offset, &source);
            uint32_t local = minimum(offset, source.end);
            uint32_t tab_columns = _tab_columns(editor.options.indentation);
            uint32_t column = 0;
            for (uint32_t position = source.begin; position < local;)
            {
                uint32_t next = _source_next_grapheme(&source, position);
                column = _grapheme_columns(&source, position, next, column, tab_columns);
                position = next;
            }
            return (float32_t)column;
        }

        // A logical line is one paragraph, which the view may have wrapped into several visual
        // lines; vertical motion walks those, not the paragraphs, or a wrapped line would be
        // stepped over in one press. Without a layout every line is one visual line, which is
        // right for a field and for a test.
        // `text`, where asked: what the paragraph was laid out from, for a hit test of it.
        static const paragraph_t *_paragraph_of(uint32_t line, const line_layout_t &layout, string_t *text = nullptr)
        {
            string_t ignored = {};
            return layout.line ? layout.line(layout.user_data, line, text ? text : &ignored) : nullptr;
        }

        static uint32_t _visual_count(uint32_t line, const line_layout_t &layout)
        {
            const paragraph_t *paragraph = _paragraph_of(line, layout);
            return paragraph && paragraph->line_count ? paragraph->line_count : 1;
        }

        static uint32_t _visual_of(const editor_t &editor, uint32_t offset, const line_layout_t &layout)
        {
            uint32_t line = buffer_line_of(editor.buffer, offset);
            const paragraph_t *paragraph = _paragraph_of(line, layout);
            if (!paragraph || paragraph->line_count < 2)
            {
                return 0;
            }
            return line_of(*paragraph, offset - _line_start(editor, line));
        }

        static uint32_t _offset_at_column(const editor_t &editor, uint32_t line, float32_t column, const line_layout_t &layout, uint32_t visual = 0)
        {
            uint32_t begin = _line_start(editor, line);
            string_t text = {};
            const paragraph_t *paragraph = _paragraph_of(line, layout, &text);
            if (paragraph)
            {
                float32_t y = 0.0f;
                if (visual < paragraph->line_count)
                {
                    y = paragraph->lines[visual].top + paragraph->lines[visual].ascent * 0.5f;
                }
                return begin + offset_at(*paragraph, text, {column, y});
            }
            // The grapheme edge nearest the column: a wide character the column falls inside is passed only where the
            // column is past its middle, as a press on its right half is.
            _text_source_t source;
            _line_source(editor, begin, &source);
            uint32_t wanted = (uint32_t)maximum(column, 0.0f);
            uint32_t tab_columns = _tab_columns(editor.options.indentation);
            uint32_t at = 0;
            uint32_t position = source.begin;
            while (at < wanted && position < source.end)
            {
                uint32_t next = _source_next_grapheme(&source, position);
                uint32_t after = _grapheme_columns(&source, position, next, at, tab_columns);
                if (after > wanted && (wanted - at) * 2 <= after - at)
                {
                    break; // the column is in its left half, or on its middle
                }
                at = after;
                position = next;
            }
            return position;
        }

        static uint32_t _paragraph_step(const editor_t &editor, uint32_t offset, bool forward)
        {
            uint32_t lines = buffer_line_count(editor.buffer);
            uint32_t line = buffer_line_of(editor.buffer, offset);
            for (;;)
            {
                if (forward)
                {
                    if (line + 1 >= lines)
                    {
                        return buffer_length(editor.buffer);
                    }
                    line++;
                }
                else
                {
                    if (!line)
                    {
                        return 0;
                    }
                    line--;
                }
                if (_line_finish(editor, line) == _line_start(editor, line))
                {
                    return _line_start(editor, line); // a blank line ends a paragraph
                }
            }
        }

        // ---- carets ------------------------------------------------------------------------

        static uint32_t _caret_low(const caret_t &caret) { return minimum(caret.anchor, caret.head); }
        static uint32_t _caret_high(const caret_t &caret) { return maximum(caret.anchor, caret.head); }

        // ---- the sets -------------------------------------------------------------

        // One counter for the whole process, so a generation names one set of one editor and a
        // handle from another editor never matches a slot here.
        static atomic_int64_t g_caret_set_generations;

        // A generation for a handle of an editor's - a set's, a mark's or a bridge's - from the one counter, never 0.
        uint32_t _next_generation()
        {
            uint32_t generation = 0;
            while (!generation) // 0 is no handle: skipped when the counter comes round to it
            {
                generation = (uint32_t)(atomic_add(&g_caret_set_generations, 1) + 1);
            }
            return generation;
        }

        static _caret_set_slot_t *_slot(editor_t *editor, caret_set_t set)
        {
            if (!editor || !set.generation || set.index >= editor->_sets.length)
            {
                return nullptr;
            }
            _caret_set_slot_t *slot = &editor->_sets.data[set.index];
            return slot->generation == set.generation ? slot : nullptr;
        }

        static const _caret_set_slot_t *_slot(const editor_t &editor, caret_set_t set)
        {
            if (!set.generation || set.index >= editor._sets.length)
            {
                return nullptr;
            }
            const _caret_set_slot_t *slot = &editor._sets.data[set.index];
            return slot->generation == set.generation ? slot : nullptr;
        }

        caret_set_t attach_carets(editor_t *editor)
        {
            if (!editor || !editor->allocator)
            {
                return {};
            }
            uint32_t index = 0;
            if (editor->_free_set)
            {
                index = editor->_free_set - 1;
                editor->_free_set = editor->_sets.data[index].next_free;
            }
            else
            {
                index = editor->_sets.length;
                if (!list_push(&editor->_sets, _caret_set_slot_t{}))
                {
                    return {}; // refused: no set, nothing written, the editor whole
                }
            }
            _caret_set_slot_t *slot = &editor->_sets.data[index];
            *slot = {};
            list_init(&slot->carets, editor->allocator, 4);
            if (!list_push(&slot->carets, caret_t{}))
            {
                // Refused: a set has one caret from its first moment, so there is no set - the slot back on
                // the free chain, zeroed, as a detached one is.
                slot->next_free = editor->_free_set;
                editor->_free_set = index + 1;
                return {};
            }
            slot->generation = _next_generation();
            uint32_t generation = slot->generation;
            list_init(&slot->composition.text, editor->allocator, 16);
            list_init(&slot->pending_closers, editor->allocator, 4);
            return {index, generation};
        }

        static void _mark_free(editor_t *editor, uint32_t index)
        {
            _mark_slot_t *slot = &editor->_marks.data[index];
            *slot = {}; // a free slot is zeroed
            slot->next_free = editor->_free_mark;
            editor->_free_mark = index + 1;
        }

        static void _slot_free(_caret_set_slot_t *slot)
        {
            list_free(&slot->carets);
            list_free(&slot->composition.text);
            list_free(&slot->pending_closers);
            *slot = {};
        }

        void detach_carets(editor_t *editor, caret_set_t set)
        {
            _caret_set_slot_t *slot = _slot(editor, set);
            if (!slot)
            {
                return;
            }
            _slot_free(slot); // a free slot is zeroed
            slot->next_free = editor->_free_set;
            editor->_free_set = set.index + 1;
            for (uint32_t index = 0; index < editor->_marks.length; index++) // its marks go with it
            {
                _mark_slot_t *mark = &editor->_marks.data[index];
                if (mark->generation && _same_set(mark->owner, set))
                {
                    _mark_free(editor, index);
                }
            }
        }

        bool carets_attached(const editor_t &editor, caret_set_t set) { return _slot(editor, set) != nullptr; }

        // ---- the marks ------------------------------------------------------

        static _mark_slot_t *_mark(editor_t *editor, mark_t mark)
        {
            if (!editor || !mark.generation || mark.index >= editor->_marks.length)
            {
                return nullptr;
            }
            _mark_slot_t *slot = &editor->_marks.data[mark.index];
            return slot->generation == mark.generation ? slot : nullptr;
        }

        static const _mark_slot_t *_mark(const editor_t &editor, mark_t mark)
        {
            if (!mark.generation || mark.index >= editor._marks.length)
            {
                return nullptr;
            }
            const _mark_slot_t *slot = &editor._marks.data[mark.index];
            return slot->generation == mark.generation ? slot : nullptr;
        }

        mark_t add_mark(editor_t *editor, const mark_description_t &description)
        {
            if (!editor || !editor->allocator || (description.owner.generation && !_slot(editor, description.owner)))
            {
                return {};
            }
            uint32_t index = 0;
            if (editor->_free_mark)
            {
                index = editor->_free_mark - 1;
                editor->_free_mark = editor->_marks.data[index].next_free;
            }
            else
            {
                index = editor->_marks.length;
                if (!list_push(&editor->_marks, _mark_slot_t{}))
                {
                    return {}; // refused: no mark, nothing written, the editor whole
                }
            }
            uint32_t length = buffer_length(editor->buffer);
            _mark_slot_t *slot = &editor->_marks.data[index];
            *slot = {};
            slot->kind = description.kind;
            slot->begin = minimum(minimum(description.begin, description.end), length);
            slot->end = minimum(maximum(description.begin, description.end), length);
            slot->offset = minimum(description.offset, length);
            slot->side = description.side;
            slot->owner = description.owner;
            slot->generation = _next_generation();
            return {index, slot->generation};
        }

        bool mark_where(const editor_t &editor, mark_t mark, uint32_t *offset, uint32_t *begin, uint32_t *end)
        {
            const _mark_slot_t *slot = _mark(editor, mark);
            if (!slot)
            {
                return false;
            }
            if (offset)
            {
                *offset = slot->kind == mark_kind_t::range ? slot->begin : slot->offset; // the one place a range's offset is said: it is its begin
            }
            if (begin)
            {
                *begin = slot->begin;
            }
            if (end)
            {
                *end = slot->end;
            }
            return true;
        }

        void remove_mark(editor_t *editor, mark_t mark)
        {
            if (_mark(editor, mark))
            {
                _mark_free(editor, mark.index);
            }
        }

        uint64_t carets_version(const editor_t &editor, caret_set_t set)
        {
            const _caret_set_slot_t *slot = _slot(editor, set);
            return slot ? slot->version : 0;
        }

        uint64_t carets_placed_version(const editor_t &editor, caret_set_t set)
        {
            const _caret_set_slot_t *slot = _slot(editor, set);
            return slot ? slot->placed_version : 0;
        }

        // A command applied for the set, or the app placing its carets, moved them: both versions.
        // An edit made for another set that carried them moves `version` alone (`_map_set`).
        static void _placed(_caret_set_slot_t *slot)
        {
            slot->version++;
            slot->placed_version++;
        }

        // The pending closers are a fact about the keystroke just typed, so every other command
        // clears them: a `)` the person wrote themselves after one of their own is inserted.
        static void _clear_pending_closers(_caret_set_slot_t *slot) { list_clear(&slot->pending_closers); }

        static void _normalise_carets(const buffer_t &buffer, list_t<caret_t> *carets)
        {
            if (!carets->length)
            {
                list_push(carets, caret_t{});
                return;
            }
            uint32_t length = buffer_length(buffer);
            for (uint32_t index = 0; index < carets->length; index++)
            {
                carets->data[index].anchor = minimum(carets->data[index].anchor, length);
                carets->data[index].head = minimum(carets->data[index].head, length);
            }
            for (uint32_t index = 1; index < carets->length; index++) // insertion sort: carets are few and nearly sorted already
            {
                caret_t moving = carets->data[index];
                uint32_t hole = index;
                while (hole > 0 && _caret_low(carets->data[hole - 1]) > _caret_low(moving))
                {
                    carets->data[hole] = carets->data[hole - 1];
                    hole--;
                }
                carets->data[hole] = moving;
            }
            uint32_t written = 1;
            for (uint32_t index = 1; index < carets->length; index++)
            {
                caret_t *kept = &carets->data[written - 1];
                const caret_t &next = carets->data[index];
                bool overlap = _caret_high(*kept) > _caret_low(next) || (_caret_high(*kept) == _caret_low(next) && _caret_low(*kept) != _caret_high(*kept) && _caret_low(next) != _caret_high(next));
                if (_caret_low(*kept) == _caret_low(next) && _caret_high(*kept) == _caret_high(next))
                {
                    overlap = true;
                }
                if (!overlap)
                {
                    carets->data[written++] = next;
                    continue;
                }
                uint32_t low = minimum(_caret_low(*kept), _caret_low(next));
                uint32_t high = maximum(_caret_high(*kept), _caret_high(next));
                bool forward = kept->head >= kept->anchor;
                kept->anchor = forward ? low : high;
                kept->head = forward ? high : low;
            }
            carets->length = written;
        }

        static uint32_t _live_marks(const editor_t &editor)
        {
            uint32_t live = 0;
            for (uint32_t index = 0; index < editor._marks.length; index++)
            {
                live += editor._marks.data[index].generation ? 1 : 0;
            }
            return live;
        }

        // ---- the settle's workspace --------------------------------------------------
        // One block on the editor, had with every command before it writes: the positions of the
        // set with the most carets or of every live mark - whichever is more, since a set is mapped
        // and then the marks through the same positions - and after them the sweep's two tables, a
        // value for each record the command writes and one more. Sized by what the command can
        // leave, so the settle after its writes takes what is there and allocates nothing.

        // The positions the settle maps at most: two a caret and the preedit for a set, three a
        // mark - `acting` counted with `acting_carets` where the command may leave it more.
        static uint32_t _settle_positions(const editor_t &editor, caret_set_t acting, uint32_t acting_carets)
        {
            uint64_t most = 3 * (uint64_t)_live_marks(editor);
            for (uint32_t index = 0; index < editor._sets.length; index++)
            {
                const _caret_set_slot_t &slot = editor._sets.data[index];
                if (!slot.generation)
                {
                    continue;
                }
                uint64_t carets = _same_set({index, slot.generation}, acting) ? maximum(slot.carets.length, acting_carets) : slot.carets.length;
                most = maximum(most, 2 * carets + 1);
            }
            return (uint32_t)minimum<uint64_t>(most, UINT32_MAX);
        }

        static size_t _settle_positions_bytes(uint32_t positions) { return ((size_t)positions * sizeof(_mapped_t) + alignof(int64_t) - 1) / alignof(int64_t) * alignof(int64_t); }

        static size_t _settle_room_bytes(uint32_t records) { return 2 * ((size_t)records + 1) * sizeof(int64_t); }

        static bool _settle_reserve(editor_t *editor, caret_set_t acting, uint32_t acting_carets, uint32_t records)
        {
            size_t bytes = _settle_positions_bytes(_settle_positions(*editor, acting, acting_carets)) + _settle_room_bytes(records);
            if (!list_reserve(&editor->_settle, (uint32_t)minimum<size_t>(bytes, UINT32_MAX)))
            {
                set_error("editor: the room to move every set and mark through %u edit(s) was refused", records);
                return false;
            }
            return true;
        }

        // ---- the eager mapping ------------------------------------------------------

        static uint32_t _map_one(const edit_record_t &record, uint32_t offset, map_side_t side) { return map_offset(&record, 1, offset, side); }

        // One ascending run, by a sweep. A position strictly behind a record - past where it
        // began and at or past where what it removed ended - is shifted by what it changed and
        // nothing else; in an ascending run every later record begins at or past where this one
        // ended, so the records a position is strictly behind are a prefix of the run, found by
        // one binary search over where each record begins to be passed. The fold then goes on
        // from the first record it is not strictly behind, and stops at the first it is in front
        // of - which in an ascending run is in front of every record after it.
        static void _map_ascending(const edit_record_t *records, uint32_t count, _mapped_t *positions, uint32_t position_count, int64_t *room)
        {
            int64_t *shift = room;              // what the records before each changed
            int64_t *passed = room + count + 1; // the least original offset strictly behind every record up to each
            shift[0] = 0;
            int64_t reach = INT64_MIN;
            for (uint32_t index = 0; index < count; index++)
            {
                const edit_record_t &record = records[index];
                int64_t behind = (int64_t)maximum(record.offset + 1, record.offset + record.removed_length) - shift[index];
                reach = maximum(reach, behind);
                passed[index] = reach;
                shift[index + 1] = shift[index] + (int64_t)record.inserted_length - (int64_t)record.removed_length;
            }
            for (uint32_t position = 0; position < position_count; position++)
            {
                _mapped_t *mapped = &positions[position];
                uint32_t low = 0;
                uint32_t high = count;
                while (low < high) // the records this position is strictly behind: passed[] does not decrease
                {
                    uint32_t middle = low + (high - low) / 2;
                    if ((int64_t)mapped->offset >= passed[middle])
                    {
                        low = middle + 1;
                    }
                    else
                    {
                        high = middle;
                    }
                }
                uint32_t offset = (uint32_t)((int64_t)mapped->offset + shift[low]);
                for (uint32_t index = low; index < count && offset >= records[index].offset; index++)
                {
                    offset = _map_one(records[index], offset, mapped->side);
                }
                mapped->offset = offset;
            }
        }

        // One descending run - each record ending at or before where the one before it began, which
        // is how a proposal writes its hunks, last first, and how an undo writes back an ascending
        // command - by a sweep of its own. Never turned round into the ascending run it resembles:
        // two edits that touch at one byte do not commute for a position on that byte. The records
        // that begin past a position leave it alone and are a prefix, found by a binary search;
        // the first record it reaches puts it at or behind every record after it, and once it is
        // strictly past where one began it is strictly behind all the rest, which only shift it -
        // by what they changed, summed from the end. Only a chain of records beginning on the same
        // byte is taken one at a time.
        static void _map_descending(const edit_record_t *records, uint32_t count, _mapped_t *positions, uint32_t position_count, int64_t *room)
        {
            int64_t *after = room; // what the records from each to the end changed
            after[count] = 0;
            for (uint32_t index = count; index; index--)
            {
                after[index - 1] = after[index] + (int64_t)records[index - 1].inserted_length - (int64_t)records[index - 1].removed_length;
            }
            for (uint32_t position = 0; position < position_count; position++)
            {
                _mapped_t *mapped = &positions[position];
                uint32_t low = 0;
                uint32_t high = count;
                while (low < high) // the records beginning past it: offsets do not increase
                {
                    uint32_t middle = low + (high - low) / 2;
                    if (records[middle].offset > mapped->offset)
                    {
                        low = middle + 1;
                    }
                    else
                    {
                        high = middle;
                    }
                }
                uint32_t offset = mapped->offset;
                for (uint32_t index = low; index < count; index++)
                {
                    offset = _map_one(records[index], offset, mapped->side);
                    if (offset > records[index].offset)
                    {
                        offset = (uint32_t)((int64_t)offset + after[index + 1]);
                        break;
                    }
                }
                mapped->offset = offset;
            }
        }

        void _map_positions(const edit_record_t *records, uint32_t count, _mapped_t *positions, uint32_t position_count, int64_t *room)
        {
            if (!count || !position_count)
            {
                return;
            }
            uint32_t first = 0;
            while (first < count)
            {
                // The longest run from here in one direction. A pair that could be read either way
                // - a deletion, then an insertion where it was - is read as ascending.
                uint32_t last = first + 1;
                bool descending = false;
                if (last < count)
                {
                    const edit_record_t &before = records[first];
                    const edit_record_t &after = records[last];
                    descending = !(after.offset >= before.offset + before.inserted_length) && after.offset + after.removed_length <= before.offset;
                }
                while (last < count)
                {
                    const edit_record_t &before = records[last - 1];
                    const edit_record_t &after = records[last];
                    bool follows = descending ? after.offset + after.removed_length <= before.offset : after.offset >= before.offset + before.inserted_length;
                    if (!follows)
                    {
                        break;
                    }
                    last++;
                }
                if (descending)
                {
                    _map_descending(records + first, last - first, positions, position_count, room);
                }
                else
                {
                    _map_ascending(records + first, last - first, positions, position_count, room);
                }
                first = last;
            }
        }

        // A set the command was not applied for, moved through what it wrote: each caret as a
        // decoration is moved - the ends on opposite sides, so text written at either end leaves a
        // selection as it was and text written inside it grows it, a selection whose every byte
        // went collapses where it stood, and a bare caret where text went in stays in front of it
        // (`map_range`'s rule, and `before`, the side an anchor takes) - its preedit with it, and
        // then sorted and merged as the acting set's are. Its closers go: they were about text
        // that was just behind its carets, and something else has written since.
        static void _map_set(editor_t *editor, _caret_set_slot_t *slot, _mapped_t *positions, int64_t *room)
        {
            uint32_t caret_count = slot->carets.length;
            uint32_t count = caret_count * 2 + (slot->composition.active ? 1 : 0);
            for (uint32_t index = 0; index < caret_count; index++)
            {
                const caret_t &caret = slot->carets.data[index];
                bool empty = caret.anchor == caret.head;
                positions[index * 2] = {_caret_low(caret), empty ? map_side_t::before : map_side_t::after};
                positions[index * 2 + 1] = {_caret_high(caret), map_side_t::before};
            }
            if (slot->composition.active)
            {
                positions[count - 1] = {slot->composition.offset, map_side_t::before};
            }
            _map_positions(editor->_batch.data, editor->_batch.length, positions, count, room);
            bool moved = false;
            for (uint32_t index = 0; index < caret_count; index++)
            {
                caret_t *caret = &slot->carets.data[index];
                bool empty = caret->anchor == caret->head;
                bool forward = caret->head >= caret->anchor;
                uint32_t low = positions[index * 2].offset;
                uint32_t high = positions[index * 2 + 1].offset;
                if (!empty && high <= low)
                {
                    low = high; // every byte it named was removed: a caret where it stood
                }
                high = maximum(high, low);
                uint32_t was_anchor = caret->anchor;
                uint32_t was_head = caret->head;
                caret->anchor = forward ? low : high;
                caret->head = forward ? high : low;
                if (caret->head != was_head)
                {
                    caret->desired_x = 0; // the column it was aiming at is not this one; take it from the head again
                }
                moved = moved || caret->anchor != was_anchor || caret->head != was_head;
            }
            if (slot->composition.active && positions[count - 1].offset != slot->composition.offset)
            {
                // The preedit is not in the buffer, so it cannot be edited into - but where it is
                // shown moves with everything else, and the view's line cache keys on this.
                slot->composition.offset = positions[count - 1].offset;
                slot->composition.version++;
                moved = true;
            }
            uint32_t before_merge = slot->carets.length;
            _normalise_carets(editor->buffer, &slot->carets);
            _clear_pending_closers(slot);
            if (moved || slot->carets.length != before_merge)
            {
                slot->version++;
            }
        }

        // Every live mark through what the command wrote, in one sweep: an anchor's position under
        // its side and the bytes it watches as a decoration, a range's two ends as a decoration. A
        // mark whose watched bytes, or whose range, went entirely goes with them.
        static void _map_marks(editor_t *editor, _mapped_t *positions, int64_t *room)
        {
            uint32_t count = 0;
            for (uint32_t index = 0; index < editor->_marks.length; index++)
            {
                count += editor->_marks.data[index].generation ? 3 : 0;
            }
            if (!count)
            {
                return;
            }
            uint32_t at = 0;
            for (uint32_t index = 0; index < editor->_marks.length; index++)
            {
                const _mark_slot_t &slot = editor->_marks.data[index];
                if (!slot.generation)
                {
                    continue;
                }
                bool empty = slot.begin == slot.end;
                positions[at++] = {slot.offset, slot.side};
                positions[at++] = {slot.begin, empty ? map_side_t::before : map_side_t::after};
                positions[at++] = {slot.end, map_side_t::before};
            }
            _map_positions(editor->_batch.data, editor->_batch.length, positions, count, room);
            uint32_t length = buffer_length(editor->buffer);
            at = 0;
            for (uint32_t index = 0; index < editor->_marks.length; index++)
            {
                _mark_slot_t *slot = &editor->_marks.data[index];
                if (!slot->generation)
                {
                    continue;
                }
                uint32_t offset = minimum(positions[at].offset, length);
                uint32_t begin = minimum(positions[at + 1].offset, length);
                uint32_t end = minimum(positions[at + 2].offset, length);
                at += 3;
                if (slot->begin != slot->end && end <= begin)
                {
                    _mark_free(editor, index); // every byte it named was deleted, and so is it
                    continue;
                }
                slot->begin = begin;
                slot->end = maximum(end, begin);
                slot->offset = offset;
            }
        }

        // The end of every command that wrote: each set but `placed` - the one whose carets the
        // command put where it wanted them - moved through everything the command wrote, at once,
        // and **every** mark, the placed set's included (only carets are placed), then the batch
        // emptied. Never left for a later frame to catch up from the journal, which keeps the last
        // text::EDIT_JOURNAL_ENTRIES edits: one replace-all writes more than that.
        static void _editor_settle(editor_t *editor, caret_set_t placed)
        {
            if (!editor->_batch.length)
            {
                return;
            }
            uint32_t positions_count = _settle_positions(*editor, {}, 0);
            size_t positions_bytes = _settle_positions_bytes(positions_count);
            PYCO_ASSERT(positions_bytes + _settle_room_bytes(editor->_batch.length) <= editor->_settle.capacity); // `_settle_reserve`'s, had before the command wrote
            _mapped_t *positions = (_mapped_t *)editor->_settle.data;
            int64_t *room = (int64_t *)(editor->_settle.data + positions_bytes);
            for (uint32_t index = 0; index < editor->_sets.length; index++)
            {
                _caret_set_slot_t *slot = &editor->_sets.data[index];
                if (!slot->generation || _same_set({index, slot->generation}, placed))
                {
                    continue;
                }
                _map_set(editor, slot, positions, room);
            }
            _map_marks(editor, positions, room);
            _bridges_settle(editor);
            list_clear(&editor->_batch);
        }

        // **The one door every editor-level edit writes through**: the bytes replaced, the undo
        // told, and the edit kept for the settle that moves every other set at the command's end -
        // each into room `_editor_reserve` had for the whole command, so none of it is refused.
        static void _editor_write(editor_t *editor, uint32_t begin, uint32_t end, string_t inserted)
        {
            _undo_record(&editor->undo, editor->buffer, begin, end, inserted); // first, while the bytes it removes are there to read
            bool written = buffer_replace(&editor->buffer, begin, end, inserted);
            PYCO_ASSERT(written); // every caller asked `_editor_reserve` for its whole command before anything was written
            edit_record_t record = {};
            record.offset = begin;
            record.removed_length = end - begin;
            record.inserted_length = inserted.length;
            list_push(&editor->_batch, record);
        }

        // ---- the carets of a set ----------------------------------------------------------------

        uint32_t editor_caret_count(const editor_t &editor, caret_set_t set)
        {
            const _caret_set_slot_t *slot = _slot(editor, set);
            return slot ? slot->carets.length : 0;
        }

        caret_t editor_caret(const editor_t &editor, caret_set_t set, uint32_t index)
        {
            const _caret_set_slot_t *slot = _slot(editor, set);
            return slot && index < slot->carets.length ? slot->carets.data[index] : caret_t{};
        }

        void editor_set_carets(editor_t *editor, caret_set_t set, const caret_t *carets, uint32_t count)
        {
            _caret_set_slot_t *slot = _slot(editor, set);
            if (!slot)
            {
                return;
            }
            // **The room first, then the clear**: every caret kept, and the one a set never goes without
            // (`_normalise_carets`), had before anything of the set changes - refused, said, the set as it was.
            uint32_t kept = maximum(minimum(count, MAXIMUM_CARETS), 1u);
            if (!list_reserve(&slot->carets, kept))
            {
                set_error("editor_set_carets: the room for %u caret(s) was refused: the set's carets are left as they were", kept);
                return;
            }
            _clear_pending_closers(slot);
            _undo_break(&editor->undo, set); // where the carets are put is where the next typing run begins
            list_clear(&slot->carets);
            uint32_t length = buffer_length(editor->buffer);
            for (uint32_t index = 0; index < count && index < MAXIMUM_CARETS; index++)
            {
                caret_t caret = carets[index];
                caret.anchor = _grapheme_start(*editor, minimum(caret.anchor, length)); // a caret inside a cluster is never one: what is typed there splits it
                caret.head = _grapheme_start(*editor, minimum(caret.head, length));
                list_push_reserved(&slot->carets) = caret; // into the room had above
            }
            _normalise_carets(editor->buffer, &slot->carets);
            _placed(slot);
        }

        bool _editor_marks_room(editor_t *editor, uint32_t count) { return list_reserve_more(&editor->_marks, count); }

        bool _editor_carets_room(editor_t *editor, caret_set_t set, uint32_t count)
        {
            _caret_set_slot_t *slot = _slot(editor, set);
            return slot && list_reserve(&slot->carets, maximum(minimum(count, MAXIMUM_CARETS), 1u)); // editor_set_carets' own room
        }

        void editor_set_selection(editor_t *editor, caret_set_t set, uint32_t anchor, uint32_t head)
        {
            caret_t caret = {};
            caret.anchor = anchor;
            caret.head = head;
            editor_set_carets(editor, set, &caret, 1);
        }

        bool editor_has_selection(const editor_t &editor, caret_set_t set)
        {
            const _caret_set_slot_t *slot = _slot(editor, set);
            for (uint32_t index = 0; slot && index < slot->carets.length; index++)
            {
                if (slot->carets.data[index].anchor != slot->carets.data[index].head)
                {
                    return true;
                }
            }
            return false;
        }

        // Measured, then written into one copy sized exactly - every string_t this module returns is
        // freed with its length plus one - and `{}`, said, when that copy is refused.
        string_t editor_selected_text(const editor_t &editor, caret_set_t set, allocator_t *allocator)
        {
            const _caret_set_slot_t *slot = _slot(editor, set);
            string_t ending = string(editor.options.line_ending == line_ending_t::carriage_return_line_feed ? "\r\n" : "\n");
            uint64_t length = 0;
            bool any = false;
            for (uint32_t index = 0; slot && index < slot->carets.length; index++)
            {
                const caret_t &caret = slot->carets.data[index];
                if (caret.anchor != caret.head)
                {
                    length += (any ? ending.length : 0) + (_caret_high(caret) - _caret_low(caret));
                    any = true;
                }
            }
            char *bytes = length <= UINT32_MAX - 1 ? allocate_array<char>(allocator, (size_t)length + 1) : nullptr;
            if (!bytes)
            {
                set_error("editor_selected_text: the room for %llu bytes was refused", (unsigned long long)length);
                return {};
            }
            uint32_t written = 0;
            for (uint32_t index = 0; slot && index < slot->carets.length; index++)
            {
                const caret_t &caret = slot->carets.data[index];
                if (caret.anchor == caret.head)
                {
                    continue;
                }
                if (written)
                {
                    memcpy(bytes + written, ending.data, ending.length);
                    written += ending.length;
                }
                written += buffer_read(editor.buffer, _caret_low(caret), _caret_high(caret), bytes + written, _caret_high(caret) - _caret_low(caret));
            }
            bytes[written] = 0;
            return {bytes, written};
        }

        // ---- edits -------------------------------------------------------------------------

        struct _edit_t // replace [begin, end) with `text`
        {
            uint32_t begin, end;
            string_t text;
            bool skip;                   // the filter refused this caret's insertion: it keeps its selection and nothing is written
            bool place;                  // where this edit leaves its caret is the caller's, not "after everything it inserted": a new line's indentation, a pair the caret sits inside, a selection a pair wrapped
            uint32_t anchor_at, head_at; // bytes past the edit's begin
        };

        // The line breaks a single-line buffer may not hold. Split out of `_filter` because it is
        // the buffer's **invariant** and not the caller's policy - a field's write-back, its caret
        // arithmetic and `editor_line_text` all assume one line - so every path that writes applies
        // it, including the ones that let a host supply its own filtering.
        // False, said, when the room for the stripped copy is refused: a refusal, never
        // read as a text that became empty.
        static bool _strip_line_breaks(const editor_t &editor, string_t inserted, string_t *out)
        {
            *out = inserted;
            if (!editor.options.single_line || !inserted.length)
            {
                return true;
            }
            allocator_t *scratch = allocator_temporary(); // rewound by the host, never owned here
            list_t<char> stripped = {};
            list_init(&stripped, scratch);
            if (!list_reserve(&stripped, inserted.length + 1))
            {
                set_error("editor: the room to strip a line's breaks from %u bytes was refused", inserted.length);
                return false;
            }
            for (uint32_t index = 0; index < inserted.length; index++)
            {
                if (inserted.data[index] != '\n' && inserted.data[index] != '\r')
                {
                    list_push(&stripped, inserted.data[index]);
                }
            }
            list_push(&stripped, (char)0);
            *out = {stripped.data, stripped.length - 1};
            return true;
        }

        // Every insertion the person makes passes here: the strip above, then the caller's filter
        // may refuse or rewrite, and what survives is capped by the room left. An edit that did
        // not come from the keyboard takes the strip unconditionally and this only when it is not
        // a host that has already asked (`_editor_replace`).
        // ... and `*refused` set, apart from a text the strip or the filter declined, when the
        // strip's room was refused: the command is refused whole then, never one caret skipped.
        static bool _filter(const editor_t &editor, string_t inserted, string_t *out, bool *refused)
        {
            allocator_t *scratch = allocator_temporary(); // the filter's: rewound by the host, never owned here
            string_t text = {};
            if (!_strip_line_breaks(editor, inserted, &text))
            {
                *refused = true;
                return false;
            }
            if (!text.length)
            {
                return false;
            }
            if (editor.options.filter.accept)
            {
                string_t replacement = {};
                switch (editor.options.filter.accept(editor.options.filter.user_data, text, &replacement, scratch))
                {
                case filter_answer_t::accepted:
                    break;
                case filter_answer_t::declined:
                    return false;
                case filter_answer_t::refused:
                    *refused = true; // its room, said by the filter: the command refused whole, as the strip's
                    return false;
                }
                if (replacement.data)
                {
                    text = replacement;
                }
            }
            *out = text;
            return text.length != 0;
        }

        // The insertion trimmed to the room a maximum length leaves, cut at a cluster boundary so
        // a capped field never stores half a character.
        static string_t _cap(string_t text, uint32_t room)
        {
            if (text.length <= room)
            {
                return text;
            }
            uint32_t cut = 0;
            for (uint32_t position = 0; position <= room && position <= text.length;)
            {
                cut = position;
                uint32_t next = next_grapheme(text, position);
                if (next <= position || next > room)
                {
                    break;
                }
                position = next;
            }
            return {text.data, cut};
        }

        // What a set of edits takes out and puts in, before any of it is written: the bytes each
        // removes past what the ones before it already took - two carets can name one range, and
        // the loops below take it once (`clipped`) - every byte each writes and the line feeds in
        // them, and how many write. A refused caret's edit writes nothing. What `_editor_reserve`
        // is asked for, with the carets the command may leave.
        static _command_room_t _edits_room(const _edit_t *edits, uint32_t count, bool clipped, uint32_t carets)
        {
            _command_room_t room = {};
            room.carets = carets;
            uint32_t consumed = 0;
            for (uint32_t index = 0; index < count; index++)
            {
                if (edits[index].skip)
                {
                    continue;
                }
                uint32_t begin = clipped ? maximum(edits[index].begin, consumed) : edits[index].begin;
                uint32_t end = maximum(edits[index].end, begin);
                if (clipped)
                {
                    consumed = maximum(consumed, edits[index].end);
                }
                room.edits++;
                room.removed += end - begin;
                room.inserted += edits[index].text.length;
                room.feeds += _count_feeds(edits[index].text);
            }
            return room;
        }

        bool _editor_reserve(editor_t *editor, caret_set_t set, const _command_room_t &room, bool honour_cap)
        {
            uint64_t length = buffer_length(editor->buffer);
            if (!_text_room(length, editor->undo.text.length, room.removed, room.inserted))
            {
                set_error("editor: %llu bytes would carry the text or its history past BUFFER_MAXIMUM_LENGTH", (unsigned long long)room.inserted);
                return false;
            }
            if (honour_cap && editor->options.maximum_length && length - minimum(room.removed, length) + room.inserted > editor->options.maximum_length)
            {
                return false; // the field's cap: its policy, not a failure
            }
            const _caret_set_slot_t *slot = _slot(*editor, set);
            uint32_t carets_before = slot ? slot->carets.length : 0;
            if (!_buffer_reserve(&editor->buffer, room.edits, room.inserted, room.feeds) ||
                !_undo_reserve(&editor->undo, (uint32_t)minimum<uint64_t>((uint64_t)carets_before + room.carets, UINT32_MAX), room.edits, room.removed + room.inserted) ||
                !_settle_reserve(editor, set, room.carets, editor->_batch.length + room.edits))
            {
                return false;
            }
            // The acting set's own carets need no room: a command leaves it at most as many as it
            // began with - one an edit, and the line commands merge them - so they go back into
            // the list they came out of, as the put-backs in `_apply_edits` and `_apply_raw_edits`
            // assert.
            if (!list_reserve(&editor->_batch, (uint32_t)minimum<uint64_t>((uint64_t)editor->_batch.length + room.edits, UINT32_MAX)))
            {
                set_error("editor: the room for a command of %u edit(s) was refused", room.edits);
                return false;
            }
            return true;
        }

        // `*refused`, when asked, says the command was refused - past the limit or at a refused
        // allocation - apart from one that changed nothing, so a caller keeps what it would have let go.
        static bool _apply_edits(editor_t *editor, caret_set_t set, const _edit_t *edits, uint32_t count, undo_kind_t kind, float64_t time, bool *refused = nullptr)
        {
            _caret_set_slot_t *slot = _slot(editor, set);
            if (!count || !slot)
            {
                return false;
            }
            // The buffer's limit refuses the whole command; `maximum_length` caps each caret's
            // text below instead, which is what a person typing into a capped field sees. Its own
            // lists - where each caret goes, and where they all were - are had before the history
            // opens, and the command's room after them: refused, nothing has changed.
            allocator_t *allocator = editor->allocator;
            list_t<caret_t> placed = {};
            list_init(&placed, allocator);
            list_t<caret_t> original = {};
            list_init(&original, allocator);
            bool reserved = list_reserve(&placed, count) && list_reserve(&original, slot->carets.length);
            if (!reserved)
            {
                set_error("editor: the room to place %u caret(s) was refused", count);
            }
            if (!reserved || !_editor_reserve(editor, set, _edits_room(edits, count, true, count), false))
            {
                list_free(&placed);
                list_free(&original);
                if (refused)
                {
                    *refused = true;
                }
                return false;
            }
            _undo_begin(&editor->undo, set, kind, slot->carets.data, slot->carets.length, time, editor->options.undo_coalesce_interval);
            int64_t delta = 0;
            bool changed = false;
            for (uint32_t index = 0; index < slot->carets.length; index++)
            {
                list_push(&original, slot->carets.data[index]);
            }
            uint32_t consumed = 0; // how far the edits before this one reached, in the original text
            for (uint32_t index = 0; index < count; index++)
            {
                if (edits[index].skip)
                {
                    caret_t kept = index < original.length ? original.data[index] : caret_t{};
                    if (edits[index].place)
                    {
                        // nothing is written and the caret still moves: a closer typed over the one
                        // the pair rule wrote steps past it
                        kept.anchor = edits[index].begin + edits[index].anchor_at;
                        kept.head = edits[index].begin + edits[index].head_at;
                    }
                    kept.anchor = (uint32_t)((int64_t)kept.anchor + delta);
                    kept.head = (uint32_t)((int64_t)kept.head + delta);
                    list_push(&placed, kept);
                    continue;
                }
                // Two carets can name the same range - both on one line when the line is deleted -
                // and the second must not reach back over what the first already took.
                uint32_t raw_begin = maximum(edits[index].begin, consumed);
                uint32_t raw_end = maximum(edits[index].end, raw_begin);
                consumed = maximum(consumed, edits[index].end);
                uint32_t begin = (uint32_t)((int64_t)raw_begin + delta);
                uint32_t end = (uint32_t)((int64_t)raw_end + delta);
                string_t inserted = edits[index].text;
                if (editor->options.maximum_length)
                {
                    uint32_t after = buffer_length(editor->buffer) - (end - begin);
                    uint32_t room = editor->options.maximum_length > after ? editor->options.maximum_length - after : 0;
                    inserted = _cap(inserted, room);
                }
                if (begin != end || inserted.length)
                {
                    _editor_write(editor, begin, end, inserted); // the room was asked for the whole command above
                    changed = true;
                }
                caret_t caret = {};
                caret.head = begin + inserted.length;
                caret.anchor = caret.head;
                if (edits[index].place)
                {
                    caret.anchor = begin + minimum(edits[index].anchor_at, inserted.length);
                    caret.head = begin + minimum(edits[index].head_at, inserted.length);
                }
                list_push(&placed, caret);
                delta += (int64_t)inserted.length - (int64_t)(end - begin);
            }
            // A command leaves the set at most the carets it began with - one an edit - so they
            // go back into the list's own room, and nothing reserved it.
            PYCO_ASSERT(placed.length <= slot->carets.capacity);
            list_clear(&slot->carets);
            for (uint32_t index = 0; index < placed.length; index++)
            {
                list_push(&slot->carets, placed.data[index]);
            }
            list_free(&placed);
            _normalise_carets(editor->buffer, &slot->carets);
            _undo_end(&editor->undo, slot->carets.data, slot->carets.length, editor->options.undo_limit);
            _editor_settle(editor, set);
            if (!changed)
            {
                // Nothing was written and the carets may still have moved - a closer typed over the
                // one the pair rule wrote is exactly that - and a command that moved a caret did
                // something, so it is consumed and the version follows it.
                bool moved = slot->carets.length != original.length;
                for (uint32_t index = 0; !moved && index < slot->carets.length; index++)
                {
                    moved = slot->carets.data[index].anchor != original.data[index].anchor || slot->carets.data[index].head != original.data[index].head;
                }
                changed = moved;
            }
            list_free(&original);
            if (changed)
            {
                _placed(slot);
            }
            return changed;
        }

        // ---- bracket pairs and the indentation a new line keeps ------------------------------
        // `pairs` is openers and closers alternating, read as codepoints, so a pair is whatever
        // can be typed: "()[]{}\"\"" is four of them and the last has one character on both sides -
        // which is why "does this close what the rule wrote?" is asked before "is this an opener?".

        static uint32_t _pair_closer(const editor_t &editor, uint32_t opener)
        {
            string_t pairs = editor.options.pairs;
            uint32_t offset = 0;
            while (offset < pairs.length)
            {
                uint32_t first = 0;
                uint32_t second = 0;
                uint32_t middle = decode(pairs, offset, &first);
                if (middle >= pairs.length)
                {
                    break; // an odd number of characters: the last one has no closer
                }
                offset = decode(pairs, middle, &second);
                if (first == opener)
                {
                    return second;
                }
            }
            return 0;
        }

        // The one codepoint a typed insertion is, or 0: the pair rule is a rule about a keystroke,
        // never about a paste.
        static uint32_t _single_codepoint(string_t text)
        {
            uint32_t codepoint = 0;
            uint32_t after = decode(text, 0, &codepoint);
            return after == text.length ? codepoint : 0;
        }

        static uint32_t _codepoint_at(const editor_t &editor, uint32_t offset)
        {
            char bytes[8] = {};
            uint32_t read = buffer_read(editor.buffer, offset, minimum(offset + 4, buffer_length(editor.buffer)), bytes, sizeof(bytes));
            uint32_t codepoint = 0;
            decode({bytes, read}, 0, &codepoint);
            return codepoint;
        }

        static uint32_t _codepoint_before(const editor_t &editor, uint32_t offset)
        {
            uint32_t begin = offset > 4 ? offset - 4 : 0;
            char bytes[8] = {};
            uint32_t read = buffer_read(editor.buffer, begin, offset, bytes, sizeof(bytes));
            uint32_t codepoint = 0;
            _decode_previous({bytes, read}, read, &codepoint);
            return codepoint;
        }

        // The whitespace the caret's line begins with, up to the caret: what auto_indent carries
        // onto the line below.
        static string_t _leading_whitespace(const editor_t &editor, uint32_t offset, allocator_t *allocator)
        {
            uint32_t line = buffer_line_of(editor.buffer, offset);
            uint32_t begin = _line_start(editor, line);
            uint32_t end = begin;
            while (end < offset)
            {
                char character = buffer_at(editor.buffer, end);
                if (character != ' ' && character != '\t')
                {
                    break;
                }
                end++;
            }
            return buffer_text(editor.buffer, begin, end, allocator);
        }

        // The bytes a command writes, gathered before it writes them: each push has its room first,
        // and answers false, nothing pushed, when that is refused.
        static bool _push_string(list_t<char> *bytes, string_t text)
        {
            if (!list_reserve(bytes, (uint32_t)minimum<uint64_t>((uint64_t)bytes->length + text.length, UINT32_MAX)))
            {
                return false;
            }
            for (uint32_t index = 0; index < text.length; index++)
            {
                list_push(bytes, text.data[index]);
            }
            return true;
        }

        static bool _push_codepoint(list_t<char> *bytes, uint32_t codepoint)
        {
            char encoded[4] = {};
            uint32_t written = encode(codepoint, encoded);
            return _push_string(bytes, {encoded, written});
        }

        // ---- indentation by columns ------------------------------------------

        static uint32_t _tab_columns(const indentation_t &indentation) { return indentation.tab_width ? indentation.tab_width : 4; }

        // One level: `width` spaces, or one tab. 0 - no tabs and no width - is no indentation.
        static uint32_t _level_columns(const indentation_t &indentation) { return indentation.tabs ? _tab_columns(indentation) : indentation.width; }

        // The column after one more grapheme: a tab to the next multiple of the tab width, anything
        // else one - as the indent guides count them.
        static uint32_t _column_after(uint32_t column, bool tab, uint32_t tab_columns) { return tab ? column + tab_columns - column % tab_columns : column + 1; }

        // `columns` of leading whitespace in the indentation's kind: spaces as that many; tabs as
        // whole tabs and the remainder as spaces, which is what keeps alignment under tabs.
        static bool _push_indentation(list_t<char> *out, uint32_t columns, const indentation_t &indentation)
        {
            uint32_t tab = _tab_columns(indentation);
            uint32_t tabs = indentation.tabs ? columns / tab : 0;
            if (!list_reserve(out, (uint32_t)minimum<uint64_t>((uint64_t)out->length + tabs + (columns - tabs * tab), UINT32_MAX)))
            {
                return false;
            }
            for (uint32_t index = 0; index < tabs; index++)
            {
                list_push(out, '\t');
            }
            for (uint32_t index = tabs * tab; index < columns; index++)
            {
                list_push(out, ' ');
            }
            return true;
        }

        // ---- insertion and deletion ----------------------------------------------------------

        // Every insertion at every caret: the filter first, then - for a keystroke, never for a
        // paste - the bracket pair rule or the indentation a new line keeps, then one transaction.
        // `*refused_out`, when asked, says the insertion was refused - its room, or the command's - apart
        // from one that wrote nothing, so a caller keeps what it would have let go.
        static bool _insert_at_carets(editor_t *editor, caret_set_t set, string_t text, undo_kind_t kind, float64_t time, const string_t *per_caret, bool newline = false, bool *refused_out = nullptr)
        {
            _caret_set_slot_t *slot = _slot(editor, set);
            if (editor->options.read_only)
            {
                _clear_pending_closers(slot);
                return false;
            }
            // Its lists, one entry a caret, had before any is pushed; the bytes it writes gathered
            // with each push asked, and the text it reads asked too - a refusal anywhere refuses the
            // whole command before anything is written, said once.
            allocator_t *scratch = editor->allocator;
            list_t<_edit_t> edits = {};
            list_init(&edits, scratch);
            list_t<char> owned = {};
            list_init(&owned, scratch);
            list_t<uint32_t> offsets = {};
            list_init(&offsets, scratch);
            list_t<uint32_t> lengths = {};
            list_init(&lengths, scratch);
            list_t<uint32_t> closers = {}; // what the pair rule wrote at each caret, for the next keystroke to type over
            list_init(&closers, scratch);
            uint32_t carets = slot->carets.length;
            bool held = list_reserve(&edits, carets) && list_reserve(&offsets, carets) && list_reserve(&lengths, carets) && list_reserve(&closers, carets) && list_reserve(&slot->pending_closers, carets);
            bool pairs = editor->options.pairs.length != 0 && !per_caret;
            bool any = false;
            bool refused = false; // the strip's room, said by it
            bool said = false;    // a read buffer_text refused, said by it
            for (uint32_t index = 0; index < carets && held && !refused; index++)
            {
                string_t wanted = per_caret ? per_caret[index] : text;
                string_t filtered = {};
                bool accepted = _filter(*editor, wanted, &filtered, &refused);
                const caret_t &caret = slot->carets.data[index];
                _edit_t edit = {};
                edit.begin = _caret_low(caret);
                edit.end = _caret_high(caret);
                list_push(&offsets, owned.length);
                list_push(&closers, 0u);
                if (!accepted)
                {
                    // The filter said no. That caret is left exactly as it was, selection and all:
                    // a refused character must not be able to empty a field that had its text
                    // selected. A pair is never written for what the filter refused either.
                    edit.skip = true;
                    list_push(&lengths, owned.length - offsets.data[offsets.length - 1]);
                    list_push(&edits, edit);
                    continue;
                }
                any = true;
                uint32_t typed = pairs ? _single_codepoint(filtered) : 0;
                uint32_t pending = index < slot->pending_closers.length ? slot->pending_closers.data[index] : 0;
                uint32_t closer = typed ? _pair_closer(*editor, typed) : 0;
                if (typed && edit.begin == edit.end && pending == typed && _codepoint_at(*editor, edit.begin) == typed)
                {
                    // The closer the rule wrote, typed over: nothing is inserted and the caret
                    // steps past it, which is what makes the pair rule invisible to type through.
                    char encoded[4] = {};
                    edit.skip = true;
                    edit.place = true;
                    edit.anchor_at = edit.head_at = encode(typed, encoded);
                }
                else if (closer && edit.begin != edit.end)
                {
                    // An opener typed over a selection wraps it, and the selection survives.
                    string_t selected = buffer_text(editor->buffer, edit.begin, edit.end, scratch);
                    said = !selected.data;
                    held = selected.data && _push_string(&owned, filtered) && _push_string(&owned, selected) && _push_codepoint(&owned, closer);
                    edit.place = true;
                    edit.anchor_at = filtered.length;
                    edit.head_at = filtered.length + selected.length;
                    if (selected.data)
                    {
                        free(scratch, (void *)selected.data, selected.length + 1);
                    }
                }
                else if (closer)
                {
                    held = _push_string(&owned, filtered) && _push_codepoint(&owned, closer);
                    edit.place = true;
                    edit.anchor_at = edit.head_at = filtered.length;
                    closers.data[index] = closer;
                }
                else if (newline && editor->options.auto_indent)
                {
                    // The line below keeps this line's indentation; one step more when the caret
                    // has just opened a bracket, and when that bracket's closer is right behind
                    // the caret it is pushed onto a third line at the old indentation - the shape
                    // every editor makes.
                    string_t indentation = _leading_whitespace(*editor, edit.begin, scratch);
                    uint32_t opener = editor->options.pairs.length ? _codepoint_before(*editor, edit.begin) : 0;
                    uint32_t opened = opener ? _pair_closer(*editor, opener) : 0;
                    bool block = opened != 0 && opened != opener; // a quote is not a block: its two sides are one character
                    said = !indentation.data;
                    held = indentation.data && _push_string(&owned, filtered) && _push_string(&owned, indentation);
                    if (held && block)
                    {
                        held = _push_indentation(&owned, _level_columns(editor->options.indentation), editor->options.indentation); // one level, after the line's own
                    }
                    edit.place = true;
                    edit.anchor_at = edit.head_at = owned.length - offsets.data[offsets.length - 1];
                    if (held && block && _codepoint_at(*editor, edit.begin) == opened)
                    {
                        held = _push_string(&owned, filtered) && _push_string(&owned, indentation);
                    }
                    if (indentation.data)
                    {
                        free(scratch, (void *)indentation.data, indentation.length + 1);
                    }
                }
                else
                {
                    held = _push_string(&owned, filtered);
                }
                list_push(&lengths, owned.length - offsets.data[offsets.length - 1]);
                list_push(&edits, edit);
            }
            if (!held && !said)
            {
                set_error("editor: the room to gather what %u caret(s) insert was refused", carets);
            }
            for (uint32_t index = 0; index < edits.length; index++)
            {
                edits.data[index].text = {owned.data + offsets.data[index], lengths.data[index]};
            }
            bool command_refused = false;
            bool changed = held && !refused && any && _apply_edits(editor, set, edits.data, edits.length, kind, time, &command_refused);
            if (refused_out)
            {
                *refused_out = !held || refused || command_refused;
            }
            if (held && !refused && !command_refused)
            {
                _clear_pending_closers(slot); // a refused command leaves them, as it leaves everything
            }
            if (changed && slot->carets.length == closers.length)
            {
                for (uint32_t index = 0; index < closers.length; index++)
                {
                    list_push(&slot->pending_closers, closers.data[index]); // into the room had above. The carets came out of the edits in order; a merge is answered by the count
                }
            }
            list_free(&edits);
            list_free(&owned);
            list_free(&offsets);
            list_free(&lengths);
            list_free(&closers);
            return changed;
        }

        enum class _delete_t : uint32_t
        {
            backward = 0,
            forward,
            word_backward,
            word_forward,
            line,
            to_line_begin,
            to_line_end,
        };

        static bool _delete_at_carets(editor_t *editor, caret_set_t set, _delete_t kind, float64_t time)
        {
            _caret_set_slot_t *slot = _slot(editor, set);
            if (editor->options.read_only)
            {
                return false;
            }
            allocator_t *scratch = editor->allocator;
            list_t<_edit_t> edits = {};
            list_init(&edits, scratch);
            if (!list_reserve(&edits, slot->carets.length)) // one edit a caret, had before any is pushed
            {
                set_error("editor: the room to delete at %u caret(s) was refused", slot->carets.length);
                return false;
            }
            bool any = false;
            for (uint32_t index = 0; index < slot->carets.length; index++)
            {
                const caret_t &caret = slot->carets.data[index];
                _edit_t edit = {};
                edit.begin = _caret_low(caret);
                edit.end = _caret_high(caret);
                if (edit.begin == edit.end)
                {
                    switch (kind)
                    {
                    case _delete_t::backward:
                    {
                        edit.begin = _grapheme_left(*editor, edit.begin);
                        // In leading spaces, back to the previous stop, the mirror
                        // of Tab's jump: with nothing but spaces before the caret on its line, in
                        // either kind of document, to the previous multiple of a level's columns -
                        // one space at least, and never past one that is not a space. A tab before
                        // the caret, or no indentation at all, is one character.
                        uint32_t level = _level_columns(editor->options.indentation);
                        uint32_t line_begin = _line_start(*editor, buffer_line_of(editor->buffer, edit.end));
                        uint32_t spaces = 0;
                        while (line_begin + spaces < edit.end && buffer_at(editor->buffer, line_begin + spaces) == ' ')
                        {
                            spaces++;
                        }
                        if (level && spaces && line_begin + spaces == edit.end)
                        {
                            edit.begin = line_begin + (spaces - 1) / level * level;
                        }
                        // Backspace between a pair the rule wrote takes both: the question is
                        // asked of the text, so it is answered the same way for a pair the person
                        // typed round something and then emptied.
                        if (editor->options.pairs.length)
                        {
                            uint32_t opener = _codepoint_before(*editor, edit.end);
                            uint32_t closer = opener ? _pair_closer(*editor, opener) : 0;
                            if (closer && _codepoint_at(*editor, edit.end) == closer)
                            {
                                char encoded[4] = {};
                                edit.end += encode(closer, encoded);
                            }
                        }
                        break;
                    }
                    case _delete_t::forward:
                        edit.end = _grapheme_right(*editor, edit.end);
                        break;
                    case _delete_t::word_backward:
                        edit.begin = _word_left(*editor, edit.begin);
                        break;
                    case _delete_t::word_forward:
                        edit.end = _word_right(*editor, edit.end);
                        break;
                    case _delete_t::line:
                    {
                        uint32_t line = buffer_line_of(editor->buffer, edit.begin);
                        edit.begin = _line_start(*editor, line);
                        edit.end = line + 1 < buffer_line_count(editor->buffer) ? _line_start(*editor, line + 1) : buffer_length(editor->buffer);
                        break;
                    }
                    case _delete_t::to_line_begin:
                        edit.begin = _line_start(*editor, buffer_line_of(editor->buffer, edit.begin));
                        break;
                    case _delete_t::to_line_end:
                        // to the line's end and never over its break: joining two lines is what
                        // join_lines is for, and a kill that swallowed the newline would make the
                        // two commands one.
                        edit.end = _line_finish(*editor, buffer_line_of(editor->buffer, edit.end));
                        break;
                    }
                }
                else if (kind == _delete_t::line)
                {
                    uint32_t first = buffer_line_of(editor->buffer, edit.begin);
                    uint32_t last = buffer_line_of(editor->buffer, edit.end);
                    edit.begin = _line_start(*editor, first);
                    edit.end = last + 1 < buffer_line_count(editor->buffer) ? _line_start(*editor, last + 1) : buffer_length(editor->buffer);
                }
                any = any || edit.begin != edit.end;
                list_push(&edits, edit);
            }
            undo_kind_t undo_kind = kind == _delete_t::backward ? undo_kind_t::delete_backward : (kind == _delete_t::forward ? undo_kind_t::delete_forward : undo_kind_t::none);
            bool changed = any && _apply_edits(editor, set, edits.data, edits.length, undo_kind, time);
            list_free(&edits);
            return changed;
        }

        // ---- motion commands -----------------------------------------------------------------

        enum class _motion_t : uint32_t
        {
            left = 0,
            right,
            up,
            down,
            word_left,
            word_right,
            line_begin,
            line_end,
            paragraph_up,
            paragraph_down,
            document_begin,
            document_end,
            page_up,
            page_down,
        };

        static bool _vertical(_motion_t motion) { return motion == _motion_t::up || motion == _motion_t::down || motion == _motion_t::page_up || motion == _motion_t::page_down; }

        static bool _move(editor_t *editor, caret_set_t set, _motion_t motion, bool extend, const edit_arguments_t &arguments)
        {
            _caret_set_slot_t *slot = _slot(editor, set);
            _undo_break(&editor->undo, set); // a motion ends the typing run, however quickly the next key comes
            uint32_t length = buffer_length(editor->buffer);
            uint32_t lines = buffer_line_count(editor->buffer);
            uint32_t page = arguments.page_lines ? arguments.page_lines : 1;
            bool moved = false;
            for (uint32_t index = 0; index < slot->carets.length; index++)
            {
                caret_t caret = slot->carets.data[index];
                uint32_t from = caret.head;
                uint32_t anchor_before = caret.anchor;
                // A plain left or right with a selection collapses to its edge instead of moving,
                // which is what every editor does and what a person expects after selecting.
                if (!extend && caret.anchor != caret.head && (motion == _motion_t::left || motion == _motion_t::right))
                {
                    caret.head = motion == _motion_t::left ? _caret_low(caret) : _caret_high(caret);
                    caret.anchor = caret.head;
                    caret.desired_x = 0.0f;
                    slot->carets.data[index] = caret;
                    moved = true;
                    continue;
                }
                uint32_t line = buffer_line_of(editor->buffer, caret.head);
                switch (motion)
                {
                case _motion_t::left:
                    caret.head = _grapheme_left(*editor, caret.head);
                    break;
                case _motion_t::right:
                    caret.head = _grapheme_right(*editor, caret.head);
                    break;
                case _motion_t::word_left:
                    caret.head = _word_left(*editor, caret.head);
                    break;
                case _motion_t::word_right:
                    caret.head = _word_right(*editor, caret.head);
                    break;
                case _motion_t::line_begin:
                case _motion_t::line_end:
                {
                    // the ends of the *visual* line when the view wrapped this one, else of the line
                    const paragraph_t *paragraph = _paragraph_of(line, arguments.layout);
                    if (paragraph && paragraph->line_count > 1)
                    {
                        uint32_t begin = _line_start(*editor, line);
                        uint32_t visual = line_of(*paragraph, caret.head - begin); // from the paragraph in hand: fetching it twice could evict it
                        caret.head = begin + (motion == _motion_t::line_begin ? paragraph->lines[visual].byte_begin : paragraph->lines[visual].byte_end);
                        break;
                    }
                    caret.head = motion == _motion_t::line_begin ? _line_start(*editor, line) : _line_finish(*editor, line);
                    break;
                }
                case _motion_t::paragraph_up:
                    caret.head = _paragraph_step(*editor, caret.head, false);
                    break;
                case _motion_t::paragraph_down:
                    caret.head = _paragraph_step(*editor, caret.head, true);
                    break;
                case _motion_t::document_begin:
                    caret.head = 0;
                    break;
                case _motion_t::document_end:
                    caret.head = length;
                    break;
                case _motion_t::up:
                case _motion_t::down:
                case _motion_t::page_up:
                case _motion_t::page_down:
                {
                    uint32_t step = (motion == _motion_t::up || motion == _motion_t::down) ? 1 : page;
                    bool upward = motion == _motion_t::up || motion == _motion_t::page_up;
                    float32_t column = caret.desired_x != 0.0f ? caret.desired_x : _column_of(*editor, caret.head, arguments.layout);
                    uint32_t target = line;
                    uint32_t visual = _visual_of(*editor, caret.head, arguments.layout);
                    bool ran_out = false;
                    for (uint32_t remaining = step; remaining && !ran_out; remaining--)
                    {
                        if (upward)
                        {
                            if (visual)
                            {
                                visual--;
                                continue;
                            }
                            if (!target)
                            {
                                ran_out = true;
                                break;
                            }
                            target--;
                            visual = _visual_count(target, arguments.layout) - 1;
                            continue;
                        }
                        if (visual + 1 < _visual_count(target, arguments.layout))
                        {
                            visual++;
                            continue;
                        }
                        if (target + 1 >= lines)
                        {
                            ran_out = true;
                            break;
                        }
                        target++;
                        visual = 0;
                    }
                    if (ran_out) // the top or the bottom: the caret goes to the very end, as every editor does
                    {
                        caret.head = upward ? 0 : length;
                        caret.desired_x = column;
                        break;
                    }
                    uint32_t offset = _offset_at_column(*editor, target, column, arguments.layout, visual);
                    caret.head = minimum(offset, _line_finish(*editor, target));
                    caret.desired_x = column;
                    break;
                }
                }
                if (!_vertical(motion))
                {
                    caret.desired_x = 0.0f;
                }
                if (!extend)
                {
                    caret.anchor = caret.head;
                }
                moved = moved || caret.head != from || caret.anchor != anchor_before;
                slot->carets.data[index] = caret;
            }
            _normalise_carets(editor->buffer, &slot->carets);
            if (moved)
            {
                _placed(slot); // a command that moved nothing is not a change a view has to redraw for
            }
            return moved;
        }

        // ---- selection commands ---------------------------------------------------------------

        static void _select_word_at(const editor_t &editor, uint32_t offset, uint32_t *begin, uint32_t *end)
        {
            _text_source_t line;
            _line_source(editor, offset, &line);
            // The word under the caret and never the one before it: previous_word from the first
            // byte of a word steps back across the whitespace to the word behind, which is what a
            // double click on a word's first letter used to select along with the indentation.
            _source_word_at(&line, minimum(offset, line.end), begin, end);
        }

        static bool _add_caret(editor_t *editor, caret_set_t set, bool below, const edit_arguments_t &arguments)
        {
            _caret_set_slot_t *slot = _slot(editor, set);
            if (slot->carets.length >= MAXIMUM_CARETS)
            {
                return false;
            }
            _undo_break(&editor->undo, set);
            uint32_t lines = buffer_line_count(editor->buffer);
            const caret_t *edge = &slot->carets.data[below ? slot->carets.length - 1 : 0];
            uint32_t line = buffer_line_of(editor->buffer, edge->head);
            if ((below && line + 1 >= lines) || (!below && !line))
            {
                return false;
            }
            float32_t column = edge->desired_x != 0.0f ? edge->desired_x : _column_of(*editor, edge->head, arguments.layout);
            uint32_t target = below ? line + 1 : line - 1;
            caret_t caret = {};
            caret.head = minimum(_offset_at_column(*editor, target, column, arguments.layout, 0), _line_finish(*editor, target));
            caret.anchor = caret.head;
            caret.desired_x = column;
            if (!list_push(&slot->carets, caret))
            {
                set_error("editor: the room for caret %u was refused", slot->carets.length + 1);
                return false; // the carets as they were
            }
            _normalise_carets(editor->buffer, &slot->carets);
            _placed(slot);
            return true;
        }

        static bool _add_caret_at_next_match(editor_t *editor, caret_set_t set)
        {
            _caret_set_slot_t *slot = _slot(editor, set);
            if (slot->carets.length >= MAXIMUM_CARETS)
            {
                return false;
            }
            _undo_break(&editor->undo, set);
            allocator_t *allocator = editor->allocator;
            caret_t *primary = &slot->carets.data[0];
            if (primary->anchor == primary->head) // nothing selected yet: the word under the caret becomes the search
            {
                uint32_t begin = 0;
                uint32_t end = 0;
                _select_word_at(*editor, primary->head, &begin, &end);
                if (begin == end)
                {
                    return false;
                }
                primary->anchor = begin;
                primary->head = end;
                _placed(slot);
                return true;
            }
            string_t needle = buffer_text(editor->buffer, _caret_low(*primary), _caret_high(*primary), allocator);
            if (!needle.data)
            {
                return false; // refused, and said: the carets as they were
            }
            uint32_t furthest = 0;
            for (uint32_t index = 0; index < slot->carets.length; index++)
            {
                furthest = maximum(furthest, _caret_high(slot->carets.data[index]));
            }
            uint32_t at = 0;
            bool found = buffer_find(editor->buffer, needle, furthest, {}, &at);
            if (!found)
            {
                found = buffer_find(editor->buffer, needle, 0, {}, &at); // around, as a search does
            }
            bool added = false;
            if (found)
            {
                bool taken = false;
                for (uint32_t index = 0; index < slot->carets.length; index++)
                {
                    taken = taken || _caret_low(slot->carets.data[index]) == at;
                }
                if (!taken)
                {
                    caret_t caret = {};
                    caret.anchor = at;
                    caret.head = at + needle.length;
                    added = list_push(&slot->carets, caret) != nullptr;
                    if (added)
                    {
                        _normalise_carets(editor->buffer, &slot->carets);
                        _placed(slot);
                    }
                    else
                    {
                        set_error("editor: the room for caret %u was refused", slot->carets.length + 1);
                    }
                }
            }
            free(allocator, (void *)needle.data, needle.length + 1);
            return added;
        }

        // ---- the line commands: indent, outdent, comment ---------------------------------------

        static void _touched_lines(const editor_t &editor, const list_t<caret_t> &carets, uint32_t *first, uint32_t *last)
        {
            *first = buffer_line_count(editor.buffer);
            *last = 0;
            for (uint32_t index = 0; index < carets.length; index++)
            {
                const caret_t &caret = carets.data[index];
                *first = minimum(*first, buffer_line_of(editor.buffer, _caret_low(caret)));
                *last = maximum(*last, buffer_line_of(editor.buffer, _caret_high(caret)));
            }
            if (*first > *last)
            {
                *first = 0;
                *last = 0;
            }
        }

        static uint32_t _first_non_blank(const editor_t &editor, uint32_t line)
        {
            uint32_t begin = _line_start(editor, line);
            uint32_t end = _line_finish(editor, line);
            uint32_t offset = begin;
            while (offset < end && (buffer_at(editor.buffer, offset) == ' ' || buffer_at(editor.buffer, offset) == '\t'))
            {
                offset++;
            }
            return offset;
        }

        // Applies a set of raw ranges as one transaction and leaves the carets spanning what was
        // touched, which is what indent, outdent and a comment toggle all want.
        static bool _apply_line_edits(editor_t *editor, caret_set_t set, const _edit_t *edits, uint32_t count, float64_t time)
        {
            _caret_set_slot_t *slot = _slot(editor, set);
            if (!count)
            {
                return false;
            }
            // Refused whole past either limit, or at a refused allocation: an indent cut short is a
            // block half indented. The lines the carets were on are had first.
            list_t<uint32_t> lines_before = {};
            list_init(&lines_before, editor->allocator);
            if (!list_reserve(&lines_before, slot->carets.length))
            {
                set_error("editor: the room to keep %u caret(s)' lines was refused", slot->carets.length);
                return false;
            }
            if (!_editor_reserve(editor, set, _edits_room(edits, count, true, maximum(slot->carets.length, 1u)), true))
            {
                list_free(&lines_before);
                return false;
            }
            uint32_t first_line = 0;
            uint32_t last_line = 0;
            _touched_lines(*editor, slot->carets, &first_line, &last_line);
            bool many = slot->carets.length > 1 || editor_has_selection(*editor, set);
            for (uint32_t index = 0; index < slot->carets.length; index++)
            {
                list_push(&lines_before, buffer_line_of(editor->buffer, slot->carets.data[index].head));
            }
            _undo_begin(&editor->undo, set, undo_kind_t::none, slot->carets.data, slot->carets.length, time, editor->options.undo_coalesce_interval);
            int64_t delta = 0;
            bool changed = false;
            uint32_t consumed = 0;
            for (uint32_t index = 0; index < count; index++)
            {
                uint32_t raw_begin = maximum(edits[index].begin, consumed);
                uint32_t raw_end = maximum(edits[index].end, raw_begin);
                consumed = maximum(consumed, edits[index].end);
                uint32_t begin = (uint32_t)((int64_t)raw_begin + delta);
                uint32_t end = (uint32_t)((int64_t)raw_end + delta);
                if (begin == end && !edits[index].text.length)
                {
                    continue;
                }
                _editor_write(editor, begin, end, edits[index].text); // the room was asked for every edit above
                delta += (int64_t)edits[index].text.length - (int64_t)(end - begin);
                changed = true;
            }
            if (changed)
            {
                if (many)
                {
                    caret_t caret = {};
                    caret.anchor = _line_start(*editor, first_line);
                    caret.head = _line_finish(*editor, minimum(last_line, buffer_line_count(editor->buffer) - 1));
                    list_clear(&slot->carets);
                    list_push(&slot->carets, caret);
                }
                else
                {
                    // Indenting never adds or removes a line, so the caret stays on the line it was
                    // on: shifted by what the edits took from in front of it, and held inside that
                    // line - one sitting on the first column must not be pushed onto the line above.
                    for (uint32_t index = 0; index < slot->carets.length; index++)
                    {
                        caret_t *caret = &slot->carets.data[index];
                        uint32_t line = index < lines_before.length ? lines_before.data[index] : 0;
                        int64_t shifted = (int64_t)caret->head + delta;
                        caret->head = clamp((uint32_t)maximum(shifted, (int64_t)0), _line_start(*editor, line), _line_finish(*editor, line));
                        caret->anchor = caret->head;
                    }
                }
                _normalise_carets(editor->buffer, &slot->carets);
                _placed(slot);
            }
            _undo_end(&editor->undo, slot->carets.data, slot->carets.length, editor->options.undo_limit);
            _editor_settle(editor, set);
            list_free(&lines_before);
            return changed;
        }

        // Applies ranges the caller has already worked out, in document order, as one transaction,
        // and leaves exactly the carets the caller computed. The line commands need it because the
        // carets they leave are not "after what this edit inserted" and there is not one of them
        // per edit - two carets on one line move that line once and both go with it.
        static bool _apply_raw_edits(editor_t *editor, caret_set_t set, const _edit_t *edits, uint32_t count, const caret_t *carets, uint32_t caret_count, float64_t time)
        {
            _caret_set_slot_t *slot = _slot(editor, set);
            if (!count)
            {
                return false;
            }
            // Refused whole past either limit, or at a refused allocation, as the line edits are.
            if (!_editor_reserve(editor, set, _edits_room(edits, count, false, maximum(caret_count, slot->carets.length)), true))
            {
                return false;
            }
            _undo_begin(&editor->undo, set, undo_kind_t::none, slot->carets.data, slot->carets.length, time, editor->options.undo_coalesce_interval);
            int64_t delta = 0;
            bool changed = false;
            for (uint32_t index = 0; index < count; index++)
            {
                uint32_t begin = (uint32_t)((int64_t)edits[index].begin + delta);
                uint32_t end = (uint32_t)((int64_t)edits[index].end + delta);
                if (begin == end && !edits[index].text.length)
                {
                    continue;
                }
                _editor_write(editor, begin, end, edits[index].text); // the room was asked for every edit above
                delta += (int64_t)edits[index].text.length - (int64_t)(end - begin);
                changed = true;
            }
            if (changed && caret_count)
            {
                // The line commands leave the set at most the carets it began with - they merge, never
                // add - so they go back into the list's own room, and nothing reserved it.
                PYCO_ASSERT(caret_count <= slot->carets.capacity);
                list_clear(&slot->carets);
                for (uint32_t index = 0; index < caret_count; index++)
                {
                    list_push(&slot->carets, carets[index]);
                }
                _normalise_carets(editor->buffer, &slot->carets);
                _placed(slot);
            }
            _undo_end(&editor->undo, slot->carets.data, slot->carets.length, editor->options.undo_limit);
            _editor_settle(editor, set);
            return changed;
        }

        // ---- the commands over whole lines -----------------------------------------------------

        struct _line_run_t // a block of lines the carets touch, merged with the block beside it
        {
            uint32_t first, last;
        };

        // The carets are in document order, so the runs come out ascending; runs that touch are
        // one run, which is what makes two carets on one line move it once.
        // False, said, when the room for them - one a caret at most - is refused.
        static bool _caret_line_runs(const editor_t &editor, const list_t<caret_t> &carets, list_t<_line_run_t> *runs)
        {
            if (!list_reserve(runs, carets.length))
            {
                set_error("editor: the room for %u caret(s)' lines was refused", carets.length);
                return false;
            }
            for (uint32_t index = 0; index < carets.length; index++)
            {
                const caret_t &caret = carets.data[index];
                _line_run_t run = {buffer_line_of(editor.buffer, _caret_low(caret)), buffer_line_of(editor.buffer, _caret_high(caret))};
                if (runs->length && run.first <= list_last(runs)->last + 1)
                {
                    list_last(runs)->last = maximum(list_last(runs)->last, run.last);
                    continue;
                }
                list_push(runs, run);
            }
            return true;
        }

        static uint32_t _line_after(const editor_t &editor, uint32_t line) // where the line after this one starts: the length when there is none
        {
            return line + 1 < buffer_line_count(editor.buffer) ? _line_start(editor, line + 1) : buffer_length(editor.buffer);
        }

        // Two adjacent blocks swapped. The lower one has no ending when it is the last line of the
        // buffer, so the ending moves with them: whichever block ends up on top carries it.
        static string_t _swapped_blocks(const editor_t &editor, string_t upper, string_t lower, allocator_t *allocator, uint32_t *lower_written)
        {
            string_t ending = string(editor.options.line_ending == line_ending_t::carriage_return_line_feed ? "\r\n" : "\n");
            list_t<char> swapped = {};
            list_init(&swapped, allocator);
            if (!list_reserve(&swapped, upper.length + lower.length + ending.length))
            {
                return {}; // refused: a null text
            }
            bool lower_ends = lower.length && lower.data[lower.length - 1] == '\n';
            _push_string(&swapped, lower);
            *lower_written = lower.length + (lower_ends ? 0 : ending.length); // what stands in front of the upper block in the result
            if (!lower_ends)
            {
                _push_string(&swapped, ending);
                while (upper.length && (upper.data[upper.length - 1] == '\n' || upper.data[upper.length - 1] == '\r'))
                {
                    upper.length--; // it is the last line now, and the last line carries no ending
                }
            }
            _push_string(&swapped, upper);
            char *bytes = allocate_array<char>(allocator, swapped.length + 1); // sized exactly: every string_t this module returns is freed with its length plus one
            uint32_t length = swapped.length;
            if (bytes)
            {
                memcpy(bytes, swapped.data, swapped.length);
                bytes[swapped.length] = 0;
            }
            list_free(&swapped);
            return bytes ? string_t{bytes, length} : string_t{}; // refused: a null text
        }

        static bool _move_lines(editor_t *editor, caret_set_t set, bool down, float64_t time)
        {
            _caret_set_slot_t *slot = _slot(editor, set);
            if (editor->options.read_only)
            {
                return false;
            }
            // Its lists had first, and each block's text and its swap asked as they are made: a
            // refusal refuses the whole move, said, before anything is written.
            allocator_t *allocator = editor->allocator;
            uint32_t lines = buffer_line_count(editor->buffer);
            list_t<_line_run_t> runs = {};
            list_init(&runs, allocator);
            list_t<_edit_t> edits = {};
            list_init(&edits, allocator);
            list_t<caret_t> placed = {};
            list_init(&placed, allocator);
            bool held = _caret_line_runs(*editor, slot->carets, &runs);
            if (held && (!list_reserve(&edits, runs.length) || !list_reserve(&placed, slot->carets.length)))
            {
                set_error("editor: the room to move %u block(s) of lines was refused", runs.length);
                held = false;
            }
            for (uint32_t index = 0; held && index < slot->carets.length; index++)
            {
                list_push(&placed, slot->carets.data[index]);
            }
            for (uint32_t index = 0; held && index < runs.length; index++)
            {
                const _line_run_t &run = runs.data[index];
                if (down ? run.last + 1 >= lines : run.first == 0)
                {
                    continue; // against the end of the buffer: that block stays where it is
                }
                uint32_t block_begin = _line_start(*editor, run.first);
                uint32_t block_end = _line_after(*editor, run.last);
                uint32_t region_begin = down ? block_begin : _line_start(*editor, run.first - 1);
                uint32_t region_end = down ? _line_after(*editor, run.last + 1) : block_end;
                string_t upper = buffer_text(editor->buffer, region_begin, down ? block_end : block_begin, allocator);
                string_t lower = buffer_text(editor->buffer, down ? block_end : block_begin, region_end, allocator);
                uint32_t lower_written = 0;
                string_t swapped = upper.data && lower.data ? _swapped_blocks(*editor, upper, lower, allocator, &lower_written) : string_t{};
                if (!swapped.data)
                {
                    if (upper.data && lower.data)
                    {
                        set_error("editor: the room to swap a block of lines was refused"); // buffer_text says its own
                    }
                    held = false;
                    if (upper.data)
                    {
                        free(allocator, (void *)upper.data, upper.length + 1);
                    }
                    if (lower.data)
                    {
                        free(allocator, (void *)lower.data, lower.length + 1);
                    }
                    break;
                }
                // The block's bytes keep their order, so every caret on it moves by one thing: the
                // length of the line that jumped over it, the ending it took with it included.
                int64_t shift = down ? (int64_t)lower_written : -(int64_t)upper.length;
                for (uint32_t caret_index = 0; caret_index < placed.length; caret_index++)
                {
                    caret_t *caret = &placed.data[caret_index];
                    uint32_t line = buffer_line_of(editor->buffer, caret->head);
                    if (line < run.first || line > run.last)
                    {
                        continue;
                    }
                    caret->anchor = (uint32_t)((int64_t)caret->anchor + shift);
                    caret->head = (uint32_t)((int64_t)caret->head + shift);
                }
                list_push(&edits, {region_begin, region_end, swapped});
                free(allocator, (void *)upper.data, upper.length + 1);
                free(allocator, (void *)lower.data, lower.length + 1);
            }
            bool changed = held && _apply_raw_edits(editor, set, edits.data, edits.length, placed.data, placed.length, time);
            for (uint32_t index = 0; index < edits.length; index++)
            {
                free(allocator, (void *)edits.data[index].text.data, edits.data[index].text.length + 1);
            }
            list_free(&edits);
            list_free(&placed);
            list_free(&runs);
            return changed;
        }

        struct _copy_t // what one caret is about after a duplicate: the edit carrying its copy, and where in it it lands
        {
            uint32_t edit;
            uint32_t within; // bytes into the copy
            uint32_t length; // the copy's own bytes: a duplicated selection stays selected, a duplicated line does not
            bool selection;  //
        };

        static bool _duplicate(editor_t *editor, caret_set_t set, float64_t time)
        {
            _caret_set_slot_t *slot = _slot(editor, set);
            if (editor->options.read_only)
            {
                return false;
            }
            allocator_t *allocator = editor->allocator;
            string_t ending = string(editor->options.line_ending == line_ending_t::carriage_return_line_feed ? "\r\n" : "\n");
            // Its lists - an edit and a copy a caret at most, and then a start an edit and a caret
            // a copy - had first, and each copy's text asked as it is made: a refusal refuses the
            // whole duplicate, said, before anything is written.
            uint32_t carets = slot->carets.length;
            list_t<_edit_t> edits = {};
            list_init(&edits, allocator);
            // Each caret's copy is written down first and placed once every edit is known, because
            // where a copy lands depends on every insertion in front of it.
            list_t<_copy_t> copies = {};
            list_init(&copies, allocator);
            list_t<caret_t> placed = {};
            list_init(&placed, allocator);
            list_t<uint32_t> starts = {};
            list_init(&starts, allocator);
            bool held = list_reserve(&edits, carets) && list_reserve(&copies, carets) && list_reserve(&placed, carets) && list_reserve(&starts, carets);
            bool said = false;                                            // a refusal buffer_text said itself
            uint32_t duplicated_line = buffer_line_count(editor->buffer); // the line a caret without a selection has already copied
            for (uint32_t index = 0; held && index < carets; index++)
            {
                caret_t caret = slot->carets.data[index];
                if (caret.anchor != caret.head)
                {
                    // The selection is duplicated after itself and the copy is what stays selected:
                    // typing over it replaces the copy, so what was kept is the original.
                    uint32_t low = _caret_low(caret);
                    uint32_t high = _caret_high(caret);
                    string_t selected = buffer_text(editor->buffer, low, high, allocator);
                    if (!selected.data)
                    {
                        held = false;
                        said = true;
                        break;
                    }
                    list_push(&edits, {high, high, selected});
                    list_push(&copies, {edits.length - 1, 0, selected.length, true});
                    continue;
                }
                uint32_t line = buffer_line_of(editor->buffer, caret.head);
                uint32_t begin = _line_start(*editor, line);
                uint32_t end = _line_after(*editor, line);
                bool last = _line_finish(*editor, line) == end; // the last line of the buffer carries no ending of its own
                if (line != duplicated_line)
                {
                    string_t text = buffer_text(editor->buffer, begin, end, allocator);
                    uint32_t length = text.length + (last ? ending.length : 0);
                    char *bytes = text.data ? allocate_array<char>(allocator, length + 1) : nullptr; // sized exactly: freed with its length plus one
                    if (bytes)
                    {
                        if (last)
                        {
                            memcpy(bytes, ending.data, ending.length); // the copy goes below, so the ending goes in front of it
                        }
                        memcpy(bytes + (last ? ending.length : 0), text.data, text.length);
                        bytes[length] = 0;
                        list_push(&edits, {end, end, string_t{bytes, length}});
                    }
                    if (text.data)
                    {
                        free(allocator, (void *)text.data, text.length + 1);
                    }
                    if (!bytes)
                    {
                        held = false;
                        said = !text.data;
                        break;
                    }
                    duplicated_line = line;
                }
                // Every caret on the line goes with the copy, wherever on the line it was: two of
                // them make one copy and both land on it.
                list_push(&copies, {edits.length - 1, (last ? ending.length : 0) + (caret.head - begin), 0, false});
            }
            if (!held && !said)
            {
                set_error("editor: the room to duplicate at %u caret(s) was refused", carets);
            }
            uint32_t inserted = 0; // what the edits in front of this one added
            for (uint32_t edit_index = 0; held && edit_index < edits.length; edit_index++)
            {
                list_push(&starts, edits.data[edit_index].begin + inserted);
                inserted += edits.data[edit_index].text.length;
            }
            for (uint32_t index = 0; held && index < copies.length; index++)
            {
                const _copy_t &copy = copies.data[index];
                caret_t moved = {};
                moved.anchor = starts.data[copy.edit] + copy.within;
                moved.head = moved.anchor + (copy.selection ? copy.length : 0);
                list_push(&placed, moved);
            }
            bool changed = held && _apply_raw_edits(editor, set, edits.data, edits.length, placed.data, placed.length, time);
            for (uint32_t index = 0; index < edits.length; index++)
            {
                free(allocator, (void *)edits.data[index].text.data, edits.data[index].text.length + 1);
            }
            list_free(&edits);
            list_free(&copies);
            list_free(&starts);
            list_free(&placed);
            return changed;
        }

        // The break between two lines and the leading whitespace of the second become one space -
        // and nothing at all when either side has no content, since a space against an empty line
        // is not what a person joining lines is asking for.
        static bool _join_lines(editor_t *editor, caret_set_t set, float64_t time)
        {
            _caret_set_slot_t *slot = _slot(editor, set);
            if (editor->options.read_only || editor->options.single_line)
            {
                return false;
            }
            // Its lists had before anything is pushed - a caret a run, and an edit a joined line,
            // asked a run at a time - so a refusal refuses the whole join, said.
            allocator_t *allocator = editor->allocator;
            uint32_t lines = buffer_line_count(editor->buffer);
            list_t<_edit_t> edits = {};
            list_init(&edits, allocator);
            list_t<caret_t> placed = {};
            list_init(&placed, allocator);
            list_t<_line_run_t> runs = {};
            list_init(&runs, allocator);
            bool ran = _caret_line_runs(*editor, slot->carets, &runs); // said by it when refused
            bool held = ran && list_reserve(&placed, runs.length);
            uint32_t removed = 0; // what the joins in front of this caret took out
            for (uint32_t index = 0; held && index < runs.length; index++)
            {
                _line_run_t run = runs.data[index];
                uint32_t last = run.first == run.last ? run.first + 1 : run.last; // no selection: this line and the one under it
                if (last >= lines)
                {
                    continue; // the last line of the buffer has nothing under it to join
                }
                if (!list_reserve_more(&edits, (last - run.first)))
                {
                    held = false;
                    break;
                }
                uint32_t junction = 0;
                for (uint32_t line = run.first; line < last; line++)
                {
                    uint32_t end = _line_finish(*editor, line);
                    uint32_t next = _first_non_blank(*editor, line + 1);
                    bool spaced = end > _line_start(*editor, line) && next < _line_finish(*editor, line + 1);
                    string_t space = spaced ? string(" ") : string_t{};
                    if (line == run.first)
                    {
                        junction = end - removed;
                    }
                    removed += (next - end) - space.length;
                    list_push(&edits, {end, next, space});
                }
                caret_t moved = {};
                moved.anchor = junction;
                moved.head = junction;
                list_push(&placed, moved); // the caret sits where the two lines met, which is where the eye is
            }
            if (!held && ran)
            {
                set_error("editor: the room to join the lines of %u caret(s) was refused", slot->carets.length);
            }
            bool changed = held && _apply_raw_edits(editor, set, edits.data, edits.length, placed.data, placed.length, time);
            list_free(&edits);
            list_free(&placed);
            list_free(&runs);
            return changed;
        }

        // Where an offset goes through edits in document order: on past an edit by what it changed;
        // inside what an edit replaced it keeps its place from the edit's start, held to what was
        // written - and `stays` keeps it so at the replaced text's end too, which is how a
        // selection's start at its line's content is left where it was by a shift.
        static uint32_t _through_edits(const list_t<_edit_t> &edits, uint32_t offset, bool stays)
        {
            int64_t delta = 0;
            for (uint32_t index = 0; index < edits.length && offset >= edits.data[index].begin; index++)
            {
                const _edit_t &edit = edits.data[index];
                if (offset < edit.end || (stays && offset == edit.end))
                {
                    return (uint32_t)((int64_t)edit.begin + delta) + minimum(offset - edit.begin, edit.text.length);
                }
                delta += (int64_t)edit.text.length - (int64_t)(edit.end - edit.begin);
            }
            return (uint32_t)((int64_t)offset + delta);
        }

        // One run of lines shifted by one level of columns: each line's leading whitespace rewritten
        // whole, in the indentation's kind, at its columns plus or minus a level - so the lines keep
        // where they stand against each other. An empty line inside a block is not indented, and a
        // line with no indentation is not outdented.
        // False when the room for a line's edit is refused: the lists hold what was pushed
        // before it, and the caller refuses the whole command.
        static bool _shift_lines(const editor_t &editor, _line_run_t run, bool outward, list_t<_edit_t> *edits, list_t<char> *owned, list_t<uint32_t> *starts)
        {
            const indentation_t &indentation = editor.options.indentation;
            uint32_t level = _level_columns(indentation);
            uint32_t tab = _tab_columns(indentation);
            for (uint32_t line = run.first; line <= run.last; line++)
            {
                uint32_t begin = _line_start(editor, line);
                uint32_t content = _first_non_blank(editor, line);
                if ((!outward && _line_finish(editor, line) == begin && run.first != run.last) || (outward && content == begin))
                {
                    continue;
                }
                uint32_t columns = 0;
                for (uint32_t at = begin; at < content; at++)
                {
                    columns = _column_after(columns, buffer_at(editor.buffer, at) == '\t', tab);
                }
                uint32_t target = outward ? (columns > level ? columns - level : 0) : columns + level;
                uint32_t start = owned->length;
                if (!_push_indentation(owned, target, indentation) || !list_push(starts, start) || !list_push(edits, {begin, content, {nullptr, owned->length - start}}))
                {
                    if (starts->length > edits->length)
                    {
                        starts->length--; // the start whose edit was refused: the two lists stay one a line
                    }
                    return false;
                }
            }
            return true;
        }

        // Tab and Shift+Tab. A caret with a selection shifts its lines - a selection
        // ending at the start of a later line leaves that line out - and Shift+Tab shifts every
        // caret's line; Tab at an empty caret jumps to the next stop there instead, each caret on its
        // own: spaces to the next multiple of a level, or a tab. Tab never deletes selected text. One
        // transaction; a selection's start in its line's indentation stays where it was.
        static bool _indent(editor_t *editor, caret_set_t set, bool outward, float64_t time)
        {
            _caret_set_slot_t *slot = _slot(editor, set);
            const indentation_t &indentation = editor->options.indentation;
            uint32_t level = _level_columns(indentation);
            if (editor->options.read_only || !level)
            {
                return false;
            }
            // Its lists had or asked as they grow - a run a caret at most, then an edit and a start a
            // line or a jump, and a caret a caret - so a refusal refuses the whole indent, said,
            // before anything is written.
            allocator_t *allocator = editor->allocator;
            list_t<_line_run_t> runs = {};
            list_init(&runs, allocator);
            bool held = list_reserve(&runs, slot->carets.length);
            for (uint32_t index = 0; held && index < slot->carets.length; index++)
            {
                const caret_t &caret = slot->carets.data[index];
                if (caret.anchor == caret.head && !outward)
                {
                    continue; // jumps instead
                }
                uint32_t high = _caret_high(caret);
                _line_run_t run = {buffer_line_of(editor->buffer, _caret_low(caret)), buffer_line_of(editor->buffer, high)};
                if (run.last > run.first && high == _line_start(*editor, run.last))
                {
                    run.last--;
                }
                if (runs.length && run.first <= list_last(&runs)->last + 1)
                {
                    list_last(&runs)->last = maximum(list_last(&runs)->last, run.last);
                    continue;
                }
                list_push(&runs, run);
            }
            // The edits in document order: the runs before each jumping caret's line, then its jump -
            // none when a run shifts its line, which carries it.
            list_t<_edit_t> edits = {};
            list_init(&edits, allocator);
            list_t<char> owned = {};
            list_init(&owned, allocator);
            list_t<uint32_t> starts = {}; // where each edit's text begins in `owned`, which moves as it grows
            list_init(&starts, allocator);
            list_t<caret_t> placed = {};
            list_init(&placed, allocator);
            held = held && list_reserve(&placed, slot->carets.length);
            uint32_t next_run = 0;
            for (uint32_t index = 0; held && index < slot->carets.length && !outward; index++)
            {
                const caret_t &caret = slot->carets.data[index];
                if (caret.anchor != caret.head)
                {
                    continue;
                }
                uint32_t line = buffer_line_of(editor->buffer, caret.head);
                while (held && next_run < runs.length && runs.data[next_run].last < line)
                {
                    held = _shift_lines(*editor, runs.data[next_run++], outward, &edits, &owned, &starts);
                }
                if (!held || (next_run < runs.length && runs.data[next_run].first <= line))
                {
                    continue;
                }
                uint32_t start = owned.length;
                if (indentation.tabs)
                {
                    held = _push_string(&owned, string("\t"));
                }
                else
                {
                    _text_source_t text;
                    _line_source(*editor, caret.head, &text);
                    uint32_t column = 0;
                    for (uint32_t at = text.begin; at < caret.head; at = _source_next_grapheme(&text, at))
                    {
                        column = _column_after(column, _source_byte(&text, at) == '\t', _tab_columns(indentation));
                    }
                    held = _push_indentation(&owned, level - column % level, indentation);
                }
                held = held && list_push(&starts, start) && list_push(&edits, {caret.head, caret.head, {nullptr, owned.length - start}});
            }
            while (held && next_run < runs.length)
            {
                held = _shift_lines(*editor, runs.data[next_run++], outward, &edits, &owned, &starts);
            }
            if (!held)
            {
                set_error("editor: the room to indent at %u caret(s) was refused", slot->carets.length);
            }
            for (uint32_t index = 0; held && index < edits.length; index++)
            {
                edits.data[index].text.data = owned.data + starts.data[index];
            }
            for (uint32_t index = 0; held && index < slot->carets.length; index++)
            {
                caret_t caret = slot->carets.data[index];
                bool forward = caret.anchor <= caret.head;
                uint32_t low = _through_edits(edits, _caret_low(caret), caret.anchor != caret.head);
                uint32_t high = _through_edits(edits, _caret_high(caret), false);
                list_push(&placed, caret_t{forward ? low : high, forward ? high : low, 0.0f});
            }
            bool changed = held && _apply_raw_edits(editor, set, edits.data, edits.length, placed.data, placed.length, time);
            list_free(&placed);
            list_free(&starts);
            list_free(&owned);
            list_free(&edits);
            list_free(&runs);
            return changed;
        }

        static bool _toggle_comment(editor_t *editor, caret_set_t set, float64_t time)
        {
            _caret_set_slot_t *slot = _slot(editor, set);
            if (editor->options.read_only || !editor->options.comment.length)
            {
                return false;
            }
            allocator_t *allocator = editor->allocator;
            string_t token = editor->options.comment;
            uint32_t first = 0;
            uint32_t last = 0;
            _touched_lines(*editor, slot->carets, &first, &last);
            bool all_commented = true;
            for (uint32_t line = first; line <= last && all_commented; line++)
            {
                uint32_t begin = _first_non_blank(*editor, line);
                if (begin == _line_finish(*editor, line))
                {
                    continue; // a blank line does not decide it
                }
                for (uint32_t index = 0; index < token.length; index++)
                {
                    all_commented = all_commented && buffer_at(editor->buffer, begin + index) == token.data[index];
                }
            }
            // An edit a line at most and the token with its space, had before any is pushed: a
            // refusal refuses the whole toggle, said.
            list_t<_edit_t> edits = {};
            list_init(&edits, allocator);
            list_t<char> spaced = {};
            list_init(&spaced, allocator);
            if (!list_reserve(&edits, last - first + 1) || !_push_string(&spaced, token) || !_push_string(&spaced, string(" ")))
            {
                set_error("editor: the room to toggle the comments of %u line(s) was refused", last - first + 1);
                list_free(&edits);
                list_free(&spaced);
                return false;
            }
            for (uint32_t line = first; line <= last; line++)
            {
                uint32_t begin = _first_non_blank(*editor, line);
                if (begin == _line_finish(*editor, line) && first != last)
                {
                    continue;
                }
                if (!all_commented)
                {
                    list_push(&edits, {begin, begin, string_t{spaced.data, spaced.length}});
                    continue;
                }
                uint32_t end = begin + token.length;
                if (buffer_at(editor->buffer, end) == ' ')
                {
                    end++; // the space the toggle wrote goes with it
                }
                list_push(&edits, {begin, end, string_t{}});
            }
            bool changed = _apply_line_edits(editor, set, edits.data, edits.length, time);
            list_free(&edits);
            list_free(&spaced);
            return changed;
        }

        static bool _transpose(editor_t *editor, caret_set_t set, float64_t time)
        {
            _caret_set_slot_t *slot = _slot(editor, set);
            if (editor->options.read_only || slot->carets.length != 1)
            {
                return false;
            }
            caret_t caret = slot->carets.data[0];
            uint32_t middle = caret.head;
            uint32_t left = _grapheme_left(*editor, middle);
            uint32_t right = _grapheme_right(*editor, middle);
            if (left == middle || right == middle)
            {
                return false;
            }
            // The two clusters read and their swap gathered, each asked: a refusal refuses the
            // transpose, said once, before anything is written.
            allocator_t *allocator = editor->allocator;
            string_t before = buffer_text(editor->buffer, left, middle, allocator);
            string_t after = before.data ? buffer_text(editor->buffer, middle, right, allocator) : string_t{};
            list_t<char> swapped = {};
            list_init(&swapped, allocator);
            bool held = before.data && after.data;
            if (held && (!_push_string(&swapped, after) || !_push_string(&swapped, before)))
            {
                set_error("editor: the room to transpose two clusters was refused");
                held = false;
            }
            _edit_t edit = {left, right, {swapped.data, swapped.length}, false};
            bool changed = held && _apply_edits(editor, set, &edit, 1, undo_kind_t::none, time); // it places the caret after the pair, and undo restores the one this began with
            if (before.data)
            {
                free(allocator, (void *)before.data, before.length + 1);
            }
            if (after.data)
            {
                free(allocator, (void *)after.data, after.length + 1);
            }
            list_free(&swapped);
            return changed;
        }

        // ---- the clipboard ---------------------------------------------------------------------

        static bool _copy(editor_t *editor, caret_set_t set, bool cutting, float64_t time)
        {
            _caret_set_slot_t *slot = _slot(editor, set);
            allocator_t *allocator = editor->allocator;
            string_t text = {};
            bool whole_lines = !editor_has_selection(*editor, set);
            if (whole_lines)
            {
                // nothing selected: the caret's line, as every editor's copy does
                uint32_t line = buffer_line_of(editor->buffer, slot->carets.data[0].head);
                uint32_t begin = _line_start(*editor, line);
                uint32_t end = line + 1 < buffer_line_count(editor->buffer) ? _line_start(*editor, line + 1) : buffer_length(editor->buffer);
                text = buffer_text(editor->buffer, begin, end, allocator);
            }
            else
            {
                text = editor_selected_text(*editor, set, allocator);
            }
            // A refused copy is said by the read, and copies nothing; a cut deletes before the
            // clipboard is written, so a refused delete leaves the clipboard as it was too - a cut
            // is whole or not at all, never a copy that kept the text.
            bool any = text.length != 0;
            bool held = any && (!cutting || _delete_at_carets(editor, set, whole_lines ? _delete_t::line : _delete_t::backward, time));
            if (held)
            {
                application::set_clipboard_text(text.data);
            }
            free(allocator, (void *)text.data, text.length + 1);
            return held;
        }

        // What a paste inserts, wherever it came from: the clipboard (`paste`) or a drag let go on
        // the text (`paste_text`). One function for both, so that what a paste is - the filter
        // and the length cap an insertion passes, a single line refusing a newline, one line a
        // caret when there are as many lines as carets, one undo step - cannot come to be two
        // rules. The text need not be terminated: a drag's bytes are not. (A read-only editor
        // refuses it where every insertion is refused, in `_insert_at_carets`.)
        //
        // **What a paste inserts ends at its first NUL**, which is the clipboard's own rule - its
        // text is read as a terminated string, so `paste` could never insert one - made the rule
        // of the door that is handed a length. A source that counts its terminator into the bytes
        // it offers (`sizeof` for `strlen`) is the commonest mistake there is, and another
        // application's bytes are whatever they are: a NUL in the buffer cuts every host that
        // keeps its value as a C string at the point it went in, with the rest of the value still
        // in the editor and never again in the array.
        static bool _paste_text(editor_t *editor, caret_set_t set, string_t text, float64_t time)
        {
            _caret_set_slot_t *slot = _slot(editor, set);
            const char *terminator = text.length ? (const char *)memchr(text.data, 0, text.length) : nullptr;
            if (terminator)
            {
                text.length = (uint32_t)(terminator - text.data);
            }
            if (!text.length)
            {
                return false;
            }
            allocator_t *allocator = editor->allocator;
            // Several carets and exactly as many lines on the clipboard: one line each, which is
            // what a multi-caret copy wrote and what a person means by pasting it back.
            if (slot->carets.length > 1)
            {
                list_t<string_t> pieces = {};
                list_init(&pieces, allocator);
                uint32_t begin = 0;
                bool held = true;
                for (uint32_t index = 0; held && index <= text.length; index++)
                {
                    if (index == text.length || text.data[index] == '\n')
                    {
                        uint32_t end = index;
                        if (end > begin && text.data[end - 1] == '\r')
                        {
                            end--;
                        }
                        held = list_push(&pieces, string_t{text.data + begin, end - begin}) != nullptr;
                        begin = index + 1;
                    }
                }
                if (!held)
                {
                    set_error("editor: the room to split a paste into its lines was refused");
                    list_free(&pieces);
                    return false; // refused whole: never pasted whole at every caret in its place
                }
                if (pieces.length && !pieces.data[pieces.length - 1].length)
                {
                    pieces.length--; // a trailing newline is the last line's ending, not an empty line
                }
                bool matched = pieces.length == slot->carets.length;
                bool changed = matched && _insert_at_carets(editor, set, {}, undo_kind_t::none, time, pieces.data);
                list_free(&pieces);
                if (matched)
                {
                    return changed;
                }
            }
            return _insert_at_carets(editor, set, text, undo_kind_t::none, time, nullptr);
        }

        // **The paste's text as another program hands it over**: a C string, its length a size_t.
        static bool _paste_from(editor_t *editor, caret_set_t set, const char *text, size_t length, float64_t time)
        {
            string_t pasted = {};
            if (!string_from(text, length, &pasted))
            {
                return false; // past what a string_t holds: refused whole and said, never its length cut to 32 bits
            }
            return _paste_text(editor, set, pasted, time);
        }

        bool _editor_paste_from(editor_t *editor, caret_set_t set, const char *text, size_t length, float64_t time) { return _paste_from(editor, set, text, length, time); }

        static bool _paste(editor_t *editor, caret_set_t set, float64_t time)
        {
            if (editor->options.read_only)
            {
                return false; // before the clipboard is asked for anything
            }
            const char *text = application::clipboard_text();
            return _paste_from(editor, set, text, text ? strlen(text) : 0, time);
        }

        // ---- composition -----------------------------------------------------------------------

        bool set_composition(editor_t *editor, caret_set_t set, string_t text, uint32_t caret_in_text)
        {
            _caret_set_slot_t *slot = _slot(editor, set);
            if (!slot)
            {
                return false;
            }
            if (!list_reserve(&slot->composition.text, text.length)) // before the old preedit goes
            {
                set_error("set_composition: the room for a preedit of %u bytes was refused", text.length);
                return false;
            }
            list_clear(&slot->composition.text);
            for (uint32_t index = 0; index < text.length; index++)
            {
                list_push(&slot->composition.text, text.data[index]);
            }
            slot->composition.offset = slot->carets.length ? slot->carets.data[0].head : 0;
            slot->composition.caret = minimum(caret_in_text, text.length);
            slot->composition.active = text.length != 0;
            slot->composition.version++;
            _placed(slot);
            return true;
        }

        void clear_composition(editor_t *editor, caret_set_t set)
        {
            _caret_set_slot_t *slot = _slot(editor, set);
            if (!slot || (!slot->composition.active && !slot->composition.text.length))
            {
                return;
            }
            list_clear(&slot->composition.text);
            slot->composition.active = false;
            slot->composition.caret = 0;
            slot->composition.version++;
            _placed(slot);
        }

        // Inserted first and let go after, so a refusal - of the copy, or of the insertion - keeps the
        // preedit where it was, said. The preedit is the set's alone: inserting while it is
        // still there moves nothing a clear before it would not.
        bool commit_composition(editor_t *editor, caret_set_t set)
        {
            _caret_set_slot_t *slot = _slot(editor, set);
            if (!slot)
            {
                return false;
            }
            if (!slot->composition.active || !slot->composition.text.length)
            {
                clear_composition(editor, set);
                return true;
            }
            string_t text = {slot->composition.text.data, slot->composition.text.length};
            allocator_t *allocator = editor->allocator;
            char *copy = allocate_array<char>(allocator, text.length + 1);
            if (!copy)
            {
                set_error("commit_composition: the room to copy a preedit of %u bytes was refused", text.length);
                return false;
            }
            memcpy(copy, text.data, text.length);
            copy[text.length] = 0;
            bool refused = false;
            _insert_at_carets(editor, set, {copy, text.length}, undo_kind_t::none, now(), nullptr, false, &refused);
            if (!refused)
            {
                clear_composition(editor, set);
            }
            free(allocator, copy, text.length + 1);
            return !refused;
        }

        composition_t editor_composition(const editor_t &editor, caret_set_t set)
        {
            const _caret_set_slot_t *slot = _slot(editor, set);
            return slot ? slot->composition : composition_t{};
        }

        string_t editor_line_text(const editor_t &editor, caret_set_t set, uint32_t line, allocator_t *allocator, uint32_t *composition_begin, uint32_t *composition_end)
        {
            composition_t composition = editor_composition(editor, set);
            uint32_t begin = buffer_line_offset(editor.buffer, line);
            uint32_t end = _line_finish(editor, line);
            uint32_t preedit = composition.active ? composition.text.length : 0;
            bool here = preedit && composition.offset >= begin && composition.offset <= end;
            uint32_t at = here ? composition.offset - begin : 0;
            uint32_t length = end - begin + (here ? preedit : 0);
            char *bytes = allocate_array<char>(allocator, length + 1);
            if (!bytes)
            {
                set_error("editor_line_text: the room for line %u's %u bytes was refused", line, length);
                if (composition_begin)
                {
                    *composition_begin = 0;
                }
                if (composition_end)
                {
                    *composition_end = 0;
                }
                return {}; // a null text, told apart from an empty line's ""
            }
            if (here)
            {
                uint32_t written = buffer_read(editor.buffer, begin, begin + at, bytes, at);
                memcpy(bytes + written, composition.text.data, preedit);
                written += preedit;
                written += buffer_read(editor.buffer, begin + at, end, bytes + written, length - written);
                bytes[written] = 0;
                if (composition_begin)
                {
                    *composition_begin = at;
                }
                if (composition_end)
                {
                    *composition_end = at + preedit;
                }
                return {bytes, written};
            }
            uint32_t written = buffer_read(editor.buffer, begin, end, bytes, length);
            bytes[written] = 0;
            if (composition_begin)
            {
                *composition_begin = 0;
            }
            if (composition_end)
            {
                *composition_end = 0;
            }
            return {bytes, written};
        }

        // ---- the editor ------------------------------------------------------------------------

        void editor_init(editor_t *editor, allocator_t *allocator, const editor_options_t &options)
        {
            allocator_t *chosen = allocator ? allocator : allocator_default();
            *editor = {};
            editor->allocator = chosen;
            editor->options = options;
            buffer_set(&editor->buffer, {}, chosen, false);
            editor->buffer.line_ending = options.line_ending;
            list_init(&editor->_sets, chosen, 2);
            list_init(&editor->_batch, chosen, 8);
            list_init(&editor->_marks, chosen, 8);
            list_init(&editor->_bridges, chosen, 2);
            list_init(&editor->_settle, chosen);
            _bridge_map_init(&editor->_live, chosen);
            _undo_init(&editor->undo, chosen);
        }

        void editor_free(editor_t *editor)
        {
            buffer_free(&editor->buffer);
            for (uint32_t index = 0; index < editor->_sets.length; index++)
            {
                _slot_free(&editor->_sets.data[index]);
            }
            list_free(&editor->_sets);
            list_free(&editor->_batch);
            list_free(&editor->_marks);
            list_free(&editor->_settle);
            _bridges_free(editor);
            _undo_free(&editor->undo);
            allocator_t *allocator = editor->allocator;
            *editor = {};
            editor->allocator = allocator;
        }

        // The versions are the text's and each set's, and options are neither: a field applies the
        // caller's options every frame (read_only, a length cap, a filter may change under a live
        // editor) and a version that moved for that is a caret that never blinks and a view that
        // scrolls itself back every frame. A caller that changed an option already knows it did.
        void editor_set_options(editor_t *editor, const editor_options_t &options)
        {
            editor->options = options;
            editor->buffer.line_ending = options.line_ending;
        }

        bool editor_set_text(editor_t *editor, string_t text, bool copy)
        {
            line_ending_t ending = editor->options.line_ending;
            // A field copies: its caller's array may change behind the buffer, and a piece
            // table's original never may. A file a code editor opened is borrowed instead -
            // the whole point of a piece table over a large immutable original - and the
            // caller keeps those bytes alive until the next set_text or editor_free.
            if (!buffer_set(&editor->buffer, text, editor->allocator, copy))
            {
                return false; // past the limit or refused, said, and the buffer as it was: so is everything of the editor's
            }
            editor->buffer.line_ending = ending;
            _undo_clear(&editor->undo);
            list_clear(&editor->_batch);
            for (uint32_t index = 0; index < editor->_marks.length; index++) // the text they named is gone
            {
                if (editor->_marks.data[index].generation)
                {
                    _mark_free(editor, index);
                }
            }
            _bridges_end(editor); // and every bridge: the text they were from is gone too
            for (uint32_t index = 0; index < editor->_sets.length; index++)
            {
                _caret_set_slot_t *slot = &editor->_sets.data[index];
                if (!slot->generation)
                {
                    continue;
                }
                list_clear(&slot->carets);
                list_push(&slot->carets, caret_t{});
                _clear_pending_closers(slot);
                clear_composition(editor, {index, slot->generation});
                _placed(slot);
            }
            return true;
        }

        string_t editor_text(const editor_t &editor, allocator_t *allocator) { return buffer_text(editor.buffer, 0, buffer_length(editor.buffer), allocator); }

        uint32_t editor_undo_mark(const editor_t &editor) { return editor.undo.dropped + editor.undo.applied; }

        bool editor_can_undo(const editor_t &editor) { return editor.undo.applied != 0; }

        bool editor_can_redo(const editor_t &editor) { return editor.undo.applied < editor.undo.transactions.length; }

        // The end of the first text a step wrote back, in document order: where a set the step
        // was not made for goes, since that is the change. Walked once - each record's own text
        // is where it is once written, and the one found so far moves through the records after
        // it like a decoration - so a step of a replace-all's hundred thousand hunks is one pass.
        static uint32_t _step_change(const list_t<edit_record_t> &written)
        {
            uint32_t begin = 0;
            uint32_t end = 0;
            for (uint32_t index = 0; index < written.length; index++)
            {
                const edit_record_t &record = written.data[index];
                if (index)
                {
                    map_range(&record, 1, &begin, &end);
                }
                if (!index || record.offset < begin)
                {
                    begin = record.offset;
                    end = record.offset + record.inserted_length;
                }
            }
            return end;
        }

        // One step of the history for `set`, and every set put where it goes: the step's own maker
        // back exactly where the step had it, any other acting set at the change, and every other
        // set moved through what the step wrote.
        static bool _editor_step(editor_t *editor, caret_set_t set, bool backwards)
        {
            // The step's own room is the history's to have (`_undo_step`); the carets it puts back
            // and the settle after it are had here, before it writes anything back.
            const undo_t &history = editor->undo;
            if (backwards ? history.applied > 0 : history.applied < history.transactions.length)
            {
                const undo_transaction_t &next = history.transactions.data[backwards ? history.applied - 1 : history.applied];
                uint32_t carets = maximum(backwards ? next.caret_count_before : next.caret_count_after, 1u); // one at the change, for a set the step was not made for
                if (!_settle_reserve(editor, set, carets, editor->_batch.length + next.edit_count))
                {
                    return false;
                }
                _caret_set_slot_t *acting = _slot(editor, set);
                if (acting && !list_reserve(&acting->carets, carets))
                {
                    set_error("editor: the room to put back %u caret(s) was refused", carets);
                    return false;
                }
            }
            undo_transaction_t stepped = {};
            if (!_undo_step(&editor->undo, &editor->buffer, backwards, &editor->_batch, &stepped))
            {
                return false;
            }
            _caret_set_slot_t *slot = _slot(editor, set);
            if (slot)
            {
                list_clear(&slot->carets);
                if (_same_set(stepped.set, set))
                {
                    uint32_t first = backwards ? stepped.first_caret_before : stepped.first_caret_after;
                    uint32_t count = backwards ? stepped.caret_count_before : stepped.caret_count_after;
                    for (uint32_t index = 0; index < count; index++)
                    {
                        list_push(&slot->carets, editor->undo.carets.data[first + index]);
                    }
                }
                else
                {
                    uint32_t change = _step_change(editor->_batch);
                    list_push(&slot->carets, caret_t{change, change, 0.0f});
                }
                _normalise_carets(editor->buffer, &slot->carets); // and one caret at the start for a step that recorded none
                _placed(slot);
            }
            _editor_settle(editor, set);
            return true;
        }

        void editor_revert_to(editor_t *editor, caret_set_t set, uint32_t mark)
        {
            while (editor->undo.dropped + editor->undo.applied > mark)
            {
                if (!_editor_step(editor, set, true))
                {
                    break;
                }
            }
            _undo_truncate(&editor->undo, editor->undo.applied); // what was above is not a future any more
            _caret_set_slot_t *slot = _slot(editor, set);
            if (slot)
            {
                _normalise_carets(editor->buffer, &slot->carets);
                _placed(slot);
            }
        }

        // An edit from somewhere that is not the keyboard. Everything about it is an ordinary
        // transaction except where it leaves the carets: they are **mapped** through the edit -
        // the set it was made for as every other set - rather than placed at what was written. An
        // agent editing line 400 while the person is typing on line 12 must not send the caret to
        // line 400 mid-word.
        bool _editor_filter(const editor_t &editor, string_t inserted, string_t *out, bool *refused) { return _filter(editor, inserted, out, refused); }

        bool _editor_replace(editor_t *editor, caret_set_t set, uint32_t begin, uint32_t end, string_t text, bool honour_limits)
        {
            if (!editor || !editor->allocator || editor->options.read_only)
            {
                return false;
            }
            uint32_t length = buffer_length(editor->buffer);
            uint32_t from = minimum(minimum(begin, end), length);
            uint32_t to = minimum(maximum(begin, end), length);
            string_t inserted = text;
            if (inserted.length)
            {
                // The strip is **unconditional**: `single_line` is the buffer's invariant and no
                // caller may opt out of it, which is why it is not behind `honour_limits`. The
                // caller's filter is its policy on what may go in - an agent is no more exempt
                // from it than a person - and a host assembling several edits as one thing has
                // already asked it (`honour_limits` false), because filter_t::accept is the app's
                // code, is not promised to be pure, and a hunk refused halfway through the loop
                // would be the partial application that host must not perform.
                if (!_strip_line_breaks(*editor, inserted, &inserted))
                {
                    return false; // its room refused, and said
                }
                if (!inserted.length)
                {
                    // It asked to write something and none of it may be written. Refused, never
                    // read as a deletion: an explicitly empty text is a caller asking to delete,
                    // and a text that *became* empty is a request that could not be honoured.
                    return false;
                }
                bool refused = false; // declined or refused, it is not written; a refusal was said
                if (honour_limits && !_filter(*editor, inserted, &inserted, &refused))
                {
                    return false;
                }
            }
            if (from == to && !inserted.length)
            {
                return false; // nothing to do, and an empty transaction records nothing anyway
            }
            // Refused rather than capped, at the buffer's limit always and at `maximum_length` where
            // the caller has not asked it already. Typing that runs into the cap stops at it, which
            // is what a person sees happening; an agent's replacement cut in half is a half-written
            // statement nobody asked for and nothing reports.
            _replacement_t replacement = {from, to, inserted};
            return _editor_replace_all(editor, set, &replacement, 1, honour_limits);
        }

        bool _editor_replace_all(editor_t *editor, caret_set_t set, const _replacement_t *replacements, uint32_t count, bool honour_cap)
        {
            _caret_set_slot_t *slot = _slot(editor, set);
            _command_room_t room = {};
            room.edits = count;
            room.carets = slot ? slot->carets.length : 0; // mapped, not placed: as many as it has
            for (uint32_t index = 0; index < count; index++)
            {
                room.removed += replacements[index].end - replacements[index].begin;
                room.inserted += replacements[index].text.length;
                room.feeds += _count_feeds(replacements[index].text);
            }
            if (!_editor_reserve(editor, set, room, honour_cap))
            {
                return false;
            }
            // `none`: nothing coalesces onto an edit the person did not make, in either direction.
            // The carets either side are the maker's, so undoing it for that set puts them back.
            _undo_begin(&editor->undo, set, undo_kind_t::none, slot ? slot->carets.data : nullptr, slot ? slot->carets.length : 0, now(), editor->options.undo_coalesce_interval);
            for (uint32_t index = 0; index < count; index++)
            {
                _editor_write(editor, replacements[index].begin, replacements[index].end, replacements[index].text);
            }
            // **One** record per replacement, and not the two the buffer journalled for it. The pair
            // is an erase followed by an insertion at the same offset, and a collapsed caret at the
            // far edge of what was replaced maps through the first onto that offset and is then held
            // there by the second - so it lands in *front* of the new text instead of after it,
            // which for a format-on-save (replace the whole document) sends every caret to byte
            // zero. As one logical replacement the same caret is behind the edit and shifts by what
            // it added and took, which is the answer everywhere else. `_editor_write` keeps them so.
            uint64_t was = slot ? slot->version : 0;
            _editor_settle(editor, {}); // every set mapped, the maker's included
            if (slot)
            {
                slot->version = was + 1; // a command made for it, consumed: what a view of it redraws on
                slot->placed_version++;
            }
            _undo_end(&editor->undo, slot ? slot->carets.data : nullptr, slot ? slot->carets.length : 0, editor->options.undo_limit);
            return true;
        }

        bool editor_replace(editor_t *editor, caret_set_t set, uint32_t begin, uint32_t end, string_t text) { return _editor_replace(editor, set, begin, end, text, true); }

        void _editor_trim_room(editor_t *editor)
        {
            _buffer_trim_room(&editor->buffer);
            list_shrink(&editor->undo.edits);
            list_shrink(&editor->undo.text);
            list_shrink(&editor->undo.carets);
            list_shrink(&editor->undo.transactions);
            list_shrink(&editor->_batch);
            list_shrink(&editor->_settle);
            for (uint32_t index = 0; index < editor->_sets.length; index++)
            {
                list_shrink(&editor->_sets.data[index].carets);
                list_shrink(&editor->_sets.data[index].pending_closers);
            }
        }

        bool editor_apply_diff(editor_t *editor, const diff_t &diff, string_t after, uint32_t *marks_freed)
        {
            if (marks_freed)
            {
                *marks_freed = 0;
            }
            if (!editor || !editor->allocator)
            {
                return false;
            }
            // editor_set_text's contract: the text is the file's own, so no read_only, no filter and no
            // length cap refuses it - only the buffer's limit and a refused allocation, asked once over
            // the finished text before anything is written (`_editor_replace_all`), since the apply is
            // one transaction and cannot stop halfway.
            // And a diff that is not one - edits out of order or overlapping, past the buffer or past
            // `after` - is refused in the same pass, the editor untouched, as editor_replace clamps and
            // proposal_apply refuses another document's offsets: the edits may come from a worker,
            // rebased from an older version, and a release build must not write out of range.
            uint32_t length = buffer_length(editor->buffer);
            uint32_t old_floor = 0;
            uint32_t new_floor = 0;
            for (uint32_t index = 0; index < diff.edits.length; index++)
            {
                const diff_range_t &edit = diff.edits.data[index];
                if (edit.old_begin < old_floor || edit.old_begin > edit.old_end || edit.old_end > length || edit.new_begin < new_floor || edit.new_begin > edit.new_end || edit.new_end > after.length)
                {
                    return false;
                }
                old_floor = edit.old_end;
                new_floor = edit.new_end;
            }
            if (!diff.edits.length)
            {
                return true;
            }
            // Last edit first, as a proposal is applied: the edits are sorted and apart in the buffer's
            // own offsets, so every earlier one's are untouched as it goes. One command: one undo step
            // made for no set, every set's carets moved as decorations and every mark and bridge with
            // them, through one settle - and a mark whose bytes all went is freed, as by any edit.
            allocator_t *scratch = allocator_temporary();
            _replacement_t *replacements = allocate_array<_replacement_t>(scratch, diff.edits.length);
            if (!replacements)
            {
                set_error("editor_apply_diff: the room for %u edit(s) was refused", diff.edits.length);
                return false;
            }
            for (uint32_t index = 0; index < diff.edits.length; index++)
            {
                const diff_range_t &edit = diff.edits.data[diff.edits.length - 1 - index];
                replacements[index] = {edit.old_begin, edit.old_end, {after.data + edit.new_begin, edit.new_end - edit.new_begin}};
            }
            uint32_t live = _live_marks(*editor);
            bool applied = _editor_replace_all(editor, {}, replacements, diff.edits.length, false);
            if (applied && marks_freed)
            {
                *marks_freed = live - _live_marks(*editor);
            }
            free(scratch, replacements, (size_t)diff.edits.length * sizeof(_replacement_t));
            return applied;
        }

        void editor_group_begin(editor_t *editor)
        {
            if (editor)
            {
                editor->undo.group_depth++;
            }
        }

        void editor_group_end(editor_t *editor)
        {
            if (editor && editor->undo.group_depth)
            {
                editor->undo.group_depth--;
                if (!editor->undo.group_depth)
                {
                    _undo_group_end(&editor->undo, editor->options.undo_limit);
                }
            }
        }

        bool apply(editor_t *editor, caret_set_t set, edit_command_t command, const edit_arguments_t &arguments)
        {
            _caret_set_slot_t *slot = editor && editor->allocator ? _slot(editor, set) : nullptr;
            if (!slot)
            {
                return false; // a command is applied for a set, and this one is not attached
            }
            if (!slot->carets.length && !list_push(&slot->carets, caret_t{}))
            {
                set_error("apply: the room for the set's first caret was refused");
                return false;
            }
            if (command != edit_command_t::insert_text)
            {
                _clear_pending_closers(slot); // the pair rule answers for the keystroke after the one that wrote the closer, and nothing else
            }
            float64_t time = arguments.time != 0.0 ? arguments.time : now();
            switch (command)
            {
            case edit_command_t::none:
                return false;

            case edit_command_t::insert_text:
                return _insert_at_carets(editor, set, arguments.text, undo_kind_t::typing, time, nullptr);
            case edit_command_t::insert_newline:
            {
                if (editor->options.single_line)
                {
                    return false; // a field's Enter is the field's: it commits, and the chord routes on
                }
                string_t newline = string(editor->options.line_ending == line_ending_t::carriage_return_line_feed ? "\r\n" : "\n");
                return _insert_at_carets(editor, set, newline, undo_kind_t::none, time, nullptr, true);
            }
            case edit_command_t::delete_backward:
                return _delete_at_carets(editor, set, _delete_t::backward, time);
            case edit_command_t::delete_forward:
                return _delete_at_carets(editor, set, _delete_t::forward, time);
            case edit_command_t::delete_word_backward:
                return _delete_at_carets(editor, set, _delete_t::word_backward, time);
            case edit_command_t::delete_word_forward:
                return _delete_at_carets(editor, set, _delete_t::word_forward, time);
            case edit_command_t::delete_line:
                return _delete_at_carets(editor, set, _delete_t::line, time);

            case edit_command_t::move_left:
                return _move(editor, set, _motion_t::left, false, arguments);
            case edit_command_t::move_right:
                return _move(editor, set, _motion_t::right, false, arguments);
            case edit_command_t::move_up:
                return _move(editor, set, _motion_t::up, false, arguments);
            case edit_command_t::move_down:
                return _move(editor, set, _motion_t::down, false, arguments);
            case edit_command_t::move_word_left:
                return _move(editor, set, _motion_t::word_left, false, arguments);
            case edit_command_t::move_word_right:
                return _move(editor, set, _motion_t::word_right, false, arguments);
            case edit_command_t::move_line_begin:
                return _move(editor, set, _motion_t::line_begin, false, arguments);
            case edit_command_t::move_line_end:
                return _move(editor, set, _motion_t::line_end, false, arguments);
            case edit_command_t::move_paragraph_up:
                return _move(editor, set, _motion_t::paragraph_up, false, arguments);
            case edit_command_t::move_paragraph_down:
                return _move(editor, set, _motion_t::paragraph_down, false, arguments);
            case edit_command_t::move_document_begin:
                return _move(editor, set, _motion_t::document_begin, false, arguments);
            case edit_command_t::move_document_end:
                return _move(editor, set, _motion_t::document_end, false, arguments);
            case edit_command_t::move_page_up:
                return _move(editor, set, _motion_t::page_up, false, arguments);
            case edit_command_t::move_page_down:
                return _move(editor, set, _motion_t::page_down, false, arguments);

            case edit_command_t::select_left:
                return _move(editor, set, _motion_t::left, true, arguments);
            case edit_command_t::select_right:
                return _move(editor, set, _motion_t::right, true, arguments);
            case edit_command_t::select_up:
                return _move(editor, set, _motion_t::up, true, arguments);
            case edit_command_t::select_down:
                return _move(editor, set, _motion_t::down, true, arguments);
            case edit_command_t::select_word_left:
                return _move(editor, set, _motion_t::word_left, true, arguments);
            case edit_command_t::select_word_right:
                return _move(editor, set, _motion_t::word_right, true, arguments);
            case edit_command_t::select_line_begin:
                return _move(editor, set, _motion_t::line_begin, true, arguments);
            case edit_command_t::select_line_end:
                return _move(editor, set, _motion_t::line_end, true, arguments);
            case edit_command_t::select_paragraph_up:
                return _move(editor, set, _motion_t::paragraph_up, true, arguments);
            case edit_command_t::select_paragraph_down:
                return _move(editor, set, _motion_t::paragraph_down, true, arguments);
            case edit_command_t::select_document_begin:
                return _move(editor, set, _motion_t::document_begin, true, arguments);
            case edit_command_t::select_document_end:
                return _move(editor, set, _motion_t::document_end, true, arguments);
            case edit_command_t::select_page_up:
                return _move(editor, set, _motion_t::page_up, true, arguments);
            case edit_command_t::select_page_down:
                return _move(editor, set, _motion_t::page_down, true, arguments);

            case edit_command_t::select_all:
            {
                caret_t caret = {};
                caret.anchor = 0;
                caret.head = buffer_length(editor->buffer);
                editor_set_carets(editor, set, &caret, 1);
                return caret.head != 0;
            }
            case edit_command_t::select_word:
            {
                uint32_t begin = 0;
                uint32_t end = 0;
                _select_word_at(*editor, slot->carets.data[0].head, &begin, &end);
                if (begin == end)
                {
                    return false;
                }
                caret_t caret = {};
                caret.anchor = begin;
                caret.head = end;
                editor_set_carets(editor, set, &caret, 1);
                return true;
            }
            case edit_command_t::select_line:
            {
                uint32_t line = buffer_line_of(editor->buffer, slot->carets.data[0].head);
                caret_t caret = {};
                caret.anchor = _line_start(*editor, line);
                caret.head = line + 1 < buffer_line_count(editor->buffer) ? _line_start(*editor, line + 1) : buffer_length(editor->buffer);
                editor_set_carets(editor, set, &caret, 1);
                return caret.head != caret.anchor;
            }

            case edit_command_t::add_caret_above:
                return _add_caret(editor, set, false, arguments);
            case edit_command_t::add_caret_below:
                return _add_caret(editor, set, true, arguments);
            case edit_command_t::add_caret_at_next_match:
                return _add_caret_at_next_match(editor, set);
            case edit_command_t::remove_secondary_carets:
            {
                if (slot->carets.length <= 1)
                {
                    return false;
                }
                caret_t primary = slot->carets.data[0];
                editor_set_carets(editor, set, &primary, 1);
                return true;
            }

            case edit_command_t::undo:
                return !editor->options.read_only && _editor_step(editor, set, true);
            case edit_command_t::redo:
                return !editor->options.read_only && _editor_step(editor, set, false);

            case edit_command_t::cut:
                return !editor->options.read_only && _copy(editor, set, true, time);
            case edit_command_t::copy:
                return _copy(editor, set, false, time);
            case edit_command_t::paste:
                return _paste(editor, set, time);
            case edit_command_t::paste_text:
                return _paste_text(editor, set, arguments.text, time);

            case edit_command_t::transpose:
                return _transpose(editor, set, time);
            case edit_command_t::indent:
                return _indent(editor, set, false, time);
            case edit_command_t::outdent:
                return _indent(editor, set, true, time);
            case edit_command_t::toggle_comment:
                return _toggle_comment(editor, set, time);

            case edit_command_t::move_lines_up:
                return _move_lines(editor, set, false, time);
            case edit_command_t::move_lines_down:
                return _move_lines(editor, set, true, time);
            case edit_command_t::duplicate:
                return _duplicate(editor, set, time);
            case edit_command_t::delete_to_line_begin:
                return _delete_at_carets(editor, set, _delete_t::to_line_begin, time);
            case edit_command_t::delete_to_line_end:
                return _delete_at_carets(editor, set, _delete_t::to_line_end, time);
            case edit_command_t::join_lines:
                return _join_lines(editor, set, time);
            }
            return false;
        }

        // ---- the view's line cache ---------------------------------------------------------------

        void line_cache_init(line_cache_t *cache, allocator_t *allocator, uint32_t limit)
        {
            *cache = {};
            cache->allocator = allocator ? allocator : allocator_default();
            cache->limit = limit ? limit : LINE_CACHE_ENTRIES;
            // Reserved to the limit and never grown past it, so an entry never moves: a view may
            // hold the paragraphs of every line of one pass at once, which is what it draws from.
            // Refused, the cache holds nothing and every line it is asked for answers null, said:
            // a reservation is asked, never a hint an array may outgrow.
            list_init(&cache->entries, cache->allocator);
            if (!list_reserve(&cache->entries, cache->limit))
            {
                set_error("line_cache_init: the room for %u line(s) was refused", cache->limit);
            }
        }

        static void _entry_release(line_cache_t *cache, line_cache_entry_t *entry)
        {
            free_paragraph(&entry->paragraph, cache->allocator);
            if (entry->text.data)
            {
                free(cache->allocator, (void *)entry->text.data, entry->text.length + 1);
            }
            if (entry->spans)
            {
                free(cache->allocator, entry->spans, (size_t)entry->span_capacity * sizeof(span_t));
            }
            if (entry->tokens)
            {
                free(cache->allocator, entry->tokens, (size_t)entry->token_capacity * sizeof(token_t));
            }
            *entry = {};
        }

        void line_cache_free(line_cache_t *cache)
        {
            for (uint32_t index = 0; index < cache->entries.length; index++)
            {
                if (cache->entries.data[index].live)
                {
                    _entry_release(cache, &cache->entries.data[index]);
                }
            }
            list_free(&cache->entries);
            allocator_t *allocator = cache->allocator;
            uint32_t limit = cache->limit;
            *cache = {};
            cache->allocator = allocator;
            cache->limit = limit;
        }

        void line_cache_begin(line_cache_t *cache) { cache->pass++; }

        // A slot for a new entry: the first free one, else past the last within the reservation, else
        // the one the oldest pass asked for, let go.
        // Null when the cache has no room at all: its reservation was refused.
        static line_cache_entry_t *_entry_slot(line_cache_t *cache, uint32_t free_slot)
        {
            if (free_slot == cache->entries.length)
            {
                if (!cache->entries.capacity)
                {
                    return nullptr;
                }
                if (cache->entries.length >= cache->limit || cache->entries.length >= cache->entries.capacity)
                {
                    uint32_t oldest = 0;
                    for (uint32_t index = 1; index < cache->entries.length; index++)
                    {
                        if (cache->entries.data[index].used < cache->entries.data[oldest].used)
                        {
                            oldest = index;
                        }
                    }
                    _entry_release(cache, &cache->entries.data[oldest]);
                    free_slot = oldest;
                }
                else
                {
                    free_slot = cache->entries.length;
                    list_push_reserved(&cache->entries); // within the reservation, which the eviction above keeps to: the array never moves
                }
            }
            return &cache->entries.data[free_slot];
        }

        // An entry of `kind` for `line` - and for a row, its first byte - live at `version`; one that is
        // not is let go. `free_slot` is lowered to the first free slot passed on the way.
        static line_cache_entry_t *_entry_find(line_cache_t *cache, uint32_t line, line_cache_kind_t kind, uint32_t row_begin, uint64_t version, uint64_t key, float32_t width, uint32_t *free_slot)
        {
            *free_slot = cache->entries.length;
            for (uint32_t index = 0; index < cache->entries.length; index++)
            {
                line_cache_entry_t *entry = &cache->entries.data[index];
                if (!entry->live)
                {
                    *free_slot = minimum(*free_slot, index);
                    continue;
                }
                if (entry->line != line || entry->kind != kind || entry->row_begin != row_begin)
                {
                    continue;
                }
                if (entry->version == version && entry->style_key == key && entry->width == width)
                {
                    entry->used = cache->pass;
                    return entry;
                }
                _entry_release(cache, entry); // what it was made from changed under it
                *free_slot = minimum(*free_slot, index);
                return nullptr;
            }
            return nullptr;
        }

        // An entry part of which was refused: let go whole, so nothing is cached half made, and the
        // line answered null - as one past the end is - to be built again when it is next asked.
        // What refused has said so.
        static const paragraph_t *_entry_refused(line_cache_t *cache, line_cache_entry_t *entry, context_t context)
        {
            _entry_release(cache, entry);
            _text_context_t *state = _context(context);
            if (state)
            {
                _refused(state); // counted where the cache met it, as the context's own doors count theirs
            }
            return nullptr;
        }

        static uint64_t _style_key(const text_style_t &style, const layout_options_t &options)
        {
            uint64_t key = hash_combine(style.face.handle.value, (uint64_t)(style.pixel_size * 64.0f));
            key = hash_combine(key, style.kerning ? 1u : 0u);
            key = hash_combine(key, style.grid ? 1u : 0u); // text_grid_cache
            key = hash_combine(key, (uint64_t)(style.letter_spacing * 64.0f));
            key = hash_combine(key, (uint64_t)(style.tab_width * 64.0f));
            key = hash_combine(key, (uint64_t)options.wrap);
            key = hash_combine(key, (uint64_t)options.truncate);
            key = hash_combine(key, (uint64_t)options.align);
            key = hash_combine(key, options.constrained ? 1u : 0u); // a width of 0 that is a bound and one that is none are two layouts of one line
            return key;
        }

        const paragraph_t *cached_line(line_cache_t *cache, context_t context, const editor_t &editor, caret_set_t set, uint32_t line, const text_style_t &style, const layout_options_t &options,
                                       const span_provider_t &spans, const token_provider_t &tokens)
        {
            if (!cache->allocator)
            {
                line_cache_init(cache, nullptr, 0);
            }
            // The text, and - for the one line it sits on - the preedit drawn into it. Keyed on the
            // editor's whole version instead, every caret move would rebuild every visible line.
            uint64_t version = editor.buffer.version;
            composition_t composition = editor_composition(editor, set);
            if (composition.active && buffer_line_of(editor.buffer, composition.offset) == line)
            {
                version = hash_combine(version, composition.version);
            }
            uint64_t key = hash_combine(_style_key(style, options), tokens.bound); // tokens to another bound are another entry
            uint32_t free_slot = cache->entries.length;
            for (uint32_t index = 0; index < cache->entries.length; index++)
            {
                line_cache_entry_t *entry = &cache->entries.data[index];
                if (!entry->live)
                {
                    free_slot = minimum(free_slot, index);
                    continue;
                }
                if (entry->line != line || entry->kind != line_cache_kind_t::line)
                {
                    continue;
                }
                if (entry->version == version && entry->style_key == key && entry->width == options.width)
                {
                    entry->used = cache->pass;
                    return &entry->paragraph;
                }
                _entry_release(cache, entry); // the line changed under it
                free_slot = minimum(free_slot, index);
                break;
            }
            if (line >= buffer_line_count(editor.buffer))
            {
                return nullptr;
            }
            line_cache_entry_t *entry = _entry_slot(cache, free_slot);
            if (!entry)
            {
                return nullptr; // the cache has no room: refused at its init, and said there
            }
            *entry = {};
            entry->line = line;
            entry->version = version;
            entry->style_key = key;
            entry->width = options.width;
            entry->used = cache->pass;
            entry->live = true;
            uint32_t composition_begin = 0;
            uint32_t composition_end = 0;
            entry->text = editor_line_text(editor, set, line, cache->allocator, &composition_begin, &composition_end);
            if (!entry->text.data)
            {
                return _entry_refused(cache, entry, context);
            }
            layout_options_t local = options;
            if (spans.spans)
            {
                entry->span_capacity = MAXIMUM_SPANS_PER_LINE;
                entry->spans = allocate_array<span_t>(cache->allocator, entry->span_capacity);
                if (!entry->spans)
                {
                    set_error("cached_line: the room for line %u's spans was refused", line);
                    entry->span_capacity = 0;
                    return _entry_refused(cache, entry, context);
                }
                spans.spans(spans.user_data, line, entry->text, entry->spans, entry->span_capacity, &entry->span_count);
                entry->span_count = minimum(entry->span_count, entry->span_capacity);
                local.spans = entry->spans;
                local.span_count = entry->span_count;
            }
            if (tokens.tokens)
            {
                // Derived from the line exactly as the paragraph is, so it is built here, keyed by
                // the same version, and a scroll back over a line it already holds rebuilds
                // neither. The provider writes into the thread's scratch and the entry keeps
                // exactly what it produced: a cache of visible lines holding the maximum per line
                // would be megabytes for a handful of tokens each.
                uint32_t asked = tokens.bound ? minimum(entry->text.length, tokens.bound) : entry->text.length; // past the provider's bound the line is plain
                uint32_t capacity = asked + 1;                                                                  // one a byte at the most
                token_t *scratch = allocate_array<token_t>(allocator_temporary(), capacity);
                if (!scratch)
                {
                    set_error("cached_line: the room for line %u's tokens was refused", line);
                    return _entry_refused(cache, entry, context);
                }
                uint32_t produced = 0;
                tokens.tokens(tokens.user_data, line, {entry->text.data, asked}, scratch, capacity, &produced);
                produced = minimum(produced, capacity);
                if (produced)
                {
                    entry->tokens = allocate_array<token_t>(cache->allocator, produced);
                    if (!entry->tokens)
                    {
                        set_error("cached_line: the room to keep line %u's %u token(s) was refused", line, produced);
                        return _entry_refused(cache, entry, context);
                    }
                    entry->token_capacity = produced;
                    memcpy(entry->tokens, scratch, (size_t)produced * sizeof(token_t));
                    entry->token_count = produced;
                }
            }
            entry->paragraph = layout(context, style, entry->text, local, cache->allocator);
            if (!entry->paragraph.lines)
            {
                return _entry_refused(cache, entry, context); // not laid out, and said: built again when next asked
            }
            return &entry->paragraph;
        }

        string_t cached_paragraph_text(const line_cache_t &cache, const paragraph_t *paragraph)
        {
            for (uint32_t index = 0; index < cache.entries.length; index++)
            {
                const line_cache_entry_t &entry = cache.entries.data[index];
                if (entry.live && &entry.paragraph == paragraph)
                {
                    return entry.text;
                }
            }
            return {};
        }

        const token_t *cached_line_tokens(const line_cache_t &cache, uint32_t line, uint32_t *count)
        {
            *count = 0;
            for (uint32_t index = 0; index < cache.entries.length; index++)
            {
                const line_cache_entry_t &entry = cache.entries.data[index];
                if (entry.live && entry.line == line && entry.kind == line_cache_kind_t::line && entry.tokens)
                {
                    *count = entry.token_count;
                    return entry.tokens;
                }
            }
            return nullptr;
        }

        // A long line's tokens alone, over its own bytes, once a version: what every row of it is
        // colored from. The line's bytes are asked of the provider whole.
        static const line_cache_entry_t *_row_line_tokens(line_cache_t *cache, const editor_t &editor, uint32_t line, const token_provider_t &tokens)
        {
            uint64_t version = editor.buffer.version;
            uint32_t free_slot = 0;
            line_cache_entry_t *found = _entry_find(cache, line, line_cache_kind_t::tokens, 0, version, tokens.bound, 0.0f, &free_slot);
            if (found)
            {
                return found;
            }
            line_cache_entry_t *entry = _entry_slot(cache, free_slot);
            if (!entry)
            {
                return nullptr; // the cache has no room: refused at its init, and said there
            }
            *entry = {};
            entry->line = line;
            entry->kind = line_cache_kind_t::tokens;
            entry->version = version;
            entry->style_key = tokens.bound; // what it was read to: another bound is another entry
            entry->used = cache->pass;
            entry->live = true;
            // Read as far as the provider's bound and no further: the rows past it are plain.
            uint32_t begin = buffer_line_offset(editor.buffer, line);
            uint32_t end = line + 1 < buffer_line_count(editor.buffer) ? buffer_line_offset(editor.buffer, line + 1) : buffer_length(editor.buffer);
            if (end > begin && buffer_at(editor.buffer, end - 1) == '\n')
            {
                end--;
            }
            if (end > begin && buffer_at(editor.buffer, end - 1) == '\r')
            {
                end--;
            }
            string_t text = buffer_text(editor.buffer, begin, tokens.bound && end - begin > tokens.bound ? begin + tokens.bound : end, allocator_temporary());
            uint32_t capacity = text.length + 1; // one a byte at the most
            token_t *scratch = text.data ? allocate_array<token_t>(allocator_temporary(), capacity) : nullptr;
            if (!scratch)
            {
                if (text.data)
                {
                    set_error("cached_row: the room for line %u's tokens was refused", line); // buffer_text says its own
                    free(allocator_temporary(), (void *)text.data, text.length + 1);
                }
                _entry_release(cache, entry);
                return nullptr;
            }
            uint32_t produced = 0;
            tokens.tokens(tokens.user_data, line, text, scratch, capacity, &produced);
            produced = minimum(produced, capacity);
            bool kept = true;
            if (produced)
            {
                entry->tokens = allocate_array<token_t>(cache->allocator, produced);
                kept = entry->tokens != nullptr;
                if (kept)
                {
                    entry->token_capacity = produced;
                    memcpy(entry->tokens, scratch, (size_t)produced * sizeof(token_t));
                    entry->token_count = produced;
                }
            }
            free(allocator_temporary(), scratch, (size_t)capacity * sizeof(token_t));
            free(allocator_temporary(), (void *)text.data, text.length + 1);
            if (!kept)
            {
                set_error("cached_row: the room to keep line %u's %u token(s) was refused", line, produced);
                _entry_release(cache, entry);
                return nullptr;
            }
            return entry;
        }

        const paragraph_t *cached_row(line_cache_t *cache, context_t context, const editor_t &editor, caret_set_t set, uint32_t line, uint32_t begin, uint32_t end, bool last, const text_style_t &style,
                                      const layout_options_t &options, const token_provider_t &tokens)
        {
            if (!cache->allocator)
            {
                line_cache_init(cache, nullptr, 0);
            }
            if (line >= buffer_line_count(editor.buffer))
            {
                return nullptr;
            }
            // The preedit, for the one row it sits in: at a row's start it is that row's, at its end
            // the next row's - but the last row's, whose end is the line's.
            uint64_t version = editor.buffer.version;
            composition_t composition = editor_composition(editor, set);
            bool holds = composition.active && composition.offset >= begin && (composition.offset < end || (last && composition.offset == end));
            if (holds)
            {
                version = hash_combine(version, composition.version);
            }
            // Keyed on whether it is colored too: a row laid out beyond the highlighter's frontier is
            // plain, and the frontier passing it is not an edit - so the colored layout is another
            // entry, made when the tokens come, and the plain one is let go by it.
            uint64_t key = hash_combine(hash_combine(_style_key(style, options), tokens.tokens ? 1u : 0u), tokens.bound);
            uint32_t free_slot = 0;
            line_cache_entry_t *found = _entry_find(cache, line, line_cache_kind_t::row, begin, version, key, options.width, &free_slot);
            if (found)
            {
                return &found->paragraph;
            }
            // The line's tokens first, sliced below: made before the row's slot is taken, so the row
            // is never the entry their slot was taken from.
            const line_cache_entry_t *line_tokens = tokens.tokens ? _row_line_tokens(cache, editor, line, tokens) : nullptr;
            if (tokens.tokens && !line_tokens)
            {
                _text_context_t *state = _context(context);
                if (state)
                {
                    _refused(state);
                }
                return nullptr; // refused, and said: never a colored row laid out plain and cached so
            }
            _entry_find(cache, line, line_cache_kind_t::row, begin, version, key, options.width, &free_slot); // a slot the tokens did not take
            line_cache_entry_t *entry = _entry_slot(cache, free_slot);
            if (!entry)
            {
                return nullptr; // the cache has no room: refused at its init, and said there
            }
            *entry = {};
            entry->line = line;
            entry->kind = line_cache_kind_t::row;
            entry->row_begin = begin;
            entry->version = version;
            entry->style_key = key;
            entry->width = options.width;
            entry->used = cache->pass;
            entry->live = true;
            uint32_t preedit_at = holds ? composition.offset - begin : 0;
            uint32_t preedit_length = holds ? composition.text.length : 0;
            uint32_t length = end - begin;
            char *bytes = (char *)allocate(cache->allocator, (size_t)length + preedit_length + 1, 1);
            if (!bytes)
            {
                set_error("cached_row: the room for a row of line %u was refused", line);
                return _entry_refused(cache, entry, context);
            }
            buffer_read(editor.buffer, begin, begin + preedit_at, bytes, preedit_at);
            if (preedit_length)
            {
                memcpy(bytes + preedit_at, composition.text.data, preedit_length);
            }
            buffer_read(editor.buffer, begin + preedit_at, end, bytes + preedit_at + preedit_length, length - preedit_at);
            bytes[length + preedit_length] = 0;
            entry->text = {bytes, length + preedit_length};
            if (line_tokens && line_tokens->token_count)
            {
                // The line's tokens that reach the row, cut to it and moved to its own bytes - past the
                // preedit by its length, as a line's are laid out over the text it is spliced into.
                uint32_t offset = begin - buffer_line_offset(editor.buffer, line);
                token_t *sliced = allocate_array<token_t>(allocator_temporary(), line_tokens->token_count);
                if (!sliced)
                {
                    set_error("cached_row: the room to slice line %u's tokens was refused", line);
                    return _entry_refused(cache, entry, context);
                }
                uint32_t count = 0;
                for (uint32_t index = 0; index < line_tokens->token_count; index++)
                {
                    token_t token = line_tokens->tokens[index];
                    if (token.byte_end <= offset || token.byte_begin >= offset + length)
                    {
                        continue;
                    }
                    token.byte_begin = token.byte_begin > offset ? token.byte_begin - offset : 0;
                    token.byte_end = minimum(token.byte_end - offset, length);
                    if (preedit_length)
                    {
                        token.byte_begin += token.byte_begin > preedit_at ? preedit_length : 0;
                        token.byte_end += token.byte_end > preedit_at ? preedit_length : 0;
                    }
                    sliced[count++] = token;
                }
                if (count)
                {
                    entry->tokens = allocate_array<token_t>(cache->allocator, count);
                    if (entry->tokens)
                    {
                        entry->token_capacity = count;
                        memcpy(entry->tokens, sliced, (size_t)count * sizeof(token_t));
                        entry->token_count = count;
                    }
                }
                free(allocator_temporary(), sliced, (size_t)line_tokens->token_count * sizeof(token_t));
                if (count && !entry->tokens)
                {
                    set_error("cached_row: the room to keep a row of line %u's %u token(s) was refused", line, count);
                    return _entry_refused(cache, entry, context);
                }
            }
            entry->paragraph = layout(context, style, entry->text, options, cache->allocator);
            if (!entry->paragraph.lines)
            {
                return _entry_refused(cache, entry, context); // not laid out, and said: built again when next asked
            }
            return &entry->paragraph;
        }

        const token_t *cached_long_line_tokens(const line_cache_t &cache, uint32_t line, uint64_t version, uint32_t *count)
        {
            *count = 0;
            for (uint32_t index = 0; index < cache.entries.length; index++)
            {
                const line_cache_entry_t &entry = cache.entries.data[index];
                if (entry.live && entry.line == line && entry.kind == line_cache_kind_t::tokens && entry.version == version)
                {
                    *count = entry.token_count;
                    return entry.tokens;
                }
            }
            return nullptr;
        }

        const token_t *cached_row_tokens(const line_cache_t &cache, uint32_t line, uint32_t begin, uint32_t *count)
        {
            *count = 0;
            for (uint32_t index = 0; index < cache.entries.length; index++)
            {
                const line_cache_entry_t &entry = cache.entries.data[index];
                if (entry.live && entry.line == line && entry.kind == line_cache_kind_t::row && entry.row_begin == begin && entry.tokens)
                {
                    *count = entry.token_count;
                    return entry.tokens;
                }
            }
            return nullptr;
        }
    } // namespace text
} // namespace pyco
