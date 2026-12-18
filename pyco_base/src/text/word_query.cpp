// word_query.cpp - the word query (pyco_base.h, text::word_query_*): terms each held by an identifier or a line - in
// one word in order, or as a run across its words - in any order: find in files' words mode, and the letters its window
// lights.
//
// **One rule of words, for the text and the query.** A word byte is `find`'s whole-word one (ASCII letters, digits, `_`,
// every byte from 0x80); `_` parts words and is no word's; a hump begins one. The query is split by it into terms and
// the text into the words they are tested against, so what a person types and what the text holds are cut alike.
//
// **A search passes the text once.** It scans for the anchor term's key - a byte every match holds - backs up to the
// start of the identifier or line the key is in, never before where it last looked, and walks that one unit a code
// point at a time: each word tests the terms not yet held, each term a cursor into its own bytes, a term held when its
// cursor reaches its end inside one word; and each byte but `_` is fed to every such term's run, a Knuth-Morris-Pratt
// place that never goes back in the text, a term held when its whole run ends at a code point and began at one. Every
// byte scanned, passed or fed, every code point compared and every fall back is a step, and the state between steps is
// the search's own value, so a step stops anywhere its allowance runs out.

#include "internal.h"
#include <string.h>

namespace pyco
{
    namespace text
    {
        static_assert(WORD_QUERY_TERMS == 16, "word_query_parse's sentence names 16 words");
        static_assert(WORD_QUERY_TERM_BYTES == 256, "word_query_parse's sentence names 256 bytes");

        static bool _word_query_byte(uint8_t byte) { return byte >= 0x80 || (byte >= '0' && byte <= '9') || (byte >= 'A' && byte <= 'Z') || (byte >= 'a' && byte <= 'z') || byte == '_'; }
        static bool _word_query_upper(uint8_t byte) { return byte >= 'A' && byte <= 'Z'; }
        static bool _word_query_lower(uint8_t byte) { return byte >= 'a' && byte <= 'z'; }
        static bool _word_query_digit(uint8_t byte) { return byte >= '0' && byte <= '9'; }
        static uint8_t _word_query_fold(uint8_t byte) { return _word_query_upper(byte) ? (uint8_t)(byte - 'A' + 'a') : byte; }

        // The bytes of the code point at `at`: its lead's length, cut short where a continuation is missing - a byte that is
        // no UTF-8 is a code point of its own, as `decode` reads it.
        static uint32_t _word_query_point(string_t text, uint32_t at)
        {
            uint8_t lead = (uint8_t)text.data[at];
            uint32_t length = lead < 0xc0 ? 1 : (lead < 0xe0 ? 2 : (lead < 0xf0 ? 3 : 4));
            uint32_t end = at + 1;
            while (end < text.length && end < at + length && ((uint8_t)text.data[end] & 0xc0) == 0x80)
            {
                end++;
            }
            return end - at;
        }

        // **A hump begins a word at `at`** - a capital after a lowercase letter, a digit or a byte from 0x80, or the last
        // capital of a run before a lowercase letter - asked inside a word, so the byte before `at` is a word's. Never at
        // or before `floor`, where a word begins anyway.
        static bool _word_query_hump(string_t text, uint32_t at, uint32_t floor)
        {
            uint8_t here = (uint8_t)text.data[at];
            if (at <= floor || !_word_query_upper(here))
            {
                return false;
            }
            uint8_t before = (uint8_t)text.data[at - 1];
            if (_word_query_lower(before) || _word_query_digit(before) || before >= 0x80)
            {
                return true;
            }
            return _word_query_upper(before) && at + 1 < text.length && _word_query_lower((uint8_t)text.data[at + 1]);
        }

        // The term's code point at `cursor` against the text's at `at` (`length` bytes): the same bytes, ASCII letters
        // folded under `ignore_case`. Its bytes in the term through `*term_length`.
        static bool _word_query_same(const word_query_t &query, const word_term_t &term, uint32_t cursor, string_t text, uint32_t at, uint32_t length, uint32_t *term_length)
        {
            string_t bytes = {query.query.data + term.begin, term.length};
            *term_length = _word_query_point(bytes, cursor);
            if (*term_length != length)
            {
                return false;
            }
            for (uint32_t index = 0; index < length; index++)
            {
                uint8_t left = (uint8_t)bytes.data[cursor + index];
                uint8_t right = (uint8_t)text.data[at + index];
                if (query.ignore_case ? _word_query_fold(left) != _word_query_fold(right) : left != right)
                {
                    return false;
                }
            }
            return true;
        }

