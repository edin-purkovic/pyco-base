// ignore.cpp - ignore rules: gitignore's pattern language as a value (pyco_base.h, filesystem).
//
// A rule takes the cheapest form that answers it exactly, chosen once when the file is parsed:
// - a last component that is a literal (`node_modules`, `.DS_Store`): a hash of the name;
// - a path that is a literal (`/build`, `docs/out`): a hash of the path below the file's directory;
// - a last component's extension (`*.o`): a hash of the extension;
// - another suffix (`*~`) or a prefix (`tmp*`) of the last component: compared in place;
// - anything else: a program of tokens run as a set of states over the path's bytes - every state at once, one
//   bit each, so a byte costs the same whatever the pattern holds and a path costs its length. Never recursive and
//   never backtracking: `*a*a*a*a...b` against a long path is as cheap as any other pattern of its size.
// The last rule that matches decides, so the hashes give their highest rule first and the rest are asked from the
// last down, stopping at the best found so far.
//
// **The rest are prefiltered**: each suffix, prefix and program has a required literal - bytes every
// path it matches holds, its longest run of single bytes - and one Aho-Corasick automaton over all of them, run once
// over the path, says which rules' literals are in it. A rule whose literal is not is skipped unrun; one with no literal
// (`*`, `[ab]`) is always asked. Skipping a rule that cannot match changes no answer - the highest rule that matches
// is the same rule - so the order, negation and the verdict are untouched, and git's oracle and a case asking every
// rule as before (`_match_unfiltered`) say so. Git has no index over its patterns (dir.c scans them last to first);
// ripgrep's globset puts Aho-Corasick in front of its prefixes and suffixes and an extension hash in front of its
// regexes - this is that, in front of every rule hashing cannot answer.
#include "internal.h"
#include <string.h>

namespace pyco
{
    namespace filesystem
    {
        enum class _ignore_strategy_t : uint8_t
        {
            never = 0,
            name_literal,
            path_literal,
            extension,
            suffix,
            prefix,
            program,
        };

        // One token of a program: the bytes it takes, and how it moves on.
        enum class _ignore_token_kind_t : uint8_t
        {
            byte = 0, // one byte of its set, then on
            star,     // any run of its set, `/` never in it: stays on a byte it takes, or passes on taking none
            globstar, // any run of bytes: as star, `/` included
            entry,    // a `**/` group's start, taking no byte: into its globstar, or past the globstar and its `/` at once
        };

        struct _ignore_token_t
        {
            _ignore_token_kind_t kind;
            uint64_t set[4];
        };

        struct _ignore_program_t
        {
            uint32_t words;       // uint64 words in a set of states: token_count + 1 bits, the last one the end
            uint32_t token_count; // the state past the last token is the match
            uint32_t class_count;
            uint8_t byte_class[256]; // bytes no token tells apart share a class
            uint64_t *class_masks;   // class_count * words: the tokens that take a byte of the class
            uint64_t *loop;          // tokens that stay on a byte they take
            uint64_t *pass_one;      // tokens that may take nothing and pass to the next
            uint64_t *pass_group;    // a `**/` group's entry: passes over its globstar and its `/`, taking nothing
        };

        struct _ignore_entry_t
        {
            _ignore_strategy_t strategy;
            string_t literal;           // name_literal, path_literal, extension (with its '.'), suffix, prefix: folded when the file is
            _ignore_program_t *program; // program
            uint32_t next_same_key;     // the next lower rule under the same hash; UINT32_MAX ends
            string_t required;          // suffix, prefix, program: bytes every path it matches holds, as matched; empty: none
        };

        // ---- the prefilter ---------------------------------------------------------

        constexpr uint32_t _IGNORE_NO_STATE = UINT32_MAX;

        // One state of the automaton: its edges (sorted by byte), the longest proper suffix of its bytes that is a state
        // (`fail`), the nearest state on that chain that ends a literal (`dictionary`), and the rules ending here.
        struct _ignore_state_t
        {
            uint32_t first_edge;
            uint32_t edge_count;
            uint32_t fail;
            uint32_t dictionary;
            uint32_t first_output;
            uint32_t output_count;
        };

        struct _ignore_edge_t
        {
            uint32_t target;
            uint8_t byte;
        };

        // **Its size is bound by its literals' bytes** (L): at most L + 1 states, L edges and an output a rule, with the
        // root's 256 transitions in a table; all in the rule file's arena.
        struct _ignore_prefilter_t
        {
            uint32_t root[256]; // the root's transitions, every byte: one not in a literal's first byte stays at the root
            _ignore_state_t *states;
            uint32_t state_count;
            _ignore_edge_t *edges;
            uint32_t *outputs;      // the `others` ordinals, grouped by the state their literal ends at
            const uint64_t *always; // `words` of bits: the `others` with no literal, asked whatever the path
            uint32_t words;
            size_t bytes; // what it holds in the arena: `_ignore_prefilter_bytes`, the case's bound
        };

        constexpr uint32_t _IGNORE_NO_RULE = UINT32_MAX;

        struct _ignore_tables_t
        {
            allocator_t arena;
            _ignore_entry_t *entries;
            map_t<uint64_t, uint32_t> names;      // name_literal: hash -> the highest rule
            map_t<uint64_t, uint32_t> paths;      // path_literal
            map_t<uint64_t, uint32_t> extensions; // extension
            uint32_t *others;                     // suffix, prefix, program: rule indexes, ascending
            uint32_t other_count;
            _ignore_prefilter_t *prefilter; // over the others' required literals; null when there are none
        };

        // ---- bytes ---------------------------------------------------------------------------

        // ASCII alone folds, as git's core.ignoreCase does: a byte past 0x7f is compared as it is, folded file or not.
        static uint8_t _fold(uint8_t byte) { return byte >= 'A' && byte <= 'Z' ? (uint8_t)(byte + ('a' - 'A')) : byte; }

        // A path's byte as a rule compares it: the one transform a program's run and the prefilter's automaton share,
        // so the literals the automaton looks for - taken from the programs' own byte sets - are found exactly where the
        // programs would take them.
        static uint8_t _as_matched(uint8_t byte, bool fold) { return fold ? _fold(byte) : byte; }

        static bool _bytes_equal(const char *first, const char *second, uint32_t length, bool fold)
        {
            if (!fold)
            {
                return memcmp(first, second, length) == 0;
            }
            for (uint32_t index = 0; index < length; index++)
            {
                if (_fold((uint8_t)first[index]) != _fold((uint8_t)second[index]))
                {
                    return false;
                }
            }
            return true;
        }

        static uint64_t _hash(const char *data, uint32_t length, bool fold)
        {
            uint64_t hash = 0xcbf29ce484222325ull;
            for (uint32_t index = 0; index < length; index++)
            {
                hash ^= fold ? _fold((uint8_t)data[index]) : (uint8_t)data[index];
                hash *= 0x100000001b3ull;
            }
            return hash;
        }

        static void _set_add(uint64_t *set, uint8_t byte) { set[byte >> 6] |= 1ull << (byte & 63); }
        static bool _set_has(const uint64_t *set, uint8_t byte) { return (set[byte >> 6] >> (byte & 63)) & 1; }

        // ---- character classes ------------------------------------------------------------------

        static bool _is_upper(uint8_t byte) { return byte >= 'A' && byte <= 'Z'; }
        static bool _is_lower(uint8_t byte) { return byte >= 'a' && byte <= 'z'; }
        static bool _is_digit(uint8_t byte) { return byte >= '0' && byte <= '9'; }
        static bool _is_alpha(uint8_t byte) { return _is_upper(byte) || _is_lower(byte); }

