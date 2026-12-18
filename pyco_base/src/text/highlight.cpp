// highlight.cpp - the incremental tokeniser: Monaco's watermark scheme with
// four bytes per line instead of a token list per line. The lines below a frontier are chained
// from line 0 - each one tokenised from the state the one above it ended in - an edit pulls the
// frontier back to the line it touched, and the ensure walk advances it again, stopping the
// moment a recomputed exit state equals the one already stored, because the chain below it is
// then provably unchanged. Tokens themselves are produced on demand for the lines a view shows,
// into its line cache beside their paragraph.
//
// A million lines cost four megabytes of state and no tokens at all until something asks to see
// them; the walk is budgeted, so a jump to the end of that file is bounded per frame.
//
// **What a state names that does not fit in it** - C++'s raw string delimiter - is in
// the highlighter's own table (`state_table_t`): interned, so equal states still mean the same, and
// cleared exactly where the states are dropped - a splice keeps both, since the states it keeps
// name what the table holds. It is bounded by the distinct byte strings the document has had.

#include "internal.h"
#include <string.h> // memmove

namespace pyco
{
    namespace text
    {
        uint32_t state_intern(state_table_t *table, string_t bytes)
        {
            if (!table)
            {
                return 0;
            }
            for (uint32_t index = 0; index < table->strings.length; index++)
            {
                if (string_equals(table->strings.data[index], bytes))
                {
                    return index + 1;
                }
            }
            if (!table->allocator)
            {
                table->allocator = allocator_default(); // = {} is usable, as a list or a map is
            }
            if (!table->strings.allocator)
            {
                table->strings.allocator = table->allocator; // its list and its bytes from the one allocator
            }
            char *copy = (char *)allocate(table->allocator, (size_t)bytes.length + 1, 1);
            memcpy(copy, bytes.data, bytes.length);
            copy[bytes.length] = 0;
            list_push(&table->strings, string_t{copy, bytes.length});
            return table->strings.length;
        }

        string_t state_bytes(const state_table_t *table, uint32_t id) { return table && id && id <= table->strings.length ? table->strings.data[id - 1] : string_t{}; }

        void state_table_clear(state_table_t *table)
        {
            for (uint32_t index = 0; index < table->strings.length; index++)
            {
                free(table->allocator, (void *)table->strings.data[index].data, (size_t)table->strings.data[index].length + 1);
            }
            list_clear(&table->strings);
        }

        void state_table_free(state_table_t *table)
        {
            state_table_clear(table);
            list_free(&table->strings);
            *table = {};
        }

        bool highlighter_init(highlighter_t *highlighter, allocator_t *allocator, const language_t *language)
        {
            *highlighter = {};
            highlighter->allocator = allocator ? allocator : allocator_default();
            // The state table first, the one room it cannot do without: refused, false with the
            // highlighter zero but for its allocator and nothing held - the caller says what it means.
            state_table_t *states = (state_table_t *)allocate(highlighter->allocator, sizeof(state_table_t));
            if (!states)
            {
                return false;
            }
            *states = {};
            states->allocator = highlighter->allocator;
            list_init(&states->strings, highlighter->allocator, 4);
            highlighter->states = states;
            highlighter->language = language ? language : language_plain();
            list_init(&highlighter->exit_states, highlighter->allocator, 256); // a hint: refused, the states grow as walked
            PYCO_ASSERT(_language_tables_sorted(highlighter->language));       // spec_tokenize searches them by bisection
            return true;
        }

        void highlighter_free(highlighter_t *highlighter)
        {
            list_free(&highlighter->exit_states);
            if (highlighter->states)
            {
                state_table_free(highlighter->states);
                free(highlighter->allocator, highlighter->states, sizeof(state_table_t));
            }
            allocator_t *allocator = highlighter->allocator;
            *highlighter = {};
            highlighter->allocator = allocator;
        }

        // Everything the states said is about the language they were computed under, so a change
        // of language is a resynchronisation and not a splice.
        void highlighter_set_language(highlighter_t *highlighter, const language_t *language)
        {
            const language_t *chosen = language ? language : language_plain();
            if (highlighter->language == chosen)
            {
                return;
            }
            highlighter->language = chosen;
            list_clear(&highlighter->exit_states);
            state_table_clear(highlighter->states);
            highlighter->frontier = 0;
            highlighter->unverified = 0;
            highlighter->synchronised = false;
            PYCO_ASSERT(_language_tables_sorted(chosen)); // spec_tokenize searches them by bisection
        }

        void highlighter_set_bound(highlighter_t *highlighter, uint32_t bytes)
        {
            if (highlighter->bound == bytes)
            {
                return;
            }
            highlighter->bound = bytes;
            list_clear(&highlighter->exit_states); // a long line's exit state was its entry's under one bound and its own under another
            state_table_clear(highlighter->states);
            highlighter->frontier = 0;
            highlighter->unverified = 0;
            highlighter->synchronised = false;
        }