        // **How often a byte is met in source text**, our own estimate per ten thousand bytes, which only orders the keys:
        // a wrong guess costs speed, never a match. A capital a sixth of its letter; a byte from 0x80 rarer than any.
        static uint32_t _word_query_frequency(uint8_t byte, bool ignore_case)
        {
            static const uint16_t LETTERS[26] = {
                600, 150, 400, 350, 1000, 220, 180, 220, 650, 30, 70, 450, 250, // a to m
                600, 550, 300, 20, 650, 600, 800, 300, 100, 100, 60, 120, 15,   // n to z
            };
            static const uint16_t DIGITS[10] = {60, 50, 30, 20, 20, 15, 15, 12, 12, 12};
            if (byte >= 0x80)
            {
                return 2;
            }
            if (_word_query_digit(byte))
            {
                return DIGITS[byte - '0'];
            }
            uint8_t folded = _word_query_fold(byte);
            if (!_word_query_lower(folded))
            {
                return 2; // never a term's: `_` and what is no word byte part terms
            }
            uint32_t lower = LETTERS[folded - 'a'];
            uint32_t upper = lower / 6 ? lower / 6 : 1;
            return ignore_case ? lower + upper : (_word_query_upper(byte) ? upper : lower);
        }

        // A byte as a query compares it: ASCII letters folded under `ignore_case`.
        static uint8_t _word_query_compared(const word_query_t &query, uint8_t byte) { return query.ignore_case ? _word_query_fold(byte) : byte; }

        // **Whether a code point begins at `at`**, by the walk's own rule - a code point is its lead and the continuations
        // after it, at most its length - asked backwards: a byte that is no continuation begins one, and a continuation
        // does unless a lead at most three bytes before it, at or after `floor`, reaches over it. What keeps a run from
        // beginning or ending inside a sequence.
        static bool _word_query_starts(string_t text, uint32_t at, uint32_t floor)
        {
            if (at <= floor || at >= text.length || ((uint8_t)text.data[at] & 0xc0) != 0x80)
            {
                return true;
            }
            for (uint32_t back = 1; back <= 3 && back <= at - floor; back++)
            {
                if (((uint8_t)text.data[at - back] & 0xc0) != 0x80)
                {
                    return _word_query_point(text, at - back) <= back;
                }
            }
            return true;
        }