        // A POSIX class by its name, ASCII only - git's own ctype, whatever the locale. False for a name git does
        // not know, which makes the whole rule one that never matches.
        static bool _class_by_name(const char *name, uint32_t length, bool fold, uint64_t *set)
        {
            struct class_t
            {
                const char *name;
                uint32_t number;
            };
            static const class_t CLASSES[] = {{"alnum", 0}, {"alpha", 1}, {"blank", 2}, {"cntrl", 3}, {"digit", 4}, {"graph", 5}, {"lower", 6}, {"print", 7}, {"punct", 8}, {"space", 9}, {"upper", 10}, {"xdigit", 11}};
            uint32_t number = UINT32_MAX;
            for (uint32_t class_index = 0; class_index < PYCO_COUNT_OF(CLASSES); class_index++)
            {
                if (strlen(CLASSES[class_index].name) == length && memcmp(CLASSES[class_index].name, name, length) == 0)
                {
                    number = CLASSES[class_index].number;
                }
            }
            if (number == UINT32_MAX)
            {
                return false;
            }
            for (uint32_t value = 0; value < 256; value++)
            {
                uint8_t byte = (uint8_t)value;
                bool graph = byte > 0x20 && byte < 0x7f;
                bool member = false;
                switch (number)
                {
                case 0:
                    member = _is_alpha(byte) || _is_digit(byte);
                    break;
                case 1:
                    member = _is_alpha(byte);
                    break;
                case 2:
                    member = byte == ' ' || byte == '\t';
                    break;
                case 3:
                    member = byte < 0x20 || byte == 0x7f;
                    break;
                case 4:
                    member = _is_digit(byte);
                    break;
                case 5:
                    member = graph;
                    break;
                case 6:
                    member = _is_lower(byte);
                    break;
                case 7:
                    member = graph || byte == ' ';
                    break;
                case 8:
                    member = graph && !_is_alpha(byte) && !_is_digit(byte);
                    break;
                case 9:
                    member = byte == ' ' || byte == '\t' || byte == '\n' || byte == '\r';
                    break;
                case 10:
                    member = _is_upper(byte) || (fold && _is_lower(byte));
                    break;
                case 11:
                    member = _is_digit(byte) || (byte >= 'a' && byte <= 'f') || (byte >= 'A' && byte <= 'F');
                    break;
                }
                if (member)
                {
                    _set_add(set, byte);
                }
            }
            return true;
        }

        // `[...]` from just past its '[': the set of bytes it takes (asked with a byte folded first when the file
        // folds), or false where git's wildmatch gives up on the whole rule - no closing ']', or an unknown class.
        // The end is where the parse stopped, on the ']'.
        static bool _parse_class(const char *pattern, uint32_t length, uint32_t *position, bool fold, uint64_t *set)
        {
            uint32_t at = *position;
            bool negated = false;
            if (at < length && (pattern[at] == '!' || pattern[at] == '^'))
            {
                negated = true;
                at++;
            }
            uint64_t members[4] = {};
            uint32_t previous = 0; // the byte before a '-', or 0 where a '-' cannot open a range
            bool first = true;
            for (;;)
            {
                if (at >= length)
                {
                    return false;
                }
                uint8_t byte = (uint8_t)pattern[at];
                if (byte == ']' && !first)
                {
                    break;
                }
                first = false;
                if (byte == '\\')
                {
                    at++;
                    if (at >= length)
                    {
                        return false;
                    }
                    byte = (uint8_t)pattern[at];
                    _set_add(members, byte);
                    previous = byte;
                }
                else if (byte == '-' && previous && at + 1 < length && pattern[at + 1] != ']')
                {
                    at++;
                    uint8_t last = (uint8_t)pattern[at];
                    if (last == '\\')
                    {
                        at++;
                        if (at >= length)
                        {
                            return false;
                        }
                        last = (uint8_t)pattern[at];
                    }
                    for (uint32_t value = previous; value <= last; value++)
                    {
                        _set_add(members, (uint8_t)value);
                    }
                    // A folded byte asked of a range: an upper-case range takes the lower-case bytes too.
                    if (fold)
                    {
                        for (uint32_t value = 'a'; value <= 'z'; value++)
                        {
                            uint32_t upper = value - ('a' - 'A');
                            if (upper >= previous && upper <= last)
                            {
                                _set_add(members, (uint8_t)value);
                            }
                        }
                    }
                    previous = 0;
                }
                else if (byte == '[' && at + 1 < length && pattern[at + 1] == ':')
                {
                    uint32_t name_start = at + 2;
                    uint32_t close = name_start;
                    while (close < length && pattern[close] != ']')
                    {
                        close++;
                    }
                    if (close >= length)
                    {
                        return false;
                    }
                    if (close < name_start + 1 || pattern[close - 1] != ':')
                    {
                        // No ":]": the '[' is a byte of the set like any other.
                        _set_add(members, '[');
                        previous = '[';
                    }
                    else
                    {
                        if (!_class_by_name(pattern + name_start, close - 1 - name_start, fold, members))
                        {
                            return false;
                        }
                        at = close;
                        previous = 0;
                    }
                }
                else
                {
                    _set_add(members, byte);
                    previous = byte;
                }
                at++;
            }
            *position = at;
            for (uint32_t value = 0; value < 256; value++)
            {
                uint8_t byte = (uint8_t)value;
                if (_set_has(members, byte) != negated && byte != '/')
                {
                    _set_add(set, byte);
                }
            }
            return true;
        }

        // ---- the program --------------------------------------------------------------------

        // What a pattern's tokens came to.
        enum class _tokenized_t : uint8_t
        {
            made = 0, // its tokens, `*count` of them
            never,    // a pattern git never matches - or one taking more bytes than any path holds (MAXIMUM_PATH)
        };

        // **A pattern's tokens are at most _IGNORE_MOST_TOKENS**: the tokens that take a byte stop at MAXIMUM_PATH (more
        // cannot match a path the walk holds), a star run is one token beside another, and a `**/` group's entry goes
        // with its '/', which takes a byte - so at most three a byte taken, and one more.
        constexpr uint32_t _IGNORE_MOST_TOKENS = 3 * MAXIMUM_PATH + 1;

        // A token kept: into `tokens` - room for _IGNORE_MOST_TOKENS reserved before the first, so never refused - or
        // counted alone where there is no list. -> false for a token that would take a byte past MAXIMUM_PATH, not kept.
        static bool _token_add(list_t<_ignore_token_t> *tokens, uint32_t *count, uint32_t *taking, const _ignore_token_t &token)
        {
            if (token.kind == _ignore_token_kind_t::byte)
            {
                if (*taking >= MAXIMUM_PATH)
                {
                    return false;
                }
                (*taking)++;
            }
            (*count)++;
            if (tokens)
            {
                list_push(tokens, token);
            }
            return true;
        }