        uint32_t highlighter_bound(const highlighter_t &highlighter) { return highlighter.bound ? highlighter.bound : TOKENIZE_LINE_BYTES; }

        // The line's text without its ending, as offsets.
        static void _line_text(const buffer_t &buffer, uint32_t line, uint32_t *begin, uint32_t *end)
        {
            *begin = buffer_line_offset(buffer, line);
            uint32_t text_end = line + 1 < buffer_line_count(buffer) ? buffer_line_offset(buffer, line + 1) : buffer_length(buffer);
            if (text_end > *begin && buffer_at(buffer, text_end - 1) == '\n')
            {
                text_end--;
            }
            if (text_end > *begin && buffer_at(buffer, text_end - 1) == '\r')
            {
                text_end--;
            }
            *end = text_end;
        }

        string_t highlighter_text(const highlighter_t &highlighter, const buffer_t &buffer, uint32_t line, allocator_t *allocator)
        {
            uint32_t begin = 0;
            uint32_t end = 0;
            _line_text(buffer, line, &begin, &end);
            uint32_t bound = highlighter_bound(highlighter);
            return buffer_text(buffer, begin, end - begin > bound ? begin + bound : end, allocator);
        }

        static uint32_t _tokenize_line(const highlighter_t &highlighter, string_t text, uint32_t entry_state, token_t *tokens, uint32_t capacity, uint32_t *count)
        {
            *count = 0;
            text.length = minimum(text.length, highlighter_bound(highlighter)); // past the bound the line is plain
            const language_t *language = highlighter.language;
            if (!language || !language->tokenize)
            {
                return 0; // a language with no tokeniser: every line is plain and stateless
            }
            return language->tokenize(language->tokenize_user_data, text, entry_state, tokens, capacity, count, highlighter.states);
        }

        // The exit state of one line, without keeping its tokens: the same walk the view's tokens come
        // from, its output thrown away. A line longer than the bound is not read at all: its exit
        // state is its entry state - its length is all that is asked. False, said
        // by error(), for a refused read: a line read as empty would hand the lines below a wrong state.
        static bool _exit_state(const highlighter_t &highlighter, const buffer_t &buffer, uint32_t line, uint32_t entry_state, allocator_t *scratch, uint32_t *state)
        {
            uint32_t begin = 0;
            uint32_t end = 0;
            _line_text(buffer, line, &begin, &end);
            if (end - begin > highlighter_bound(highlighter))
            {
                *state = entry_state;
                return true;
            }
            string_t text = buffer_text(buffer, begin, end, scratch);
            if (!text.data)
            {
                return false;
            }
            token_t *tokens = allocate_array<token_t>(scratch, (size_t)text.length + 1); // one a byte at the most: tokens are not empty and do not overlap
            if (!tokens)
            {
                set_error("highlighter: the room for the tokens of %u bytes was refused", text.length);
                free(scratch, (void *)text.data, text.length + 1);
                return false;
            }
            uint32_t count = 0;
            *state = _tokenize_line(highlighter, text, entry_state, tokens, text.length + 1, &count);
            free(scratch, tokens, ((size_t)text.length + 1) * sizeof(token_t));
            free(scratch, (void *)text.data, text.length + 1);
            return true;
        }