        bool word_query_parse(string_t query, bool ignore_case, word_query_t *out, const char **reason)
        {
            *out = {};
            out->query = query;
            out->ignore_case = ignore_case;
            const char *refused = nullptr;
            bool in_word = false;
            uint32_t at = 0;
            while (!refused && query.data && at < query.length)
            {
                uint8_t byte = (uint8_t)query.data[at];
                if (!_word_query_byte(byte) || byte == '_')
                {
                    in_word = false;
                    at++;
                    continue;
                }
                uint32_t length = _word_query_point(query, at);
                if (!in_word || _word_query_hump(query, at, 0))
                {
                    if (out->term_count == WORD_QUERY_TERMS)
                    {
                        refused = "The query has more than 16 words: this mode searches for 16 at most.";
                        break;
                    }
                    out->terms[out->term_count++] = {at, 0, 0, 0};
                    in_word = true;
                }
                word_term_t &term = out->terms[out->term_count - 1];
                term.length += length;
                if (term.length > WORD_QUERY_TERM_BYTES)
                {
                    refused = "A word in the query is longer than 256 bytes: this mode searches for words of 256 bytes at most.";
                }
                at += length;
            }
            if (!refused && out->term_count == 0)
            {
                refused = "This mode searches for words, and the query has none: no letter, digit or character past ASCII.";
            }
            if (refused)
            {
                *out = {};
                if (reason)
                {
                    *reason = refused;
                }
                return false;
            }
            // Each term's key, its rarest code point's byte, and the anchor, the rarest of them.
            uint32_t anchor_frequency = UINT32_MAX;
            for (uint32_t index = 0; index < out->term_count; index++)
            {
                word_term_t &term = out->terms[index];
                string_t bytes = {query.data + term.begin, term.length};
                uint32_t rarest = UINT32_MAX;
                for (uint32_t cursor = 0; cursor < bytes.length;)
                {
                    uint32_t length = _word_query_point(bytes, cursor);
                    uint8_t byte = (uint8_t)bytes.data[cursor + length - 1]; // past ASCII the last byte: a lead names a block
                    uint32_t frequency = _word_query_frequency(byte, ignore_case);
                    if (frequency < rarest)
                    {
                        rarest = frequency;
                        term.key = byte;
                        term.key_other = byte;
                        if (ignore_case && _word_query_lower(_word_query_fold(byte)))
                        {
                            term.key = _word_query_fold(byte);
                            term.key_other = (uint8_t)(term.key - 'a' + 'A');
                        }
                    }
                    cursor += length;
                }
                if (rarest < anchor_frequency)
                {
                    anchor_frequency = rarest;
                    out->anchor = index;
                }
                // Its run's failure table (Knuth, Morris and Pratt): for each prefix, its longest proper border, over the
                // bytes as compared - folded under ignore_case - so a run is found without going back in the text.
                uint8_t *failures = out->_failures[index];
                failures[0] = 0;
                for (uint32_t place = 1, border = 0; place < term.length; place++)
                {
                    uint8_t byte = _word_query_compared(*out, (uint8_t)bytes.data[place]);
                    while (border > 0 && _word_query_compared(*out, (uint8_t)bytes.data[border]) != byte)
                    {
                        border = failures[border - 1];
                    }
                    border += _word_query_compared(*out, (uint8_t)bytes.data[border]) == byte ? 1 : 0;
                    failures[place] = (uint8_t)border;
                }
            }
            return true;
        }

        // **A query this file can walk without reading past it**: what `word_query_parse` makes, checked whole before a
        // search steps or letters are lit, since the struct is public and a value made by hand - or over a query since
        // cut - would index past `terms` or read past the query's bytes, or fall back to a run's place past its term. A few
        // thousand compares at most, nothing beside a step's allowance.
        static bool _word_query_valid(const word_query_t &query)
        {
            if (!query.query.data || query.term_count == 0 || query.term_count > WORD_QUERY_TERMS || query.anchor >= query.term_count)
            {
                return false;
            }
            for (uint32_t index = 0; index < query.term_count; index++)
            {
                const word_term_t &term = query.terms[index];
                if (term.length == 0 || term.length > WORD_QUERY_TERM_BYTES || (uint64_t)term.begin + term.length > query.query.length)
                {
                    return false;
                }
                for (uint32_t at = 0; at < term.length; at++)
                {
                    if (query._failures[index][at] > at)
                    {
                        return false; // a border is shorter than its prefix: a run's place only ever falls back
                    }
                }
            }
            return true;
        }

        // **One byte into a term's run**: `*matched` bytes of the term end at the byte before; the byte extends them, or
        // falls back by the failure table until it does or none are left - each fall a step. True when the whole term is
        // matched: whether it is a run the caller asks (its ends at code points). A whole match is fallen back from at the
        // next byte, so runs that overlap are all seen.
        static bool _word_query_feed(const word_query_t &query, uint32_t index, uint16_t *matched, uint8_t byte, uint64_t *steps)
        {
            const word_term_t &term = query.terms[index];
            const uint8_t *bytes = (const uint8_t *)query.query.data + term.begin;
            const uint8_t *failures = query._failures[index];
            uint8_t compared = _word_query_compared(query, byte);
            uint32_t place = *matched;
            if (place == term.length)
            {
                place = failures[place - 1];
            }
            while (place > 0 && _word_query_compared(query, bytes[place]) != compared)
            {
                place = failures[place - 1];
                (*steps)++;
            }
            (*steps)++;
            place += _word_query_compared(query, bytes[place]) == compared ? 1 : 0;
            *matched = (uint16_t)place;
            return place == term.length;
        }

