// bidi.cpp - the Unicode Bidirectional Algorithm, UAX #9, on one paragraph's code points: P2-P3, the
// explicit levels and directions of X1-X10, the weak types W1-W7, the paired brackets of N0, the neutrals N1-N2 and the
// implicit levels I1-I2; then, for a line of it, L1's resets and L2's reordering. Pure code: no layout, no glyphs, any
// thread, scratch memory only. Its tie into layout - visual runs, split carets, a byte range's rectangles - is still to
// come; until then the seam is internal (text/internal.h).
//
// Checked against every case of Unicode's BidiTest and BidiCharacterTest at the tables' version (tests/core/data).
// Characters rule X9 removes - the embeddings, the overrides, PDF and BN - are removed here too, not retained as section
// 5.2 allows: their level is BIDI_REMOVED and they take no place in a line's order, which is what both files expect.

#include "internal.h"
#include "unicode_tables.h" // BIDI_CLASSES, BIDI_BRACKETS

namespace pyco
{
    namespace text
    {
        constexpr uint32_t _BIDI_MAX_DEPTH = 125;    // BD2: the deepest explicit embedding level
        constexpr uint32_t _BIDI_BRACKET_STACK = 63; // BD16: the paired brackets' stack

        // ---- the classes -----------------------------------------------------------------------------

        static constexpr _bidi_class_t _bidi_search(uint32_t codepoint)
        {
            uint32_t low = 0;
            uint32_t high = PYCO_COUNT_OF(BIDI_CLASSES);
            while (low < high)
            {
                uint32_t middle = (low + high) / 2;
                if (codepoint < BIDI_CLASSES[middle].first)
                {
                    high = middle;
                }
                else if (codepoint > BIDI_CLASSES[middle].last)
                {
                    low = middle + 1;
                }
                else
                {
                    return BIDI_CLASSES[middle].value;
                }
            }
            return _bidi_class_t::left_to_right; // past U+10FFFF: the table covers every code point
        }

        // The classes of the code points under 0x80, worked out from the table when this file is compiled, so ASCII is
        // answered without a search and never by a second copy of the data.
        struct _bidi_ascii_t
        {
            _bidi_class_t classes[0x80];
        };
        static constexpr _bidi_ascii_t _bidi_ascii()
        {
            _bidi_ascii_t table = {};
            for (uint32_t codepoint = 0; codepoint < 0x80; codepoint++)
            {
                table.classes[codepoint] = _bidi_search(codepoint);
            }
            return table;
        }
        static constexpr _bidi_ascii_t BIDI_ASCII = _bidi_ascii();

        _bidi_class_t _bidi_class(uint32_t codepoint) { return codepoint < 0x80 ? BIDI_ASCII.classes[codepoint] : _bidi_search(codepoint); }

        // BD16 compares brackets by canonical equivalence, and the only paired brackets that differ under it are
        // U+2329/U+232A against U+3008/U+3009 (UAX #9: no other such pair will be added).
        static uint32_t _bracket_canonical(uint32_t codepoint) { return codepoint == 0x2329 ? 0x3008 : codepoint == 0x232A ? 0x3009
                                                                                                                           : codepoint; }

        static const _bidi_bracket_t *_bracket_of(uint32_t codepoint)
        {
            uint32_t low = 0;
            uint32_t high = PYCO_COUNT_OF(BIDI_BRACKETS);
            while (low < high)
            {
                uint32_t middle = (low + high) / 2;
                if (codepoint < BIDI_BRACKETS[middle].codepoint)
                {
                    high = middle;
                }
                else if (codepoint > BIDI_BRACKETS[middle].codepoint)
                {
                    low = middle + 1;
                }
                else
                {
                    return &BIDI_BRACKETS[middle];
                }
            }
            return nullptr;
        }