        // The tokens of a pattern into `tokens` (null: counted alone), `*count` of them - or `never` for one git never
        // matches, or one taking more bytes than MAXIMUM_PATH. `pathname`: '/' is a separator that '*',
        // '?' and a class never take, and `**` as a whole component crosses it.
        static _tokenized_t _tokens(const char *pattern, uint32_t length, bool fold, list_t<_ignore_token_t> *tokens, uint32_t *count)
        {
            *count = 0;
            uint32_t taking = 0; // tokens that take a byte
            for (uint32_t at = 0; at < length; at++)
            {
                uint8_t byte = (uint8_t)pattern[at];
                _ignore_token_t token = {};
                if (byte == '*')
                {
                    uint32_t run_start = at;
                    while (at + 1 < length && pattern[at + 1] == '*')
                    {
                        at++;
                    }
                    uint32_t run_length = at - run_start + 1;
                    uint32_t after = at + 1;
                    bool slash_after = after < length && (pattern[after] == '/' || (pattern[after] == '\\' && after + 1 < length && pattern[after + 1] == '/'));
                    bool whole_component = run_length >= 2 && (run_start == 0 || pattern[run_start - 1] == '/') && (after == length || slash_after);
                    if (whole_component)
                    {
                        token.kind = _ignore_token_kind_t::globstar;
                        memset(token.set, 0xff, sizeof(token.set));
                        // `**/`: any run of whole components, none included. The group is passed over only from its
                        // entry: a globstar that has taken a byte must reach its '/'. Only a '/' as it is opens a
                        // group: before an escaped one (`**\/`) the globstar is all there is, and the '/' after it
                        // must be in the path - git's wildmatch passes over none of it there.
                        if (slash_after && pattern[after] == '/')
                        {
                            _ignore_token_t entry = {};
                            entry.kind = _ignore_token_kind_t::entry;
                            _ignore_token_t slash = {};
                            slash.kind = _ignore_token_kind_t::byte;
                            _set_add(slash.set, '/');
                            if (!_token_add(tokens, count, &taking, entry) || !_token_add(tokens, count, &taking, token) || !_token_add(tokens, count, &taking, slash))
                            {
                                return _tokenized_t::never; // a byte more to take than any path holds
                            }
                            at = after;
                            continue;
                        }
                    }
                    else
                    {
                        token.kind = _ignore_token_kind_t::star;
                        memset(token.set, 0xff, sizeof(token.set));
                        token.set['/' >> 6] &= ~(1ull << ('/' & 63));
                    }
                    if (!_token_add(tokens, count, &taking, token))
                    {
                        return _tokenized_t::never;
                    }
                    continue;
                }
                token.kind = _ignore_token_kind_t::byte;
                if (byte == '?')
                {
                    memset(token.set, 0xff, sizeof(token.set));
                    token.set['/' >> 6] &= ~(1ull << ('/' & 63));
                }
                else if (byte == '[')
                {
                    at++;
                    if (!_parse_class(pattern, length, &at, fold, token.set))
                    {
                        return _tokenized_t::never;
                    }
                }
                else
                {
                    // An escaped byte is not folded, as in git's wildmatch, which folds a pattern's byte before it
                    // sees that the byte is a '\': under core.ignoreCase `\A` matches nothing at all - every byte of
                    // the path it is compared with has been folded, and none is an upper-case letter any more.
                    bool escaped = byte == '\\';
                    if (escaped)
                    {
                        at++;
                        if (at >= length)
                        {
                            return _tokenized_t::never; // a trailing lone '\'
                        }
                        byte = (uint8_t)pattern[at];
                    }
                    _set_add(token.set, fold && !escaped ? _fold(byte) : byte);
                }
                if (!_token_add(tokens, count, &taking, token))
                {
                    return _tokenized_t::never; // a byte more to take than any path holds
                }
            }
            return _tokenized_t::made;
        }

        static void _words_or_shifted(uint64_t *target, const uint64_t *source, uint32_t words, uint32_t shift)
        {
            for (uint32_t word = words; word > 0;)
            {
                word--;
                uint64_t value = source[word] << shift;
                if (word > 0)
                {
                    value |= source[word - 1] >> (64 - shift);
                }
                target[word] |= value;
            }
        }

        static _ignore_program_t *_compile(allocator_t *arena, const list_t<_ignore_token_t> *tokens)
        {
            _ignore_program_t *program = (_ignore_program_t *)allocate(arena, sizeof(_ignore_program_t));
            if (!program)
            {
                return nullptr;
            }
            *program = {};
            program->token_count = tokens->length;
            program->words = (tokens->length + 1 + 63) / 64;
            uint32_t words = program->words;
            program->loop = (uint64_t *)allocate(arena, sizeof(uint64_t) * words * 3);
            if (!program->loop)
            {
                return nullptr;
            }
            memset(program->loop, 0, sizeof(uint64_t) * words * 3);
            program->pass_one = program->loop + words;
            program->pass_group = program->loop + words * 2;
            for (uint32_t token_index = 0; token_index < tokens->length; token_index++)
            {
                const _ignore_token_t *token = &tokens->data[token_index];
                uint64_t bit = 1ull << (token_index & 63);
                if (token->kind == _ignore_token_kind_t::star || token->kind == _ignore_token_kind_t::globstar)
                {
                    program->loop[token_index >> 6] |= bit;
                }
                if (token->kind != _ignore_token_kind_t::byte)
                {
                    program->pass_one[token_index >> 6] |= bit;
                }
                if (token->kind == _ignore_token_kind_t::entry)
                {
                    program->pass_group[token_index >> 6] |= bit;
                }
            }
            // The bytes' classes: two bytes no token tells apart are one class, so a program holds a mask per class
            // and not per byte. Found by comparing each byte's row with the classes so far - **the work in scratch**, a
            // row for every byte, and only the classes' rows kept in the arena: the 256 rows a program
            // once kept were most of what a rule held.
            size_t rows_bytes = sizeof(uint64_t) * words * 256;
            uint64_t *rows = (uint64_t *)allocate(allocator_temporary(), rows_bytes);
            if (!rows)
            {
                return nullptr;
            }
            uint32_t class_count = 0;
            for (uint32_t value = 0; value < 256; value++)
            {
                uint64_t *row = rows + (size_t)class_count * words;
                memset(row, 0, sizeof(uint64_t) * words);
                for (uint32_t token_index = 0; token_index < tokens->length; token_index++)
                {
                    if (_set_has(tokens->data[token_index].set, (uint8_t)value))
                    {
                        row[token_index >> 6] |= 1ull << (token_index & 63);
                    }
                }
                uint32_t found = class_count;
                for (uint32_t class_index = 0; class_index < class_count; class_index++)
                {
                    if (memcmp(rows + (size_t)class_index * words, row, sizeof(uint64_t) * words) == 0)
                    {
                        found = class_index;
                        break;
                    }
                }
                if (found == class_count)
                {
                    class_count++;
                }
                program->byte_class[value] = (uint8_t)found;
            }
            program->class_count = class_count;
            program->class_masks = (uint64_t *)allocate(arena, sizeof(uint64_t) * words * class_count);
            if (program->class_masks)
            {
                memcpy(program->class_masks, rows, sizeof(uint64_t) * words * class_count);
            }
            free(allocator_temporary(), rows, rows_bytes);
            return program->class_masks ? program : nullptr;
        }

        // Every state a state set reaches taking nothing: past a token that may take nothing, and past a `**/` group
        // from its entry.
        static void _close(const _ignore_program_t *program, uint64_t *states, uint64_t *scratch)
        {
            uint32_t words = program->words;
            for (;;)
            {
                memset(scratch, 0, sizeof(uint64_t) * words);
                bool grew = false;
                for (uint32_t word = 0; word < words; word++)
                {
                    scratch[word] = states[word] & program->pass_one[word];
                }
                uint64_t *passing = scratch + words;
                memset(passing, 0, sizeof(uint64_t) * words);
                _words_or_shifted(passing, scratch, words, 1);
                for (uint32_t word = 0; word < words; word++)
                {
                    scratch[word] = states[word] & program->pass_group[word];
                }
                _words_or_shifted(passing, scratch, words, 3);
                for (uint32_t word = 0; word < words; word++)
                {
                    if (passing[word] & ~states[word])
                    {
                        states[word] |= passing[word];
                        grew = true;
                    }
                }
                if (!grew)
                {
                    return;
                }
            }
        }