        // Where a scan from `from` may reach with `room` steps left: the text's end at most, never past it by a sum that
        // wraps (an allowance of UINT64_MAX is a whole search in one step).
        static uint32_t _word_query_reach(string_t text, uint32_t from, uint64_t room) { return from + (uint32_t)minimum((uint64_t)(text.length - from), room); }

        enum : uint32_t
        {
            _WORD_SEARCH_DONE = 0,
            _WORD_SEARCH_KEYS,   // each term's key, scanned for once from the begin: a text lacking one has no match
            _WORD_SEARCH_SEEK,   // between units: the anchor's key scanned for
            _WORD_SEARCH_BACK,   // from the key back to its unit's start, never before `_floor`
            _WORD_SEARCH_WALK,   // the unit a code point at a time, its words testing the terms
            _WORD_SEARCH_FINISH, // every term held: on to the end of the word, or of the identifier
            _WORD_SEARCH_SKIP,   // a line's match answered: on past its line's end
        };

        void word_search_begin(word_search_t *search, word_scope_t scope, uint32_t from)
        {
            *search = {};
            search->_scope = scope;
            search->_phase = _WORD_SEARCH_KEYS;
            search->_at = from;
            search->_floor = from;
            search->_back = from;
        }

        word_search_state_t word_search_step(const word_query_t &query, word_search_t *search, string_t text, uint64_t allowance, uint32_t *begin, uint32_t *end)
        {
            // A query not as the parse made it, or a search not as begin and the steps over this text left it (its places
            // past the text, its key past the terms): no match, never a read outside either.
            bool valid = _word_query_valid(query); // once a call: it reads every term's failure table
            bool placed = text.data && search->_at <= text.length && search->_back <= text.length && search->_floor <= text.length && search->_unit_begin <= text.length &&
                          search->_word_begin <= text.length && search->_first_word <= text.length;
            for (uint32_t index = 0; placed && valid && index < query.term_count; index++)
            {
                placed = search->_runs[index] <= query.terms[index].length && search->_cursors[index] <= query.terms[index].length;
            }
            if (!valid || !placed || search->_key_index > query.term_count)
            {
                search->_phase = _WORD_SEARCH_DONE;
            }
            uint64_t stop = allowance > UINT64_MAX - search->steps ? UINT64_MAX : search->steps + maximum(allowance, (uint64_t)1);
            uint32_t all = query.term_count == 32 ? UINT32_MAX : (1u << query.term_count) - 1;
            bool line_scope = search->_scope == word_scope_t::line;
            while (search->_phase != _WORD_SEARCH_DONE)
            {
                if (search->steps >= stop)
                {
                    return word_search_state_t::paused;
                }
                uint64_t room = stop - search->steps;
                switch (search->_phase)
                {
                case _WORD_SEARCH_KEYS:
                {
                    if (search->_key_index == query.term_count)
                    {
                        search->_phase = _WORD_SEARCH_SEEK;
                        break;
                    }
                    const word_term_t &term = query.terms[search->_key_index];
                    uint32_t from = minimum(search->_back, text.length);
                    uint32_t to = _word_query_reach(text, from, room);
                    uint32_t hit = _scan_bytes(text, from, to, term.key, term.key_other);
                    search->steps += (hit < to ? hit + 1 : to) - from;
                    if (hit < to)
                    {
                        search->_key_index++;
                        search->_back = search->_at;
                    }
                    else if (to == text.length)
                    {
                        search->_phase = _WORD_SEARCH_DONE;
                    }
                    else
                    {
                        search->_back = to;
                    }
                    break;
                }
                case _WORD_SEARCH_SEEK:
                {
                    const word_term_t &anchor = query.terms[query.anchor];
                    uint32_t from = minimum(search->_at, text.length);
                    uint32_t to = _word_query_reach(text, from, room);
                    uint32_t hit = _scan_bytes(text, from, to, anchor.key, anchor.key_other);
                    if (hit < to)
                    {
                        search->steps += hit - from + 1;
                        search->_back = hit;
                        search->_phase = _WORD_SEARCH_BACK;
                    }
                    else
                    {
                        search->steps += to - from;
                        search->_at = to;
                        search->_phase = to == text.length ? _WORD_SEARCH_DONE : _WORD_SEARCH_SEEK;
                    }
                    break;
                }
                case _WORD_SEARCH_BACK:
                {
                    bool at_start = false;
                    while (search->steps < stop)
                    {
                        uint8_t before = search->_back > search->_floor ? (uint8_t)text.data[search->_back - 1] : '\n';
                        at_start = search->_back <= search->_floor || (line_scope ? before == '\n' : !_word_query_byte(before));
                        if (at_start)
                        {
                            break;
                        }
                        search->_back--;
                        search->steps++;
                    }
                    if (at_start)
                    {
                        search->_at = search->_back;
                        search->_unit_begin = search->_back;
                        search->_held = 0;
                        search->_in_word = false;
                        search->_fed = 0;
                        memset(search->_runs, 0, sizeof(search->_runs));
                        search->_phase = _WORD_SEARCH_WALK;
                    }
                    break;
                }
                case _WORD_SEARCH_WALK:
                {
                    if (search->_at >= text.length)
                    {
                        search->_phase = _WORD_SEARCH_DONE;
                        break;
                    }
                    uint8_t byte = (uint8_t)text.data[search->_at];
                    if (!_word_query_byte(byte))
                    {
                        search->_in_word = false;
                        if (!line_scope)
                        {
                            search->_floor = search->_at; // the identifier is over: the seek scans on from here
                            search->_phase = _WORD_SEARCH_SEEK;
                            break;
                        }
                        search->_at++;
                        search->steps++;
                        search->_fed = 0; // the identifier is over: a run is inside one
                        memset(search->_runs, 0, sizeof(search->_runs));
                        if (byte == '\n')
                        {
                            search->_floor = search->_at;
                            search->_phase = _WORD_SEARCH_SEEK;
                        }
                        break;
                    }
                    if (byte == '_')
                    {
                        search->_in_word = false;
                        search->_at++;
                        search->steps++;
                        break;
                    }
                    uint32_t at = search->_at;
                    uint32_t length = _word_query_point(text, at);
                    if (!search->_in_word || _word_query_hump(text, at, search->_unit_begin))
                    {
                        search->_in_word = true;
                        search->_word_begin = at;
                        memset(search->_cursors, 0, sizeof(search->_cursors));
                    }
                    search->steps++;
                    for (uint32_t index = 0; index < query.term_count; index++)
                    {
                        if (search->_held & (1u << index))
                        {
                            continue;
                        }
                        const word_term_t &term = query.terms[index];
                        uint32_t term_length = 0;
                        search->steps++;
                        if (_word_query_same(query, term, search->_cursors[index], text, at, length, &term_length))
                        {
                            search->_cursors[index] = (uint16_t)(search->_cursors[index] + term_length);
                            if (search->_cursors[index] == term.length)
                            {
                                search->_first_word = search->_held ? minimum(search->_first_word, search->_word_begin) : search->_word_begin;
                                search->_held |= 1u << index;
                            }
                        }
                    }
                    // **The runs**: the code point's bytes into each term not yet held, the identifier's `_` never fed. A
                    // run holds where the term's last byte is its code point's last and its first byte begins one; its
                    // first word is the one its first byte is in.
                    for (uint32_t byte_index = 0; byte_index < length; byte_index++)
                    {
                        uint32_t slot = search->_fed % WORD_QUERY_TERM_BYTES;
                        search->_offsets[slot] = at + byte_index;
                        search->_word_begins[slot] = search->_word_begin;
                        search->_fed++;
                        for (uint32_t index = 0; index < query.term_count; index++)
                        {
                            if ((search->_held & (1u << index)) ||
                                !_word_query_feed(query, index, &search->_runs[index], (uint8_t)text.data[at + byte_index], &search->steps) || byte_index + 1 != length)
                            {
                                continue;
                            }
                            uint32_t first = (search->_fed - query.terms[index].length) % WORD_QUERY_TERM_BYTES;
                            uint32_t start = search->_offsets[first];
                            if (start < search->_unit_begin || start > at || !_word_query_starts(text, start, search->_unit_begin))
                            {
                                continue;
                            }
                            uint32_t word = minimum(search->_word_begins[first], start);
                            search->_first_word = search->_held ? minimum(search->_first_word, word) : word;
                            search->_held |= 1u << index;
                        }
                    }
                    search->_at = at + length;
                    if (search->_held == all)
                    {
                        search->_phase = _WORD_SEARCH_FINISH;
                    }
                    break;
                }
                case _WORD_SEARCH_FINISH:
                {
                    // On to the end of the word that held the last term (line), or of the identifier (identifier).
                    bool ended = false;
                    while (search->steps < stop)
                    {
                        uint32_t at = search->_at;
                        uint8_t byte = at < text.length ? (uint8_t)text.data[at] : 0;
                        ended = at >= text.length || !_word_query_byte(byte) || (line_scope && (byte == '_' || _word_query_hump(text, at, search->_unit_begin)));
                        if (ended)
                        {
                            break;
                        }
                        search->_at = at + _word_query_point(text, at);
                        search->steps++;
                    }
                    if (!ended)
                    {
                        break;
                    }
                    *begin = line_scope ? search->_first_word : search->_unit_begin;
                    *end = search->_at;
                    search->_held = 0;
                    search->_in_word = false;
                    if (line_scope)
                    {
                        search->_phase = _WORD_SEARCH_SKIP;
                    }
                    else
                    {
                        search->_floor = search->_at;
                        search->_phase = _WORD_SEARCH_SEEK;
                    }
                    return word_search_state_t::found;
                }
                case _WORD_SEARCH_SKIP:
                {
                    uint32_t from = minimum(search->_at, text.length);
                    uint32_t to = _word_query_reach(text, from, room);
                    const char *newline = from < to ? (const char *)memchr(text.data + from, '\n', to - from) : nullptr;
                    if (newline)
                    {
                        uint32_t after = (uint32_t)(newline - text.data) + 1;
                        search->steps += after - from;
                        search->_at = after;
                        search->_floor = after;
                        search->_phase = _WORD_SEARCH_SEEK;
                    }
                    else
                    {
                        search->steps += to - from;
                        search->_at = to;
                        search->_phase = to == text.length ? _WORD_SEARCH_DONE : _WORD_SEARCH_SKIP;
                    }
                    break;
                }
                default:
                    search->_phase = _WORD_SEARCH_DONE;
                    break;
                }
            }
            return word_search_state_t::none;
        }