        static bool _is_isolate_initiator(_bidi_class_t value) { return value == _bidi_class_t::left_to_right_isolate || value == _bidi_class_t::right_to_left_isolate || value == _bidi_class_t::first_strong_isolate; }
        static bool _is_removed(_bidi_class_t value)
        {
            return value == _bidi_class_t::left_to_right_embedding || value == _bidi_class_t::left_to_right_override || value == _bidi_class_t::right_to_left_embedding || value == _bidi_class_t::right_to_left_override || value == _bidi_class_t::pop_directional_format || value == _bidi_class_t::boundary_neutral;
        }
        static bool _is_neutral(_bidi_class_t value) // NI: what N1 and N2 resolve
        {
            return value == _bidi_class_t::paragraph_separator || value == _bidi_class_t::segment_separator || value == _bidi_class_t::whitespace || value == _bidi_class_t::other_neutral || _is_isolate_initiator(value) || value == _bidi_class_t::pop_directional_isolate;
        }
        // The strong direction a resolved type counts as in N0 and N1: EN and AN as R. ON (none) for anything else.
        static _bidi_class_t _strong(_bidi_class_t value)
        {
            if (value == _bidi_class_t::left_to_right)
            {
                return _bidi_class_t::left_to_right;
            }
            if (value == _bidi_class_t::right_to_left || value == _bidi_class_t::arabic_letter || value == _bidi_class_t::european_number || value == _bidi_class_t::arabic_number)
            {
                return _bidi_class_t::right_to_left;
            }
            return _bidi_class_t::other_neutral;
        }
        static _bidi_class_t _direction_of(uint32_t level) { return level & 1 ? _bidi_class_t::right_to_left : _bidi_class_t::left_to_right; }

        // ---- P2-P3, BD9 ---------------------------------------------------------------------------------

        // BD9: each isolate initiator's matching PDI, `count` for none.
        static void _matching_pdis(const _bidi_class_t *classes, uint32_t count, uint32_t *matching, uint32_t *stack)
        {
            uint32_t depth = 0;
            for (uint32_t index = 0; index < count; index++)
            {
                matching[index] = count;
                if (_is_isolate_initiator(classes[index]))
                {
                    stack[depth++] = index;
                }
                else if (classes[index] == _bidi_class_t::pop_directional_isolate && depth)
                {
                    matching[stack[--depth]] = index;
                }
                else if (classes[index] == _bidi_class_t::paragraph_separator)
                {
                    depth = 0; // a paragraph's end ends every isolate in it
                }
            }
        }

        // P2: the first L, R or AL in [begin, end), skipping what an isolate holds: 0 for L, 1 for R and AL, -1 for none.
        static int32_t _first_strong(const _bidi_class_t *classes, const uint32_t *matching, uint32_t begin, uint32_t end)
        {
            for (uint32_t index = begin; index < end; index++)
            {
                _bidi_class_t value = classes[index];
                if (value == _bidi_class_t::left_to_right)
                {
                    return 0;
                }
                if (value == _bidi_class_t::right_to_left || value == _bidi_class_t::arabic_letter)
                {
                    return 1;
                }
                if (_is_isolate_initiator(value))
                {
                    index = matching[index]; // to its PDI, which the loop steps past; past the end where it has none
                }
            }
            return -1;
        }

        // ---- X1-X8 ---------------------------------------------------------------------------------------

        struct _bidi_status_t // a directional status stack entry (X1)
        {
            uint8_t level;
            _bidi_class_t override; // ON for neutral, else L or R
            bool isolate;
        };