        // Whether the program takes all of `text`. `refused` where a long program's state sets were refused their room:
        // no answer at all - the caller's match is then `refused`, never "no match".
        static bool _run(const _ignore_program_t *program, const char *text, uint32_t length, bool fold, bool *refused)
        {
            uint32_t words = program->words;
            uint64_t inline_states[16 * 4]; // a program of up to 1023 tokens on the stack; a longer one in the thread's temporary arena
            uint64_t *states = inline_states;
            if (words > 16)
            {
                states = (uint64_t *)allocate(allocator_temporary(), sizeof(uint64_t) * words * 4);
                if (!states)
                {
                    *refused = true;
                    return false;
                }
            }
            uint64_t *next = states + words;
            uint64_t *scratch = states + words * 2; // two sets: _close's
            memset(states, 0, sizeof(uint64_t) * words);
            states[0] = 1;
            _close(program, states, scratch);
            for (uint32_t at = 0; at < length; at++)
            {
                uint8_t byte = (uint8_t)text[at];
                const uint64_t *takes = program->class_masks + (size_t)program->byte_class[_as_matched(byte, fold)] * words;
                memset(next, 0, sizeof(uint64_t) * words);
                bool alive = false;
                for (uint32_t word = 0; word < words; word++)
                {
                    uint64_t taken = states[word] & takes[word];
                    next[word] |= taken & program->loop[word];
                    states[word] = taken & ~program->loop[word]; // reused: the states that move on
                }
                _words_or_shifted(next, states, words, 1);
                _close(program, next, scratch);
                for (uint32_t word = 0; word < words; word++)
                {
                    states[word] = next[word];
                    alive |= next[word] != 0;
                }
                if (!alive)
                {
                    return false;
                }
            }
            uint32_t end = program->token_count;
            return (states[end >> 6] >> (end & 63)) & 1;
        }

        // ---- the prefilter ----------------------------------------------------------

        // The state after `byte` from `state`: its edge, or the first of its fail chain's, or the root's table.
        static uint32_t _prefilter_step(const _ignore_prefilter_t *prefilter, uint32_t state, uint8_t byte)
        {
            for (;;)
            {
                if (state == 0)
                {
                    return prefilter->root[byte];
                }
                const _ignore_state_t *at = &prefilter->states[state];
                for (uint32_t edge = 0; edge < at->edge_count; edge++)
                {
                    const _ignore_edge_t *candidate = &prefilter->edges[at->first_edge + edge];
                    if (candidate->byte == byte)
                    {
                        return candidate->target;
                    }
                }
                state = at->fail;
            }
        }

        static int _compare_keys(const void *first, const void *second)
        {
            uint64_t a = *(const uint64_t *)first;
            uint64_t b = *(const uint64_t *)second;
            return a < b ? -1 : (a > b ? 1 : 0);
        }

        static void *_prefilter_allocate(_ignore_tables_t *tables, _ignore_prefilter_t *prefilter, size_t size, size_t alignment)
        {
            prefilter->bytes += size;
            return allocate(&tables->arena, size ? size : 1, alignment);
        }

        // The automaton over the others' required literals, in the rule file's arena; its trie is built in the
        // thread's temporary arena first. False only for an allocation that failed.
        static bool _prefilter_build(_ignore_tables_t *tables)
        {
            uint32_t count = tables->other_count;
            if (count == 0)
            {
                return true;
            }
            _ignore_prefilter_t *prefilter = (_ignore_prefilter_t *)allocate(&tables->arena, sizeof(_ignore_prefilter_t), alignof(_ignore_prefilter_t));
            if (!prefilter)
            {
                return false;
            }
            *prefilter = {};
            prefilter->bytes = sizeof(_ignore_prefilter_t);
            prefilter->words = (count + 63) / 64;
            uint64_t *always = (uint64_t *)_prefilter_allocate(tables, prefilter, sizeof(uint64_t) * prefilter->words, alignof(uint64_t));
            if (!always)
            {
                return false;
            }
            memset(always, 0, sizeof(uint64_t) * prefilter->words);
            // The trie: an edge by its state and byte, and each literal's end by its state and the rule's ordinal.
            map_t<uint64_t, uint32_t> trie = {};
            map_init(&trie, allocator_temporary(), 64);
            list_t<uint64_t> edge_keys = {};
            list_t<uint64_t> ends = {};
            list_init(&edge_keys, allocator_temporary());
            list_init(&ends, allocator_temporary());
            if (!list_reserve(&ends, count)) // one end a literal at most: had before the first
            {
                return false;
            }
            uint32_t state_count = 1;
            for (uint32_t ordinal = 0; ordinal < count; ordinal++)
            {
                string_t literal = tables->entries[tables->others[ordinal]].required;
                if (literal.length == 0)
                {
                    always[ordinal >> 6] |= 1ull << (ordinal & 63);
                    continue;
                }
                uint32_t state = 0;
                for (uint32_t at = 0; at < literal.length; at++)
                {
                    uint64_t key = ((uint64_t)state << 8) | (uint8_t)literal.data[at];
                    const uint32_t *next = map_get(&trie, key);
                    if (next)
                    {
                        state = *next;
                        continue;
                    }
                    if (!map_set(&trie, key, state_count) || !list_push(&edge_keys, key))
                    {
                        return false; // a refused room: the trie is the thread's scratch, rewound with it
                    }
                    state = state_count++;
                }
                list_push(&ends, ((uint64_t)state << 32) | ordinal); // into the room reserved above: never refused
            }
            prefilter->always = always;
            // Flat: each state's edges in a row sorted by byte, and its rules in a row.
            qsort(edge_keys.data, edge_keys.length, sizeof(uint64_t), _compare_keys);
            qsort(ends.data, ends.length, sizeof(uint64_t), _compare_keys);
            prefilter->state_count = state_count;
            prefilter->states = (_ignore_state_t *)_prefilter_allocate(tables, prefilter, sizeof(_ignore_state_t) * state_count, alignof(_ignore_state_t));
            prefilter->edges = (_ignore_edge_t *)_prefilter_allocate(tables, prefilter, sizeof(_ignore_edge_t) * edge_keys.length, alignof(_ignore_edge_t));
            prefilter->outputs = (uint32_t *)_prefilter_allocate(tables, prefilter, sizeof(uint32_t) * ends.length, alignof(uint32_t));
            if (!prefilter->states || !prefilter->edges || !prefilter->outputs)
            {
                return false;
            }
            memset(prefilter->states, 0, sizeof(_ignore_state_t) * state_count);
            for (uint32_t index = 0; index < edge_keys.length; index++)
            {
                uint64_t key = edge_keys.data[index];
                _ignore_state_t *from = &prefilter->states[key >> 8];
                if (from->edge_count == 0)
                {
                    from->first_edge = index;
                }
                from->edge_count++;
                prefilter->edges[index] = {*map_get(&trie, key), (uint8_t)(key & 0xff)};
            }
            for (uint32_t index = 0; index < ends.length; index++)
            {
                _ignore_state_t *end = &prefilter->states[ends.data[index] >> 32];
                if (end->output_count == 0)
                {
                    end->first_output = index;
                }
                end->output_count++;
                prefilter->outputs[index] = (uint32_t)(ends.data[index] & 0xffffffffu);
            }
            // The root's table, then each state's fail and dictionary links, a level at a time: a state's fail is at a
            // lower level, so it is known when the state is reached.
            const _ignore_state_t *root = &prefilter->states[0];
            for (uint32_t edge = 0; edge < root->edge_count; edge++)
            {
                prefilter->root[prefilter->edges[root->first_edge + edge].byte] = prefilter->edges[root->first_edge + edge].target;
            }
            prefilter->states[0].dictionary = _IGNORE_NO_STATE;
            uint32_t *queue = allocate_array<uint32_t>(allocator_temporary(), state_count);
            if (!queue)
            {
                return false;
            }
            uint32_t head = 0;
            uint32_t tail = 0;
            queue[tail++] = 0;
            while (head < tail)
            {
                uint32_t from = queue[head++];
                const _ignore_state_t *at = &prefilter->states[from];
                for (uint32_t edge = 0; edge < at->edge_count; edge++)
                {
                    const _ignore_edge_t *step = &prefilter->edges[at->first_edge + edge];
                    _ignore_state_t *to = &prefilter->states[step->target];
                    to->fail = from == 0 ? 0 : _prefilter_step(prefilter, at->fail, step->byte);
                    const _ignore_state_t *fail = &prefilter->states[to->fail];
                    to->dictionary = to->fail != 0 && fail->output_count ? to->fail : fail->dictionary;
                    queue[tail++] = step->target;
                }
            }
            tables->prefilter = prefilter;
            return true;
        }