        // A word of an identifier from `at`, which is no `_`: to `_`, the identifier's end or a hump.
        static uint32_t _word_query_word_end(string_t text, uint32_t at, uint32_t identifier_end)
        {
            uint32_t word_begin = at;
            at += _word_query_point(text, at);
            while (at < identifier_end && text.data[at] != '_' && !_word_query_hump(text, at, word_begin))
            {
                at += _word_query_point(text, at);
            }
            return at;
        }

        // The terms a word holds by the in-order rule, the search's walk of each term's cursor.
        static uint32_t _word_query_holding(const word_query_t &query, string_t text, uint32_t word_begin, uint32_t word_end)
        {
            uint16_t cursors[WORD_QUERY_TERMS] = {};
            uint32_t holding = 0;
            for (uint32_t point = word_begin; point < word_end;)
            {
                uint32_t length = _word_query_point(text, point);
                for (uint32_t index = 0; index < query.term_count; index++)
                {
                    uint32_t term_length = 0;
                    if (cursors[index] < query.terms[index].length && _word_query_same(query, query.terms[index], cursors[index], text, point, length, &term_length))
                    {
                        cursors[index] = (uint16_t)(cursors[index] + term_length);
                        holding |= cursors[index] == query.terms[index].length ? 1u << index : 0;
                    }
                }
                point += length;
            }
            return holding;
        }