        // The explicit levels and the types the overrides set: `levels` for every character (a removed one's is the
        // level it stood at), `types` the classes with the overrides applied.
        static void _explicit(const _bidi_class_t *classes, const uint32_t *matching, uint32_t count, uint8_t paragraph_level, uint8_t *levels, _bidi_class_t *types)
        {
            _bidi_status_t stack[_BIDI_MAX_DEPTH + 2];
            uint32_t depth = 0;
            stack[depth++] = {paragraph_level, _bidi_class_t::other_neutral, false};
            uint32_t overflow_isolates = 0;
            uint32_t overflow_embeddings = 0;
            uint32_t valid_isolates = 0;
            for (uint32_t index = 0; index < count; index++)
            {
                _bidi_class_t value = classes[index];
                types[index] = value;
                const _bidi_status_t &top = stack[depth - 1];
                switch (value)
                {
                case _bidi_class_t::right_to_left_embedding:
                case _bidi_class_t::left_to_right_embedding:
                case _bidi_class_t::right_to_left_override:
                case _bidi_class_t::left_to_right_override:
                {
                    // X2-X5: the next odd level for the right-to-left ones, the next even for the left-to-right
                    levels[index] = top.level;
                    bool right = value == _bidi_class_t::right_to_left_embedding || value == _bidi_class_t::right_to_left_override;
                    uint32_t next = right ? (top.level + 1u) | 1u : (top.level + 2u) & ~1u;
                    if (next <= _BIDI_MAX_DEPTH && overflow_isolates == 0 && overflow_embeddings == 0)
                    {
                        _bidi_class_t override = value == _bidi_class_t::right_to_left_override ? _bidi_class_t::right_to_left : value == _bidi_class_t::left_to_right_override ? _bidi_class_t::left_to_right
                                                                                                                                                                                : _bidi_class_t::other_neutral;
                        stack[depth++] = {(uint8_t)next, override, false};
                    }
                    else if (overflow_isolates == 0)
                    {
                        overflow_embeddings++;
                    }
                    break;
                }
                case _bidi_class_t::right_to_left_isolate:
                case _bidi_class_t::left_to_right_isolate:
                case _bidi_class_t::first_strong_isolate:
                {
                    // X5a-X5c: the initiator at the level outside it; an FSI is the direction of what it holds (P2-P3)
                    levels[index] = top.level;
                    if (top.override != _bidi_class_t::other_neutral)
                    {
                        types[index] = top.override;
                    }
                    bool right = value == _bidi_class_t::right_to_left_isolate;
                    if (value == _bidi_class_t::first_strong_isolate)
                    {
                        right = _first_strong(classes, matching, index + 1, matching[index]) == 1;
                    }
                    uint32_t next = right ? (top.level + 1u) | 1u : (top.level + 2u) & ~1u;
                    if (next <= _BIDI_MAX_DEPTH && overflow_isolates == 0 && overflow_embeddings == 0)
                    {
                        valid_isolates++;
                        stack[depth++] = {(uint8_t)next, _bidi_class_t::other_neutral, true};
                    }
                    else
                    {
                        overflow_isolates++;
                    }
                    break;
                }
                case _bidi_class_t::pop_directional_isolate:
                {
                    // X6a: the PDI ends its isolate, and everything opened inside it, and stands at the level outside
                    if (overflow_isolates > 0)
                    {
                        overflow_isolates--;
                    }
                    else if (valid_isolates > 0)
                    {
                        overflow_embeddings = 0;
                        while (!stack[depth - 1].isolate)
                        {
                            depth--;
                        }
                        depth--;
                        valid_isolates--;
                    }
                    const _bidi_status_t &outside = stack[depth - 1];
                    levels[index] = outside.level;
                    if (outside.override != _bidi_class_t::other_neutral)
                    {
                        types[index] = outside.override;
                    }
                    break;
                }
                case _bidi_class_t::pop_directional_format:
                {
                    // X7
                    levels[index] = top.level;
                    if (overflow_isolates == 0 && overflow_embeddings > 0)
                    {
                        overflow_embeddings--;
                    }
                    else if (overflow_isolates == 0 && !top.isolate && depth >= 2)
                    {
                        depth--;
                    }
                    break;
                }
                case _bidi_class_t::paragraph_separator:
                {
                    // X8: a paragraph's end, at the paragraph's level; every embedding and isolate ends with it
                    levels[index] = paragraph_level;
                    break;
                }
                case _bidi_class_t::boundary_neutral:
                {
                    levels[index] = top.level; // removed by X9
                    break;
                }
                case _bidi_class_t::left_to_right:
                case _bidi_class_t::right_to_left:
                case _bidi_class_t::arabic_letter:
                case _bidi_class_t::european_number:
                case _bidi_class_t::european_separator:
                case _bidi_class_t::european_terminator:
                case _bidi_class_t::arabic_number:
                case _bidi_class_t::common_separator:
                case _bidi_class_t::nonspacing_mark:
                case _bidi_class_t::segment_separator:
                case _bidi_class_t::whitespace:
                case _bidi_class_t::other_neutral:
                {
                    // X6: everything else at the current level, its type the override's where there is one
                    levels[index] = top.level;
                    if (top.override != _bidi_class_t::other_neutral)
                    {
                        types[index] = top.override;
                    }
                    break;
                }
                }
            }
        }

        // ---- W1-W7, N0-N2, I1-I2 on one isolating run sequence ---------------------------------------------