        // The states above the first edited line stand; the ones below it move by the lines the
        // edit added or took. `map_line` answers for one position, which is not this: a splice is
        // a memmove of the array's tail, and doing it per entry would be a walk of the file.
        static void _splice(highlighter_t *highlighter, const edit_record_t *records, uint32_t count, uint32_t lines)
        {
            for (uint32_t index = 0; index < count; index++)
            {
                const edit_record_t &record = records[index];
                uint32_t first = record.line; // the line the edit began on: its own state may have changed
                if (first < highlighter->frontier)
                {
                    highlighter->frontier = first;
                }
                if (record.removed_lines == record.inserted_lines)
                {
                    continue; // the line count did not move: nothing below shifts
                }
                uint32_t states = highlighter->exit_states.length;
                if (first >= states)
                {
                    continue; // the edit is past what is known: the walk will reach it
                }
                if (record.inserted_lines > record.removed_lines)
                {
                    uint32_t added = record.inserted_lines - record.removed_lines;
                    if (!list_resize(&highlighter->exit_states, states + added))
                    {
                        // **Its room refused**: the states from the edited line on are forgotten, which
                        // needs no room - the frontier is already at or above it, so the walk derives them again,
                        // and with none kept past it there is nothing it could stop early on. Said; nothing moved.
                        set_error("highlighter: the room for %u more lines' states was refused: they are walked again from line %u", added, first);
                        list_truncate(&highlighter->exit_states, first);
                        highlighter->unverified = minimum(highlighter->unverified, first);
                        continue;
                    }
                    memmove(highlighter->exit_states.data + first + added, highlighter->exit_states.data + first, (states - first) * sizeof(uint32_t));
                    // The positions the insertion opened still carry the states of the lines that
                    // were there, and a state that happens to equal one of them says nothing about
                    // the chain below: the walk may not stop early before it is past them. Only an
                    // insertion has this - a removal leaves the joined line the state of its tail,
                    // which is exactly the state to compare against.
                    if (highlighter->unverified > first)
                    {
                        highlighter->unverified += added;
                    }
                    highlighter->unverified = maximum(highlighter->unverified, first + added);
                }
                else
                {
                    uint32_t removed = minimum(record.removed_lines - record.inserted_lines, states - first);
                    memmove(highlighter->exit_states.data + first, highlighter->exit_states.data + first + removed, (states - first - removed) * sizeof(uint32_t));
                    list_truncate(&highlighter->exit_states, states - removed);
                    if (highlighter->unverified > first)
                    {
                        highlighter->unverified = maximum(first, highlighter->unverified - minimum(removed, highlighter->unverified - first));
                    }
                }
            }
            if (highlighter->exit_states.length > lines)
            {
                list_truncate(&highlighter->exit_states, lines);
            }
            if (highlighter->frontier > highlighter->exit_states.length)
            {
                highlighter->frontier = highlighter->exit_states.length;
            }
        }

        static void _resynchronise(highlighter_t *highlighter)
        {
            list_clear(&highlighter->exit_states);
            state_table_clear(highlighter->states);
            highlighter->frontier = 0;
            highlighter->unverified = 0;
        }

        bool highlighter_ensure(highlighter_t *highlighter, const buffer_t &buffer, uint32_t line, uint32_t budget)
        {
            if (!highlighter->allocator)
            {
                return false;
            }
            uint32_t lines = buffer_line_count(buffer);
            const edit_record_t *records = nullptr;
            uint32_t record_count = 0;
            if (!highlighter->synchronised || !buffer_edits_since(buffer, highlighter->watermark, &records, &record_count))
            {
                _resynchronise(highlighter); // the first pass, or a watermark that fell off the journal: the same code path
            }
            else if (record_count)
            {
                _splice(highlighter, records, record_count, lines);
            }
            highlighter->watermark = buffer.version;
            highlighter->synchronised = true;
            uint32_t target = minimum(line + 1, lines); // lines [0, target) must be chained
            if (highlighter->frontier >= target)
            {
                return true;
            }

            allocator_t *scratch = highlighter->allocator;
            uint32_t remaining = budget ? budget : HIGHLIGHT_BUDGET_LINES;
            while (highlighter->frontier < target && remaining)
            {
                uint32_t current = highlighter->frontier;
                uint32_t entry = current ? highlighter->exit_states.data[current - 1] : 0;
                bool known = current < highlighter->exit_states.length;
                // A refusal stops the walk where it is, said: the frontier stays, and the next call
                // goes on from it.
                if (!known && !list_reserve_more(&highlighter->exit_states, 1))
                {
                    set_error("highlighter: the room for the state of line %u was refused", current);
                    break;
                }
                uint32_t state = 0;
                if (!_exit_state(*highlighter, buffer, current, entry, scratch, &state))
                {
                    break;
                }
                uint32_t stored = known ? highlighter->exit_states.data[current] : 0;
                if (known)
                {
                    highlighter->exit_states.data[current] = state;
                }
                else
                {
                    list_push(&highlighter->exit_states, state);
                }
                remaining--;
                if (known && stored == state && current >= highlighter->unverified)
                {
                    // The chain rejoins what was already chained: every line below this one was
                    // tokenised from a state that has not moved, so the whole of what is stored is
                    // valid again. This is what makes an edit on a stateless line one line of work
                    // and an edit inside a block comment exactly as much as the comment is long.
                    highlighter->frontier = highlighter->exit_states.length;
                    continue;
                }
                highlighter->frontier = current + 1;
            }
            if (highlighter->frontier >= highlighter->unverified)
            {
                highlighter->unverified = 0; // every position a splice left in doubt has been walked
            }
            return highlighter->frontier >= target;
        }

        void highlighter_tokens(const highlighter_t &highlighter, uint32_t line, string_t line_text, token_t *tokens, uint32_t capacity, uint32_t *count)
        {
            *count = 0;
            if (line >= highlighter.frontier || line > highlighter.exit_states.length)
            {
                return; // beyond the frontier its entry state is unknown: the view draws it plain
            }
            uint32_t entry = line ? highlighter.exit_states.data[line - 1] : 0;
            _tokenize_line(highlighter, line_text, entry, tokens, capacity, count);
        }
    } // namespace text
} // namespace pyco