        // A term's first run in an identifier, the search's rule: the identifier's bytes but its `_` fed through the
        // failure table, a whole match held where it ends at a code point and begins at one. Its first and last bytes'
        // offsets, or false.
        static bool _word_query_run(const word_query_t &query, uint32_t index, string_t text, uint32_t identifier_begin, uint32_t identifier_end, uint32_t *first, uint32_t *last)
        {
            uint32_t offsets[WORD_QUERY_TERM_BYTES];
            uint32_t fed = 0;
            uint16_t matched = 0;
            uint64_t steps = 0;
            uint32_t length = query.terms[index].length;
            for (uint32_t at = identifier_begin; at < identifier_end; at++)
            {
                if (text.data[at] == '_')
                {
                    continue;
                }
                offsets[fed % WORD_QUERY_TERM_BYTES] = at;
                fed++;
                if (!_word_query_feed(query, index, &matched, (uint8_t)text.data[at], &steps) || !_word_query_starts(text, at + 1, identifier_begin))
                {
                    continue;
                }
                uint32_t start = offsets[(fed - length) % WORD_QUERY_TERM_BYTES];
                if (_word_query_starts(text, start, identifier_begin))
                {
                    *first = start;
                    *last = at;
                    return true;
                }
            }
            return false;
        }

        uint32_t word_query_letters(const word_query_t &query, string_t text, match_span_t *spans, uint32_t capacity)
        {
            uint32_t count = 0;
            if (!_word_query_valid(query) || !text.data || !spans)
            {
                return 0;
            }
            uint32_t at = 0;
            while (at < text.length)
            {
                if (!_word_query_byte((uint8_t)text.data[at]))
                {
                    at++;
                    continue;
                }
                // An identifier: every byte from 0x80 is a word byte, so it never ends inside a code point.
                uint32_t identifier_begin = at;
                while (at < text.length && _word_query_byte((uint8_t)text.data[at]))
                {
                    at++;
                }
                uint32_t identifier_end = at;
                // The terms some word holds light as in that word; a term no word holds lights its first run, if it has one.
                uint32_t in_words = 0;
                for (uint32_t point = identifier_begin; point < identifier_end;)
                {
                    if (text.data[point] == '_')
                    {
                        point++;
                        continue;
                    }
                    uint32_t word_end = _word_query_word_end(text, point, identifier_end);
                    in_words |= _word_query_holding(query, text, point, word_end);
                    point = word_end;
                }
                uint32_t run_first[WORD_QUERY_TERMS] = {};
                uint32_t run_last[WORD_QUERY_TERMS] = {};
                uint32_t in_runs = 0;
                for (uint32_t index = 0; index < query.term_count; index++)
                {
                    if (!(in_words & (1u << index)) && _word_query_run(query, index, text, identifier_begin, identifier_end, &run_first[index], &run_last[index]))
                    {
                        in_runs |= 1u << index;
                    }
                }
                if (!in_words && !in_runs)
                {
                    continue;
                }
                // Lit, in the text's order: a code point a holding term's cursor moves over in its word, or one inside a run.
                for (uint32_t point = identifier_begin; point < identifier_end;)
                {
                    if (text.data[point] == '_')
                    {
                        point++; // never lit, though a run passes over it
                        continue;
                    }
                    uint32_t word_end = _word_query_word_end(text, point, identifier_end);
                    uint32_t holding = _word_query_holding(query, text, point, word_end);
                    uint16_t cursors[WORD_QUERY_TERMS] = {};
                    for (; point < word_end;)
                    {
                        uint32_t length = _word_query_point(text, point);
                        bool lit = false;
                        for (uint32_t index = 0; index < query.term_count; index++)
                        {
                            uint32_t term_length = 0;
                            if ((holding & (1u << index)) && cursors[index] < query.terms[index].length &&
                                _word_query_same(query, query.terms[index], cursors[index], text, point, length, &term_length))
                            {
                                cursors[index] = (uint16_t)(cursors[index] + term_length);
                                lit = true;
                            }
                            lit = lit || ((in_runs & (1u << index)) && point >= run_first[index] && point <= run_last[index]);
                        }
                        if (lit)
                        {
                            if (count && spans[count - 1].end == point)
                            {
                                spans[count - 1].end = point + length;
                            }
                            else if (count < capacity)
                            {
                                spans[count++] = {point, point + length};
                            }
                            else
                            {
                                return count;
                            }
                        }
                        point += length;
                    }
                }
            }
            return count;
        }
    } // namespace text
} // namespace pyco