        // `sequence` holds the sequence's characters' indices (none removed); `types` and `levels` the paragraph's.
        static void _resolve_sequence(const uint32_t *sequence, uint32_t length, const uint32_t *codepoints, _bidi_class_t sos, _bidi_class_t eos, _bidi_class_t *types, uint8_t *levels,
                                      _bidi_class_t *working, _bidi_class_t *initial, uint32_t *scratch)
        {
            uint8_t level = levels[sequence[0]];
            _bidi_class_t embedding = _direction_of(level);
            for (uint32_t position = 0; position < length; position++)
            {
                working[position] = types[sequence[position]];
                initial[position] = working[position]; // what N0's marks are told by: the type before W1
            }
            // W1: a nonspacing mark takes the type before it - sos at the start, ON after an isolate initiator or a PDI
            for (uint32_t position = 0; position < length; position++)
            {
                if (working[position] == _bidi_class_t::nonspacing_mark)
                {
                    working[position] = position == 0 ? sos : (_is_isolate_initiator(working[position - 1]) || working[position - 1] == _bidi_class_t::pop_directional_isolate) ? _bidi_class_t::other_neutral
                                                                                                                                                                                : working[position - 1];
                }
            }
            // W2: a European number after an Arabic letter (the last strong before it) is an Arabic number; W3: AL is R
            _bidi_class_t last_strong = sos;
            for (uint32_t position = 0; position < length; position++)
            {
                if (working[position] == _bidi_class_t::left_to_right || working[position] == _bidi_class_t::right_to_left || working[position] == _bidi_class_t::arabic_letter)
                {
                    last_strong = working[position];
                }
                else if (working[position] == _bidi_class_t::european_number && last_strong == _bidi_class_t::arabic_letter)
                {
                    working[position] = _bidi_class_t::arabic_number;
                }
            }
            for (uint32_t position = 0; position < length; position++)
            {
                if (working[position] == _bidi_class_t::arabic_letter)
                {
                    working[position] = _bidi_class_t::right_to_left;
                }
            }
            // W4: one separator between two numbers of a kind
            for (uint32_t position = 1; position + 1 < length; position++)
            {
                if (working[position] == _bidi_class_t::european_separator && working[position - 1] == _bidi_class_t::european_number && working[position + 1] == _bidi_class_t::european_number)
                {
                    working[position] = _bidi_class_t::european_number;
                }
                else if (working[position] == _bidi_class_t::common_separator && working[position - 1] == _bidi_class_t::european_number && working[position + 1] == _bidi_class_t::european_number)
                {
                    working[position] = _bidi_class_t::european_number;
                }
                else if (working[position] == _bidi_class_t::common_separator && working[position - 1] == _bidi_class_t::arabic_number && working[position + 1] == _bidi_class_t::arabic_number)
                {
                    working[position] = _bidi_class_t::arabic_number;
                }
            }
            // W5: a run of European terminators beside a European number is European numbers
            for (uint32_t position = 0; position < length;)
            {
                if (working[position] != _bidi_class_t::european_terminator)
                {
                    position++;
                    continue;
                }
                uint32_t end = position;
                while (end < length && working[end] == _bidi_class_t::european_terminator)
                {
                    end++;
                }
                bool beside = (position > 0 && working[position - 1] == _bidi_class_t::european_number) || (end < length && working[end] == _bidi_class_t::european_number);
                for (uint32_t at = position; at < end && beside; at++)
                {
                    working[at] = _bidi_class_t::european_number;
                }
                position = end;
            }
            // W6: the separators and terminators left are other neutrals; W7: a European number after an L is L
            for (uint32_t position = 0; position < length; position++)
            {
                if (working[position] == _bidi_class_t::european_separator || working[position] == _bidi_class_t::european_terminator || working[position] == _bidi_class_t::common_separator)
                {
                    working[position] = _bidi_class_t::other_neutral;
                }
            }
            last_strong = sos;
            for (uint32_t position = 0; position < length; position++)
            {
                if (working[position] == _bidi_class_t::left_to_right || working[position] == _bidi_class_t::right_to_left)
                {
                    last_strong = working[position];
                }
                else if (working[position] == _bidi_class_t::european_number && last_strong == _bidi_class_t::left_to_right)
                {
                    working[position] = _bidi_class_t::left_to_right;
                }
            }

            // N0: the paired brackets (BD16), found among the characters still ON, in the order they open
            if (codepoints)
            {
                uint32_t *openers = scratch;                     // the stack: the opener's position
                uint32_t *pairs = scratch + _BIDI_BRACKET_STACK; // the pairs: opener and closer positions, two each
                uint32_t pair_count = 0;
                uint32_t stack_depth = 0;
                bool overflowed = false;
                for (uint32_t position = 0; position < length && !overflowed; position++)
                {
                    if (working[position] != _bidi_class_t::other_neutral)
                    {
                        continue;
                    }
                    const _bidi_bracket_t *bracket = _bracket_of(codepoints[sequence[position]]);
                    if (!bracket)
                    {
                        continue;
                    }
                    if (bracket->opening)
                    {
                        if (stack_depth == _BIDI_BRACKET_STACK)
                        {
                            overflowed = true; // BD16: stop, and the list is empty
                            break;
                        }
                        openers[stack_depth++] = position;
                        continue;
                    }
                    uint32_t closing = _bracket_canonical(codepoints[sequence[position]]);
                    for (uint32_t entry = stack_depth; entry > 0;)
                    {
                        entry--;
                        if (_bracket_canonical(_bracket_of(codepoints[sequence[openers[entry]]])->pair) == closing)
                        {
                            pairs[2 * pair_count] = openers[entry];
                            pairs[2 * pair_count + 1] = position;
                            pair_count++;
                            stack_depth = entry;
                            break;
                        }
                    }
                }
                if (overflowed)
                {
                    pair_count = 0;
                }
                // in the order of their openers (insertion sort: a closing order found them)
                for (uint32_t pair = 1; pair < pair_count; pair++)
                {
                    uint32_t open = pairs[2 * pair];
                    uint32_t close = pairs[2 * pair + 1];
                    uint32_t at = pair;
                    while (at > 0 && pairs[2 * (at - 1)] > open)
                    {
                        pairs[2 * at] = pairs[2 * (at - 1)];
                        pairs[2 * at + 1] = pairs[2 * (at - 1) + 1];
                        at--;
                    }
                    pairs[2 * at] = open;
                    pairs[2 * at + 1] = close;
                }
                for (uint32_t pair = 0; pair < pair_count; pair++)
                {
                    uint32_t open = pairs[2 * pair];
                    uint32_t close = pairs[2 * pair + 1];
                    bool matching = false;
                    bool opposite = false;
                    for (uint32_t position = open + 1; position < close; position++)
                    {
                        _bidi_class_t strong = _strong(working[position]);
                        matching = matching || strong == embedding;
                        opposite = opposite || (strong != _bidi_class_t::other_neutral && strong != embedding);
                    }
                    _bidi_class_t set = _bidi_class_t::other_neutral;
                    if (matching)
                    {
                        set = embedding; // N0 b
                    }
                    else if (opposite)
                    {
                        // N0 c: the context before the opener decides
                        _bidi_class_t context = sos;
                        for (uint32_t position = open; position > 0;)
                        {
                            position--;
                            _bidi_class_t strong = _strong(working[position]);
                            if (strong != _bidi_class_t::other_neutral)
                            {
                                context = strong;
                                break;
                            }
                        }
                        set = context != embedding ? context : embedding;
                    }
                    if (set == _bidi_class_t::other_neutral)
                    {
                        continue; // N0 d: no strong type inside
                    }
                    working[open] = set;
                    working[close] = set;
                    // the marks that were NSM before W1 and follow a bracket take its type
                    for (uint32_t position = open + 1; position < length && initial[position] == _bidi_class_t::nonspacing_mark; position++)
                    {
                        working[position] = set;
                    }
                    for (uint32_t position = close + 1; position < length && initial[position] == _bidi_class_t::nonspacing_mark; position++)
                    {
                        working[position] = set;
                    }
                }
            }

            // N1-N2: a run of neutrals takes the direction of the text either side where the two agree, else the
            // embedding's
            for (uint32_t position = 0; position < length;)
            {
                if (!_is_neutral(working[position]))
                {
                    position++;
                    continue;
                }
                uint32_t end = position;
                while (end < length && _is_neutral(working[end]))
                {
                    end++;
                }
                _bidi_class_t before = position == 0 ? sos : _strong(working[position - 1]);
                _bidi_class_t after = end == length ? eos : _strong(working[end]);
                _bidi_class_t set = before == after && before != _bidi_class_t::other_neutral ? before : embedding;
                for (uint32_t at = position; at < end; at++)
                {
                    working[at] = set;
                }
                position = end;
            }

            // I1-I2: the implicit levels
            for (uint32_t position = 0; position < length; position++)
            {
                uint8_t &at = levels[sequence[position]];
                if ((at & 1) == 0)
                {
                    at = (uint8_t)(at + (working[position] == _bidi_class_t::right_to_left ? 1 : (working[position] == _bidi_class_t::arabic_number || working[position] == _bidi_class_t::european_number) ? 2
                                                                                                                                                                                                            : 0));
                }
                else
                {
                    at = (uint8_t)(at + ((working[position] == _bidi_class_t::left_to_right || working[position] == _bidi_class_t::european_number || working[position] == _bidi_class_t::arabic_number) ? 1 : 0));
                }
                types[sequence[position]] = working[position];
            }
        }