        // Every other whose literal is in `text` - transformed as the programs see it - and every one with none.
        static void _prefilter_run(const _ignore_prefilter_t *prefilter, string_t text, bool fold, uint64_t *candidates)
        {
            memcpy(candidates, prefilter->always, sizeof(uint64_t) * prefilter->words);
            uint32_t state = 0;
            for (uint32_t at = 0; at < text.length; at++)
            {
                state = _prefilter_step(prefilter, state, _as_matched((uint8_t)text.data[at], fold));
                const _ignore_state_t *here = &prefilter->states[state];
                for (uint32_t ending = here->output_count ? state : here->dictionary; ending != _IGNORE_NO_STATE; ending = prefilter->states[ending].dictionary)
                {
                    const _ignore_state_t *end = &prefilter->states[ending];
                    for (uint32_t output = 0; output < end->output_count; output++)
                    {
                        uint32_t ordinal = prefilter->outputs[end->first_output + output];
                        candidates[ordinal >> 6] |= 1ull << (ordinal & 63);
                    }
                }
            }
        }

        // ---- parse ---------------------------------------------------------------------------

        static bool _has_wildcard(const char *text, uint32_t length)
        {
            for (uint32_t at = 0; at < length; at++)
            {
                if (text[at] == '*' || text[at] == '?' || text[at] == '[' || text[at] == '\\')
                {
                    return true;
                }
            }
            return false;
        }

        static string_t _copy(allocator_t *arena, const char *data, uint32_t length, bool fold)
        {
            char *copy = (char *)allocate(arena, length + 1, 1);
            if (!copy)
            {
                return {};
            }
            for (uint32_t at = 0; at < length; at++)
            {
                copy[at] = fold ? (char)_fold((uint8_t)data[at]) : data[at];
            }
            copy[length] = 0;
            return {copy, length};
        }

        // The one byte a set holds, or -1 for a set of none or of more.
        static int32_t _single_byte(const uint64_t *set)
        {
            int32_t found = -1;
            for (uint32_t word = 0; word < 4; word++)
            {
                uint64_t bits = set[word];
                while (bits)
                {
                    if (found >= 0)
                    {
                        return -1;
                    }
                    uint32_t bit = 0;
                    while (!((bits >> bit) & 1))
                    {
                        bit++;
                    }
                    found = (int32_t)(word * 64 + bit);
                    bits &= bits - 1;
                }
            }
            return found;
        }

        // A program's required literal: its longest run of bytes taken one at a time - tokens whose set is one byte, as
        // the program compares it (folded where the file is), so every path it matches holds the run. A star, a
        // globstar, `?`, a class of more than one byte, and **a `**/` group whole - its '/' among it, passed over with
        // nothing taken (`**/foo` matches `foo`) - end a run. An anchored rule's literal prefix, compared first, is a
        // run as good as any. Empty where there is none: the rule is asked whatever the path. False only for an
        // allocation that failed.
        static bool _required_literal(allocator_t *arena, const list_t<_ignore_token_t> *tokens, string_t prefix, string_t *required)
        {
            uint32_t best_start = 0;
            uint32_t best_length = 0;
            uint32_t start = 0;
            uint32_t length = 0;
            for (uint32_t index = 0; index < tokens->length; index++)
            {
                const _ignore_token_t *token = &tokens->data[index];
                if (token->kind == _ignore_token_kind_t::entry)
                {
                    index += 2; // its globstar and its '/', taken by none of a path that passes over the group
                    length = 0;
                    continue;
                }
                if (token->kind != _ignore_token_kind_t::byte || _single_byte(token->set) < 0)
                {
                    length = 0;
                    continue;
                }
                if (length == 0)
                {
                    start = index;
                }
                length++;
                if (length >= best_length)
                {
                    best_length = length;
                    best_start = start;
                }
            }
            if (prefix.length >= best_length)
            {
                *required = prefix; // the arena's copy already, as matched
                return true;
            }
            char *copy = (char *)allocate(arena, best_length + 1, 1);
            if (!copy)
            {
                return false;
            }
            for (uint32_t index = 0; index < best_length; index++)
            {
                copy[index] = (char)_single_byte(tokens->data[best_start + index].set);
            }
            copy[best_length] = 0;
            *required = {copy, best_length};
            return true;
        }

        // False where the map's room was refused: a rule left out of its chain would never be asked.
        static bool _chain(map_t<uint64_t, uint32_t> *map, _ignore_entry_t *entries, uint32_t rule_index, uint64_t key)
        {
            uint32_t *highest = map_get(map, key);
            entries[rule_index].next_same_key = highest ? *highest : _IGNORE_NO_RULE;
            return map_set(map, key, rule_index) != nullptr;
        }

        // **What a rule line is, before any room is asked**: its `!`, its trailing `/`, whether it is anchored, the pattern
        // left, and the strategy that answers it - for a program, the anchored literal before its first wildcard. Read
        // alike by the count of a file's programs and by the rule's making.
        struct _rule_shape_t
        {
            bool negated;
            bool directory_only;
            bool anchored;
            const char *pattern;
            uint32_t pattern_length;
            _ignore_strategy_t strategy; // program: its tokens still to be made, and it may yet be `never`
            uint32_t prefix_length;      // program: an anchored rule's literal bytes before its first wildcard
        };

        static _rule_shape_t _rule_shape(const char *line, uint32_t length)
        {
            _rule_shape_t shape = {};
            shape.pattern = line;
            shape.pattern_length = length;
            if (shape.pattern_length && shape.pattern[0] == '!')
            {
                shape.negated = true;
                shape.pattern++;
                shape.pattern_length--;
            }
            if (shape.pattern_length && shape.pattern[shape.pattern_length - 1] == '/')
            {
                shape.directory_only = true;
                shape.pattern_length--;
            }
            shape.anchored = memchr(shape.pattern, '/', shape.pattern_length) != nullptr;
            if (shape.anchored && shape.pattern[0] == '/')
            {
                shape.pattern++;
                shape.pattern_length--;
            }
            const char *pattern = shape.pattern;
            uint32_t pattern_length = shape.pattern_length;
            if (pattern_length == 0)
            {
                shape.strategy = _ignore_strategy_t::never;
            }
            else if (!_has_wildcard(pattern, pattern_length))
            {
                shape.strategy = shape.anchored ? _ignore_strategy_t::path_literal : _ignore_strategy_t::name_literal;
            }
            else if (!shape.anchored && pattern[0] == '*' && pattern_length > 1 && !_has_wildcard(pattern + 1, pattern_length - 1))
            {
                bool extension = pattern[1] == '.' && pattern_length > 2 && !memchr(pattern + 2, '.', pattern_length - 2);
                shape.strategy = extension ? _ignore_strategy_t::extension : _ignore_strategy_t::suffix;
            }
            else if (!shape.anchored && pattern[pattern_length - 1] == '*' && pattern_length > 1 && !_has_wildcard(pattern, pattern_length - 1))
            {
                shape.strategy = _ignore_strategy_t::prefix;
            }
            else
            {
                // An anchored rule's bytes up to its first wildcard are a literal the path must start with, and the
                // program is the rest alone - as git compares that prefix first and hands wildmatch what is left. It
                // is not only quicker: the rest begins a pattern of its own, so a `**` right after the prefix is a
                // whole component there (` **/` takes the directory ` `), which it would not be in the whole.
                shape.strategy = _ignore_strategy_t::program;
                if (shape.anchored)
                {
                    while (shape.prefix_length < pattern_length && !_has_wildcard(pattern + shape.prefix_length, 1))
                    {
                        shape.prefix_length++;
                    }
                }
            }
            return shape;
        }