        // ---- the paragraph -----------------------------------------------------------------------------------

        bool _bidi_resolve(const _bidi_class_t *classes, const uint32_t *codepoints, uint32_t count, _bidi_direction_t direction, uint8_t *levels, uint8_t *paragraph_level_out)
        {
            // **Every table before the first write of `levels`**, which is the caller's: each is sized by
            // `count`, which the kept characters and their runs are never more than, so a refusal leaves `levels` as it was.
            allocator_t *scratch = allocator_temporary();
            uint32_t *matching = allocate_array<uint32_t>(scratch, count + 1);
            uint32_t *stack = allocate_array<uint32_t>(scratch, count + 1);
            _bidi_class_t *types = allocate_array<_bidi_class_t>(scratch, count + 1);
            uint8_t *explicit_levels = allocate_array<uint8_t>(scratch, count + 1);
            uint32_t *kept = allocate_array<uint32_t>(scratch, count + 1);
            uint32_t *run_begin = allocate_array<uint32_t>(scratch, count + 1); // positions in `kept`
            uint32_t *run_end = allocate_array<uint32_t>(scratch, count + 1);
            int32_t *run_at = allocate_array<int32_t>(scratch, count + 1); // the run a character begins, -1 for none
            uint32_t *sequence = allocate_array<uint32_t>(scratch, count + 1);
            _bidi_class_t *working = allocate_array<_bidi_class_t>(scratch, count + 1);
            _bidi_class_t *initial = allocate_array<_bidi_class_t>(scratch, count + 1);
            uint32_t *brackets = allocate_array<uint32_t>(scratch, _BIDI_BRACKET_STACK + 2 * (size_t)count + 2);
            bool *chained = allocate_array<bool>(scratch, count + 1); // a run an isolate's sequence already took
            if (!matching || !stack || !types || !explicit_levels || !kept || !run_begin || !run_end || !run_at || !sequence || !working || !initial || !brackets || !chained)
            {
                set_error("text: bidi: the room to resolve %u code point(s) was refused", count);
                return false; // a scratch arena's blocks: the host's rewind takes what was had
            }
            _matching_pdis(classes, count, matching, stack);
            // P2-P3
            uint8_t paragraph_level = direction == _bidi_direction_t::right_to_left ? 1 : 0;
            if (direction == _bidi_direction_t::automatic)
            {
                paragraph_level = _first_strong(classes, matching, 0, count) == 1 ? 1 : 0;
            }
            _explicit(classes, matching, count, paragraph_level, levels, types);
            // X10 reads the explicit levels - the runs, sos and eos - while I1-I2 raise `levels` one sequence at a time: a
            // sequence's sos is never told by the level a sequence before it was raised to
            for (uint32_t index = 0; index < count; index++)
            {
                explicit_levels[index] = levels[index];
            }

            // X10: the level runs of what X9 keeps, chained into isolating run sequences across matched isolates
            uint32_t kept_count = 0;
            for (uint32_t index = 0; index < count; index++)
            {
                if (!_is_removed(classes[index]))
                {
                    kept[kept_count++] = index;
                }
            }
            for (uint32_t index = 0; index < count; index++)
            {
                run_at[index] = -1;
            }
            uint32_t run_count = 0;
            for (uint32_t position = 0; position < kept_count; position++)
            {
                if (position == 0 || explicit_levels[kept[position]] != explicit_levels[kept[position - 1]])
                {
                    run_at[kept[position]] = (int32_t)run_count;
                    run_begin[run_count++] = position;
                }
                run_end[run_count - 1] = position + 1;
            }
            for (uint32_t run = 0; run < run_count; run++)
            {
                chained[run] = false;
            }
            for (uint32_t run = 0; run < run_count; run++)
            {
                if (chained[run])
                {
                    continue; // it begins with the PDI of an initiator whose sequence it continues
                }
                uint32_t length = 0;
                uint32_t current = run;
                for (;;)
                {
                    for (uint32_t position = run_begin[current]; position < run_end[current]; position++)
                    {
                        sequence[length++] = kept[position];
                    }
                    uint32_t last = sequence[length - 1];
                    if (!_is_isolate_initiator(classes[last]) || matching[last] >= count || run_at[matching[last]] < 0)
                    {
                        break;
                    }
                    current = (uint32_t)run_at[matching[last]];
                    chained[current] = true;
                }
                // sos and eos: the higher of the sequence's level and the level beside it, its direction
                uint8_t level = explicit_levels[sequence[0]];
                uint8_t before = paragraph_level;
                for (uint32_t index = sequence[0]; index > 0;)
                {
                    index--;
                    if (!_is_removed(classes[index]))
                    {
                        before = explicit_levels[index];
                        break;
                    }
                }
                uint8_t after = paragraph_level;
                uint32_t last = sequence[length - 1];
                if (!_is_isolate_initiator(classes[last]))
                {
                    for (uint32_t index = last + 1; index < count; index++)
                    {
                        if (!_is_removed(classes[index]))
                        {
                            after = explicit_levels[index];
                            break;
                        }
                    }
                }
                _bidi_class_t sos = _direction_of(level > before ? level : before);
                _bidi_class_t eos = _direction_of(level > after ? level : after);
                _resolve_sequence(sequence, length, codepoints, sos, eos, types, levels, working, initial, brackets);
            }
            for (uint32_t index = 0; index < count; index++)
            {
                if (_is_removed(classes[index]))
                {
                    levels[index] = BIDI_REMOVED;
                }
            }
            *paragraph_level_out = paragraph_level;
            return true;
        }

        // ---- a line: L1, L2 --------------------------------------------------------------------------------

        uint32_t _bidi_line(const _bidi_class_t *classes, const uint8_t *levels, uint32_t begin, uint32_t end, uint8_t paragraph_level, uint8_t *line_levels, uint32_t *order)
        {
            uint32_t count = end - begin;
            for (uint32_t index = 0; index < count; index++)
            {
                line_levels[index] = levels[begin + index];
            }
            // L1: segment and paragraph separators, and the whitespace and isolate formatting characters before one or at
            // the line's end, back to the paragraph's level - by their original classes; what X9 removed is passed over
            bool resetting = true;
            for (uint32_t index = count; index > 0;)
            {
                index--;
                _bidi_class_t value = classes[begin + index];
                if (_is_removed(value))
                {
                    continue;
                }
                if (value == _bidi_class_t::segment_separator || value == _bidi_class_t::paragraph_separator)
                {
                    line_levels[index] = paragraph_level;
                    resetting = true;
                }
                else if (resetting && (value == _bidi_class_t::whitespace || _is_isolate_initiator(value) || value == _bidi_class_t::pop_directional_isolate))
                {
                    line_levels[index] = paragraph_level;
                }
                else
                {
                    resetting = false;
                }
            }
            // L2: from the highest level down to the lowest odd one, every run at that level or higher reversed
            uint32_t kept = 0;
            uint8_t highest = 0;
            uint8_t lowest_odd = 0xfe;
            for (uint32_t index = 0; index < count; index++)
            {
                if (line_levels[index] == BIDI_REMOVED)
                {
                    continue;
                }
                order[kept++] = begin + index;
                highest = line_levels[index] > highest ? line_levels[index] : highest;
                if (line_levels[index] & 1)
                {
                    lowest_odd = line_levels[index] < lowest_odd ? line_levels[index] : lowest_odd;
                }
            }
            for (uint32_t level = highest; level >= lowest_odd && level > 0; level--)
            {
                for (uint32_t at = 0; at < kept;)
                {
                    if (line_levels[order[at] - begin] < level)
                    {
                        at++;
                        continue;
                    }
                    uint32_t stop = at;
                    while (stop < kept && line_levels[order[stop] - begin] >= level)
                    {
                        stop++;
                    }
                    for (uint32_t low = at, high = stop - 1; low < high; low++, high--)
                    {
                        uint32_t swap = order[low];
                        order[low] = order[high];
                        order[high] = swap;
                    }
                    at = stop;
                }
            }
            return kept;
        }
    } // namespace text
} // namespace pyco