        // One rule from its line: what git keeps of it and how it is asked. False only for an allocation that failed.
        // `repeated`: a later line of the file is the same rule - kept as a line, its text and number, and
        // nothing else had: no literal, no program, no chain.
        static bool _add_rule(ignore_rules_t *rules, list_t<ignore_rule_t> *parsed, list_t<_ignore_entry_t> *entries, list_t<_ignore_token_t> *tokens, const char *line, uint32_t length, uint32_t line_number,
                              bool repeated)
        {
            _ignore_tables_t *tables = rules->_tables;
            allocator_t *arena = &tables->arena;
            bool fold = rules->case_insensitive;
            ignore_rule_t rule = {};
            rule.text = _copy(arena, line, length, false);
            rule.line = line_number;
            if (length && !rule.text.data)
            {
                return false;
            }
            _rule_shape_t shape = _rule_shape(line, length);
            rule.negated = shape.negated;
            rule.directory_only = shape.directory_only;
            rule.anchored = shape.anchored;
            rule.repeated = repeated;
            const char *pattern = shape.pattern;
            uint32_t pattern_length = shape.pattern_length;
            _ignore_entry_t entry = {};
            entry.next_same_key = _IGNORE_NO_RULE;
            entry.strategy = repeated ? _ignore_strategy_t::never : shape.strategy;
            switch (entry.strategy)
            {
            case _ignore_strategy_t::never:
                break;
            case _ignore_strategy_t::name_literal:
            case _ignore_strategy_t::path_literal:
                entry.literal = _copy(arena, pattern, pattern_length, fold);
                if (!entry.literal.data)
                {
                    return false; // a literal's room refused: never an empty literal, which names nothing
                }
                break;
            case _ignore_strategy_t::extension:
            case _ignore_strategy_t::suffix:
                entry.literal = _copy(arena, pattern + 1, pattern_length - 1, fold);
                if (!entry.literal.data)
                {
                    return false;
                }
                entry.required = entry.literal;
                break;
            case _ignore_strategy_t::prefix:
                entry.literal = _copy(arena, pattern, pattern_length - 1, fold);
                if (!entry.literal.data)
                {
                    return false;
                }
                entry.required = entry.literal;
                break;
            case _ignore_strategy_t::program:
            {
                uint32_t prefix_length = shape.prefix_length;
                entry.literal = _copy(arena, pattern, prefix_length, fold);
                list_clear(tokens);
                // A pattern's tokens are at most its bytes - each takes one byte at least, `**/`'s three three - and at
                // most _IGNORE_MOST_TOKENS, so their room is had before the first, and `_tokens`'
                // never stays what it says: git never matches it, or no path is long enough.
                uint32_t room = minimum(pattern_length - prefix_length, _IGNORE_MOST_TOKENS);
                if (!entry.literal.data || !list_reserve(tokens, room))
                {
                    return false;
                }
                uint32_t count = 0;
                if (_tokens(pattern + prefix_length, pattern_length - prefix_length, fold, tokens, &count) == _tokenized_t::made)
                {
                    entry.program = _compile(arena, tokens);
                    if (!entry.program)
                    {
                        return false;
                    }
                    if (!_required_literal(arena, tokens, entry.literal, &entry.required))
                    {
                        return false;
                    }
                }
                else
                {
                    entry.strategy = _ignore_strategy_t::never;
                }
                break;
            }
            }
            rule.never_matches = !repeated && entry.strategy == _ignore_strategy_t::never;
            if (!list_push(parsed, rule))
            {
                return false;
            }
            if (!list_push(entries, entry))
            {
                parsed->length--; // the two lists stay one rule a line
                return false;
            }
            return true;
        }

        void free(ignore_rules_t *rules)
        {
            if (rules->_arena.backing)
            {
                arena_free(&rules->_arena);
            }
            *rules = {};
        }

        // **The next rule line of a file**, from `*at`: its bytes as git reads them - the '\r' before its newline, a NUL
        // and what follows it, and its trailing spaces (unless the last is escaped) gone - and its 1-based number among
        // all the file's lines. Blank lines and comments are passed over. -> false at the file's end.
        static bool _next_rule_line(const char *text, size_t length, size_t *at, uint32_t *line_number, const char **rule_line, uint32_t *kept_length)
        {
            while (*at < length)
            {
                (*line_number)++;
                const char *line = text + *at;
                const char *newline = (const char *)memchr(line, '\n', length - *at);
                size_t line_length = newline ? (size_t)(newline - line) : length - *at;
                *at += line_length + (newline ? 1 : 0);
                if (line_length == 0 || line[0] == '#')
                {
                    continue;
                }
                // The last line too, newline or none: git ends a file that has none with one before it reads it.
                if (line[line_length - 1] == '\r')
                {
                    line_length--;
                }
                // A NUL ends the line where git reads it, as a C string.
                const char *nul = (const char *)memchr(line, 0, line_length);
                if (nul)
                {
                    line_length = (size_t)(nul - line);
                }
                // Trailing spaces go, unless the last of them is escaped: a '\' takes the byte after it with it, and
                // a trailing lone '\' leaves the line as it is.
                size_t kept = line_length;
                size_t space_start = SIZE_MAX;
                for (size_t index = 0; index < line_length; index++)
                {
                    if (line[index] == ' ')
                    {
                        if (space_start == SIZE_MAX)
                        {
                            space_start = index;
                        }
                        continue;
                    }
                    if (line[index] == '\\')
                    {
                        index++;
                        if (index >= line_length)
                        {
                            space_start = SIZE_MAX;
                            break;
                        }
                    }
                    space_start = SIZE_MAX;
                }
                if (space_start != SIZE_MAX)
                {
                    kept = space_start;
                }
                *rule_line = line;
                *kept_length = (uint32_t)kept; // a file is less than IGNORE_MAXIMUM_BYTES
                return true;
            }
            return false;
        }

        // A rule line's place in the file, kept between the passes.
        struct _rule_span_t
        {
            uint32_t offset; // from the file's start: a file is less than IGNORE_MAXIMUM_BYTES
            uint32_t length;
            uint32_t line;
            bool repeated; // a later line is the same rule
        };

        // **The file's rules not followed**: no rules, said once at warn - never through set_error, it is no
        // failure - and the walk goes on under the parents' rules.
        static void _not_followed(ignore_rules_t *rules, const char *past)
        {
            rules->too_large = true;
            log_warn("filesystem::parse(%.*s): %s: its rules are not followed - git follows them, so a walk may list what git ignores", (int)rules->source.length, rules->source.data, past);
        }

        bool parse(allocator_t *allocator, const void *bytes, size_t length, string_t directory, string_t source, ignore_rules_t *rules, const ignore_options_t &options)
        {
            free(rules);
            arena_init(&rules->_arena, allocator, 16 * 1024);
            rules->case_insensitive = options.case_insensitive;
            _ignore_tables_t *tables = (_ignore_tables_t *)arena_allocate(&rules->_arena, sizeof(_ignore_tables_t));
            if (!tables)
            {
                set_error("filesystem::parse(%.*s): the room for its rules was refused", (int)source.length, source.data);
                free(rules);
                return false;
            }
            *tables = {};
            tables->arena = arena_allocator(&rules->_arena);
            rules->_tables = tables;
            rules->directory = _copy(&tables->arena, directory.data, directory.length, false);
            rules->source = _copy(&tables->arena, source.data, source.length, false);
            if (!rules->directory.data || !rules->source.data)
            {
                // never a directory of "" in place of the file's own: its rules would apply from the root
                set_error("filesystem::parse(%.*s): the room for its rules was refused", (int)source.length, source.data);
                free(rules);
                return false;
            }
            if (length >= IGNORE_MAXIMUM_BYTES)
            {
                rules->too_large = true;
                return true;
            }
            const char *text = (const char *)bytes;
            size_t start = length >= 3 && memcmp(text, "\xef\xbb\xbf", 3) == 0 ? 3 : 0;

            // 1. **The rule lines counted, nothing asked**: a file past IGNORE_MAXIMUM_RULES costs one scan.
            size_t at = start;
            uint32_t line_number = 0;
            const char *line = nullptr;
            uint32_t kept = 0;
            uint64_t lines_counted = 0;
            while (_next_rule_line(text, length, &at, &line_number, &line, &kept))
            {
                lines_counted++;
            }
            if (lines_counted > IGNORE_MAXIMUM_RULES)
            {
                char past[160];
                snprintf(past, sizeof(past), "%llu rules, past IGNORE_MAXIMUM_RULES (%u)", (unsigned long long)lines_counted, IGNORE_MAXIMUM_RULES);
                _not_followed(rules, past);
                return true;
            }

            // 2. **Identical lines merged, and the programs counted**, in scratch: a line the same as a later one is
            //    `repeated` and costs nothing more, so the program bounds count rules, never copies of one.
            uint32_t rule_count = (uint32_t)lines_counted;
            _rule_span_t *spans = allocate_array<_rule_span_t>(allocator_temporary(), rule_count ? rule_count : 1);
            map_t<uint64_t, uint32_t> last = {};
            map_init(&last, allocator_temporary());
            if (!spans || !map_reserve(&last, rule_count))
            {
                set_error("filesystem::parse(%.*s): the room for its rules was refused", (int)source.length, source.data);
                map_free(&last);
                free(rules);
                return false;
            }
            at = start;
            line_number = 0;
            uint32_t filled = 0; // the spans this pass wrote: what the passes after it read, whatever pass 1 counted
            for (uint32_t rule_index = 0; rule_index < rule_count && _next_rule_line(text, length, &at, &line_number, &line, &kept); rule_index++)
            {
                filled = rule_index + 1;
                spans[rule_index] = {(uint32_t)(line - text), kept, line_number, false};
                uint64_t key = _hash(line, kept, false);
                uint32_t *earlier = map_get(&last, key);
                if (earlier && spans[*earlier].length == kept && memcmp(text + spans[*earlier].offset, line, kept) == 0)
                {
                    spans[*earlier].repeated = true; // a hash met by another text is left as it is: a rule had twice, no answer moved
                }
                map_set(&last, key, rule_index); // into the room reserved above: never refused
            }
            map_free(&last);
            uint32_t programs = 0;
            uint64_t program_tokens = 0;
            for (uint32_t rule_index = 0; rule_index < filled; rule_index++)
            {
                if (spans[rule_index].repeated)
                {
                    continue;
                }
                _rule_shape_t shape = _rule_shape(text + spans[rule_index].offset, spans[rule_index].length);
                uint32_t tokens_counted = 0;
                if (shape.strategy == _ignore_strategy_t::program &&
                    _tokens(shape.pattern + shape.prefix_length, shape.pattern_length - shape.prefix_length, rules->case_insensitive, nullptr, &tokens_counted) == _tokenized_t::made)
                {
                    programs++;
                    program_tokens += tokens_counted;
                }
            }
            // **The chain's bound**: what the rule files a path asks above this one hold, and this one's own.
            // **A file is judged by what it adds**: one that adds no program and no token costs a path's match nothing,
            // so it is never refused for the chain above it, whatever that holds - a chain whose own start is past the
            // bound refuses only the files that would add to it.
            uint64_t chain_programs = (uint64_t)options.programs_above + programs;
            uint64_t chain_tokens = (uint64_t)options.program_tokens_above + program_tokens;
            bool adds = programs > 0 || program_tokens > 0;
            if (adds && (chain_programs > IGNORE_MAXIMUM_PROGRAMS || chain_tokens > IGNORE_MAXIMUM_PROGRAM_TOKENS))
            {
                char past[240];
                if (chain_programs > IGNORE_MAXIMUM_PROGRAMS)
                {
                    snprintf(past, sizeof(past), "the rule files above it and its own hold %llu program rules (%u its own), past IGNORE_MAXIMUM_PROGRAMS (%u)", (unsigned long long)chain_programs, programs,
                             IGNORE_MAXIMUM_PROGRAMS);
                }
                else
                {
                    snprintf(past, sizeof(past), "the rule files above it and its own hold %llu program tokens (%llu its own), past IGNORE_MAXIMUM_PROGRAM_TOKENS (%u)", (unsigned long long)chain_tokens,
                             (unsigned long long)program_tokens, IGNORE_MAXIMUM_PROGRAM_TOKENS);
                }
                pyco::free(allocator_temporary(), spans, sizeof(_rule_span_t) * (rule_count ? rule_count : 1));
                _not_followed(rules, past);
                return true;
            }

            // 3. The rules made.
            list_t<ignore_rule_t> parsed = {};
            list_t<_ignore_entry_t> entries = {};
            list_t<_ignore_token_t> tokens = {};
            list_init(&parsed, allocator_temporary());
            list_init(&entries, allocator_temporary());
            list_init(&tokens, allocator_temporary());
            for (uint32_t rule_index = 0; rule_index < filled; rule_index++)
            {
                const _rule_span_t &span = spans[rule_index];
                if (!_add_rule(rules, &parsed, &entries, &tokens, text + span.offset, span.length, span.line, span.repeated))
                {
                    set_error("filesystem::parse(%.*s): the room for its rules was refused", (int)source.length, source.data);
                    free(rules);
                    return false;
                }
            }
            pyco::free(allocator_temporary(), spans, sizeof(_rule_span_t) * (rule_count ? rule_count : 1));
            rules->programs = programs;
            rules->program_tokens = (uint32_t)program_tokens; // within IGNORE_MAXIMUM_PROGRAM_TOKENS, asked above
            uint32_t count = parsed.length;
            rules->rules = (ignore_rule_t *)arena_allocate(&rules->_arena, sizeof(ignore_rule_t) * (count ? count : 1));
            tables->entries = (_ignore_entry_t *)arena_allocate(&rules->_arena, sizeof(_ignore_entry_t) * (count ? count : 1));
            tables->others = (uint32_t *)arena_allocate(&rules->_arena, sizeof(uint32_t) * (count ? count : 1));
            if (!rules->rules || !tables->entries || !tables->others)
            {
                set_error("filesystem::parse(%.*s): the room for its rules was refused", (int)source.length, source.data);
                free(rules);
                return false;
            }
            memcpy(rules->rules, parsed.data, sizeof(ignore_rule_t) * count);
            memcpy(tables->entries, entries.data, sizeof(_ignore_entry_t) * count);
            rules->rule_count = count;
            map_init(&tables->names, &tables->arena);
            map_init(&tables->paths, &tables->arena);
            map_init(&tables->extensions, &tables->arena);
            bool chained = true;
            for (uint32_t rule_index = 0; rule_index < count && chained; rule_index++)
            {
                _ignore_entry_t *entry = &tables->entries[rule_index];
                switch (entry->strategy)
                {
                case _ignore_strategy_t::never:
                    break;
                case _ignore_strategy_t::name_literal:
                    chained = _chain(&tables->names, tables->entries, rule_index, _hash(entry->literal.data, entry->literal.length, false));
                    break;
                case _ignore_strategy_t::path_literal:
                    chained = _chain(&tables->paths, tables->entries, rule_index, _hash(entry->literal.data, entry->literal.length, false));
                    break;
                case _ignore_strategy_t::extension:
                    chained = _chain(&tables->extensions, tables->entries, rule_index, _hash(entry->literal.data, entry->literal.length, false));
                    break;
                case _ignore_strategy_t::suffix:
                case _ignore_strategy_t::prefix:
                case _ignore_strategy_t::program:
                    tables->others[tables->other_count++] = rule_index;
                    break;
                }
            }
            if (!chained || !_prefilter_build(tables))
            {
                set_error("filesystem::parse(%.*s): the room for its rules was refused", (int)source.length, source.data);
                free(rules);
                return false;
            }
            return true;
        }

        // ---- match ---------------------------------------------------------------------------

        static uint32_t _highest_in_chain(const ignore_rules_t *rules, const map_t<uint64_t, uint32_t> *map, string_t key, bool is_directory)
        {
            const _ignore_tables_t *tables = rules->_tables;
            const uint32_t *highest = map_get(map, _hash(key.data, key.length, rules->case_insensitive));
            for (uint32_t rule_index = highest ? *highest : _IGNORE_NO_RULE; rule_index != _IGNORE_NO_RULE; rule_index = tables->entries[rule_index].next_same_key)
            {
                const _ignore_entry_t *entry = &tables->entries[rule_index];
                if (rules->rules[rule_index].directory_only && !is_directory)
                {
                    continue;
                }
                if (entry->literal.length == key.length && _bytes_equal(entry->literal.data, key.data, key.length, rules->case_insensitive))
                {
                    return rule_index;
                }
            }
            return _IGNORE_NO_RULE;
        }

        static bool _other_matches(const ignore_rules_t *rules, uint32_t rule_index, string_t relative, string_t name, bool *refused)
        {
            const _ignore_entry_t *entry = &rules->_tables->entries[rule_index];
            bool fold = rules->case_insensitive;
            switch (entry->strategy)
            {
            case _ignore_strategy_t::suffix:
                return name.length >= entry->literal.length && _bytes_equal(name.data + name.length - entry->literal.length, entry->literal.data, entry->literal.length, fold);
            case _ignore_strategy_t::prefix:
                return name.length >= entry->literal.length && _bytes_equal(name.data, entry->literal.data, entry->literal.length, fold);
            case _ignore_strategy_t::program:
            {
                if (!rules->rules[rule_index].anchored)
                {
                    return _run(entry->program, name.data, name.length, fold, refused);
                }
                uint32_t prefix = entry->literal.length;
                if (relative.length < prefix || !_bytes_equal(relative.data, entry->literal.data, prefix, fold))
                {
                    return false;
                }
                return _run(entry->program, relative.data + prefix, relative.length - prefix, fold, refused);
            }
            default:
                return false;
            }
        }

        // The path below the rule file's directory: false for a path not under it.
        static bool _relative(const ignore_rules_t *rules, string_t path, string_t *relative)
        {
            *relative = path;
            if (rules->directory.length)
            {
                uint32_t length = rules->directory.length;
                if (path.length <= length || path.data[length] != '/' || !_bytes_equal(path.data, rules->directory.data, length, rules->case_insensitive))
                {
                    return false;
                }
                *relative = {path.data + length + 1, path.length - length - 1};
            }
            return true;
        }

        // `asked`, where given, counts the rules the hashes cannot answer that were run: what the prefilter spares, in the
        // one path every answer takes.
        static ignore_match_t _match_rules(const ignore_rules_t *rules, string_t path, bool is_directory, bool prefiltered, uint32_t *asked = nullptr)
        {
            if (!rules || !rules->_tables || rules->rule_count == 0)
            {
                return {};
            }
            string_t relative = {};
            if (!_relative(rules, path, &relative))
            {
                return {};
            }
            string_t name = relative;
            for (uint32_t at = relative.length; at > 0;)
            {
                at--;
                if (relative.data[at] == '/')
                {
                    name = {relative.data + at + 1, relative.length - at - 1};
                    break;
                }
            }
            const _ignore_tables_t *tables = rules->_tables;
            uint32_t best = _highest_in_chain(rules, &tables->names, name, is_directory);
            uint32_t found = _highest_in_chain(rules, &tables->paths, relative, is_directory);
            if (found != _IGNORE_NO_RULE && (best == _IGNORE_NO_RULE || found > best))
            {
                best = found;
            }
            for (uint32_t at = name.length; at > 0;)
            {
                at--;
                if (name.data[at] == '.')
                {
                    found = _highest_in_chain(rules, &tables->extensions, {name.data + at, name.length - at}, is_directory);
                    if (found != _IGNORE_NO_RULE && (best == _IGNORE_NO_RULE || found > best))
                    {
                        best = found;
                    }
                    break;
                }
            }
            // The rules the hashes cannot answer, from the highest down to the best found. Prefiltered, only those whose
            // literal is in the path or that have none - and no pass at all when none of them is above the best.
            uint64_t inline_candidates[16];
            const uint64_t *candidates = nullptr;
            const _ignore_prefilter_t *prefilter = tables->prefilter;
            if (prefiltered && prefilter && (best == _IGNORE_NO_RULE || tables->others[tables->other_count - 1] > best))
            {
                uint64_t *bits = prefilter->words <= PYCO_COUNT_OF(inline_candidates) ? inline_candidates : allocate_array<uint64_t>(allocator_temporary(), prefilter->words);
                if (bits) // refused, the prefilter is passed over: every rule asked, the same answer, only slower
                {
                    _prefilter_run(prefilter, relative, rules->case_insensitive, bits);
                    candidates = bits;
                }
            }
            for (uint32_t other = tables->other_count; other > 0;)
            {
                other--;
                uint32_t rule_index = tables->others[other];
                if (best != _IGNORE_NO_RULE && rule_index < best)
                {
                    break;
                }
                if (candidates && !((candidates[other >> 6] >> (other & 63)) & 1))
                {
                    continue; // its literal is not in the path: it cannot match
                }
                if (rules->rules[rule_index].directory_only && !is_directory)
                {
                    continue;
                }
                if (asked)
                {
                    (*asked)++;
                }
                bool refused = false;
                if (_other_matches(rules, rule_index, relative, name, &refused))
                {
                    best = rule_index;
                    break;
                }
                if (refused)
                {
                    set_error("filesystem::match(%.*s): the room to run a rule of %.*s was refused", (int)path.length, path.data, (int)rules->source.length, rules->source.data);
                    ignore_match_t unanswered = {};
                    unanswered.refused = true;
                    return unanswered;
                }
            }
            if (best == _IGNORE_NO_RULE)
            {
                return {};
            }
            return {rules->rules[best].negated ? ignore_verdict_t::included : ignore_verdict_t::ignored, rules, best};
        }

        ignore_match_t match(const ignore_rules_t *rules, string_t path, bool is_directory) { return _match_rules(rules, path, is_directory, true); }

        ignore_match_t _match_unfiltered(const ignore_rules_t *rules, string_t path, bool is_directory) { return _match_rules(rules, path, is_directory, false); }

        size_t _ignore_prefilter_bytes(const ignore_rules_t *rules) { return rules && rules->_tables && rules->_tables->prefilter ? rules->_tables->prefilter->bytes : 0; }

        uint32_t _ignore_rules_asked(const ignore_rules_t *rules, string_t path, bool is_directory, bool prefiltered)
        {
            uint32_t asked = 0;
            _match_rules(rules, path, is_directory, prefiltered, &asked);
            return asked;
        }

        static ignore_match_t _match_level(const ignore_rules_t *const *files, uint32_t count, string_t path, bool is_directory)
        {
            for (uint32_t file_index = 0; file_index < count; file_index++)
            {
                ignore_match_t found = match(files[file_index], path, is_directory);
                if (found.verdict != ignore_verdict_t::none || found.refused)
                {
                    return found; // a refused question is the answer of the whole: no file below it is asked in its place
                }
            }
            return {};
        }

        ignore_match_t match(const ignore_rules_t *const *files, uint32_t count, string_t path, bool is_directory)
        {
            for (uint32_t at = 0; at < path.length; at++)
            {
                if (path.data[at] == '/')
                {
                    ignore_match_t parent = _match_level(files, count, {path.data, at}, true);
                    if (parent.verdict == ignore_verdict_t::ignored || parent.refused)
                    {
                        return parent;
                    }
                }
            }
            return _match_level(files, count, path, is_directory);
        }
    } // namespace filesystem
} // namespace pyco
