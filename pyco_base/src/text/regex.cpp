// regex.cpp - regular expressions: a pattern parsed to a tree, the tree compiled to a Pike VM's program,
// and the VM that runs it in time linear in the text whatever the pattern.
//
// The pattern is a stranger's - a person types it into find in files, over text they do not own either - so every
// bound it can reach is checked here, at the compile, and refused in words: its bytes, the program's size once every
// counted repeat is expanded, a repeat's count, the nesting of its groups. What compiles runs in memory reserved for its
// program and in steps linear in the text: there is no backtracking for a pattern to blow up.
//
// A byte that is not UTF-8 is read as `decode` reads it - alone, as U+FFFD - in the pattern and in the text alike: one
// rule, so a pattern holding such a byte matches such a byte, and `.` and a negated class take it.

#include "internal.h"
#include <stdarg.h> // va_list
#include <stdio.h>  // vsnprintf
#include <stdlib.h> // qsort
#include <string.h> // memcpy, memset

namespace pyco
{
    namespace text
    {
        // ---- the program ----------------------------------------------------------------------------------------

        enum class _regex_op_t : uint32_t
        {
            match = 0,
            codepoint, // a: the code point; b: 1 where it is compared by its fold
            any,       // a: 1 where it takes a line feed too
            class_set, // a: the class
            split,     // a: the thread that is preferred, b: the other
            jump,      // a: where
            save,      // a: the slot
            assertion, // a: the _regex_assertion_t
        };

        enum class _regex_assertion_t : uint32_t
        {
            line_start = 0,
            line_end,
            text_start,
            text_end,
            word_boundary,
            not_word_boundary,
            whole_word_start, // no word character before: plain find's whole-word rule
            whole_word_end,   // ... nor after
        };

        struct _regex_instruction_t
        {
            _regex_op_t op;
            uint32_t a, b;
        };

        struct _regex_class_t
        {
            uint32_t first_range, range_count; // pairs in the regex's ranges
            uint32_t categories;               // general categories it holds, a bit each
            bool word, not_word;               // \w and \W inside it: `is_word_character`'s rule
            bool negated;
            bool fold; // compared by the code point, its simple fold, and that fold's uppercase
        };

        static uint32_t _regex_simple_fold(uint32_t codepoint); // the VM's, below: a literal's fold is taken once, at the compile
        struct _regex_instruction_t;
        static bool _regex_takes(const regex_t &regex, const _regex_instruction_t &instruction, uint32_t codepoint); // the VM's: what the compile asks of a line feed

        // ---- the tree the parser builds -------------------------------------------------------------------------

        enum class _regex_node_kind_t : uint32_t
        {
            empty = 0,
            literal,
            any,
            class_set,
            assertion,
            group,
            concat,
            alternate,
            repeat,
        };

        // Children are linked by index: `first` and `next`, 0 for none, node 0 being a sentinel no node points to.
        struct _regex_node_t
        {
            _regex_node_kind_t kind;
            uint32_t value; // literal: the code point; class_set: the class; assertion: the kind; group: the capture, 0 = none
            uint32_t first, next;
            uint32_t minimum, maximum; // repeat; REGEX_UNBOUNDED for none
            uint32_t size;             // the instructions it emits, counted once as it is made, at most past the bound
            bool greedy;
            bool fold;    // literal
            bool dot_all; // any
        };

        constexpr uint32_t REGEX_UNBOUNDED = UINT32_MAX;
        constexpr uint32_t REGEX_NAME_BYTES = 32;
        constexpr uint32_t REGEX_ALL_CATEGORIES = (1u << ((uint32_t)general_category_t::private_use + 1)) - 1;

        struct _regex_parser_t
        {
            string_t pattern;
            uint32_t at;
            uint32_t flags; // the flags in force here: the compile's, changed by (?i) and the like
            uint32_t groups;
            list_t<_regex_node_t> nodes;
            list_t<uint32_t> ranges; // pairs
            list_t<_regex_class_t> classes;
            list_t<char> names;       // each named group's "name\0"
            list_t<uint32_t> name_of; // per group, in order: its offset in `names`, UINT32_MAX for none
            regex_error_t *error;
            bool failed;
        };

        // A sentence for a person, which an app draws as it is: the pattern's bytes it echoes made safe in place - a control
        // character, and a byte that is not UTF-8 (one a cut at the message's end leaves among them), become '?'.
        static void _regex_clean(char *message)
        {
            string_t text = string(message);
            uint32_t at = 0;
            while (at < text.length)
            {
                uint32_t codepoint = 0;
                uint32_t next = decode(text, at, &codepoint);
                bool broken = codepoint == 0xfffd && next - at != 3; // U+FFFD for a byte decode passed alone, not one written
                if (broken || codepoint < 0x20 || codepoint == 0x7f || (codepoint >= 0x80 && codepoint < 0xa0))
                {
                    for (uint32_t byte = at; byte < next; byte++)
                    {
                        message[byte] = '?';
                    }
                }
                at = maximum(next, at + 1);
            }
        }

        static void _regex_fail(_regex_parser_t *parser, uint32_t at, const char *format, ...) PYCO_PRINTF_LIKE(3, 4);
        static void _regex_fail(_regex_parser_t *parser, uint32_t at, const char *format, ...)
        {
            if (parser->failed)
            {
                return; // the first is what is wrong: what follows it was read from a parse already lost
            }
            parser->failed = true;
            if (parser->error)
            {
                parser->error->at = at;
                va_list arguments;
                va_start(arguments, format);
                vsnprintf(parser->error->message, sizeof(parser->error->message), format, arguments);
                va_end(arguments);
                _regex_clean(parser->error->message);
            }
        }

        static bool _regex_room(_regex_parser_t *parser, bool pushed)
        {
            if (!pushed)
            {
                set_error("regex_compile: the room to compile a pattern of %u bytes was refused", parser->pattern.length);
                _regex_fail(parser, parser->at, "the room to compile it was refused");
            }
            return pushed;
        }

        static uint32_t _regex_node(_regex_parser_t *parser, _regex_node_kind_t kind)
        {
            _regex_node_t node = {};
            node.kind = kind;
            node.size = kind == _regex_node_kind_t::empty ? 0 : 1; // a leaf's; a parent's is counted once its children are linked (_regex_sized)
            if (!_regex_room(parser, list_push(&parser->nodes, node)))
            {
                return 0;
            }
            return parser->nodes.length - 1;
        }

        // A node's instructions from its children's, kept: counted once, as the node is made, in 64 bits and stopped past
        // the bound - a counted repeat of a counted repeat is a product, which the bound refuses before anything is
        // emitted. **A repeat of what emits nothing emits nothing** (it matches the empty string either way), so every
        // copy a repeat writes emits at least one instruction and the copies are bounded by the program's size.
        static void _regex_sized(_regex_parser_t *parser, uint32_t index)
        {
            const uint64_t past = (uint64_t)REGEX_PROGRAM_INSTRUCTIONS + 1;
            _regex_node_t &node = parser->nodes.data[index];
            uint64_t size = past;
            switch (node.kind)
            {
            case _regex_node_kind_t::empty:
                size = 0;
                break;
            case _regex_node_kind_t::literal:
            case _regex_node_kind_t::any:
            case _regex_node_kind_t::class_set:
            case _regex_node_kind_t::assertion:
                size = 1;
                break;
            case _regex_node_kind_t::group:
                size = (uint64_t)parser->nodes.data[node.first].size + (node.value && node.value < REGEX_CAPTURES ? 2u : 0u);
                break;
            case _regex_node_kind_t::concat:
            case _regex_node_kind_t::alternate:
            {
                uint64_t total = 0;
                uint32_t children = 0;
                for (uint32_t child = node.first; child; child = parser->nodes.data[child].next)
                {
                    total += parser->nodes.data[child].size;
                    children++;
                }
                if (node.kind == _regex_node_kind_t::alternate && children)
                {
                    total += 2u * (uint64_t)(children - 1); // a split and a jump for every branch but the last
                }
                size = total;
                break;
            }
            case _regex_node_kind_t::repeat:
            {
                uint64_t each = parser->nodes.data[node.first].size;
                if (!each)
                {
                    size = 0;
                    break;
                }
                size = (uint64_t)node.minimum * each + (node.maximum == REGEX_UNBOUNDED ? each + 2 : (uint64_t)(node.maximum - node.minimum) * (each + 1));
                break;
            }
            }
            node.size = (uint32_t)minimum(past, size);
        }

        // The code point at the parser's place and where the next begins; 0 at the end. A byte that is not UTF-8 is
        // U+FFFD, alone.
        static uint32_t _regex_peek(const _regex_parser_t &parser, uint32_t *next)
        {
            uint32_t codepoint = 0;
            *next = decode(parser.pattern, parser.at, &codepoint);
            return codepoint;
        }

        static bool _regex_at_end(const _regex_parser_t &parser) { return parser.at >= parser.pattern.length; }

        static bool _regex_is(const _regex_parser_t &parser, uint32_t offset, char character)
        {
            return offset < parser.pattern.length && parser.pattern.data[offset] == character;
        }

        // ---- counted repeats ------------------------------------------------------------------------------------

        // `{n}`, `{n,}` or `{n,m}` at the parser's place: true with the counts and where it ends, false - nothing
        // consumed, nothing said - where the braces are not that, and the `{` is a literal (RE2's rule).
        static bool _regex_counted(const _regex_parser_t &parser, uint64_t *least, uint64_t *most, bool *unbounded, uint32_t *end)
        {
            uint32_t at = parser.at;
            if (!_regex_is(parser, at, '{'))
            {
                return false;
            }
            at++;
            uint32_t digits = 0;
            uint64_t low = 0;
            while (at < parser.pattern.length && parser.pattern.data[at] >= '0' && parser.pattern.data[at] <= '9')
            {
                low = minimum(low * 10 + (uint64_t)(parser.pattern.data[at] - '0'), (uint64_t)REGEX_REPEAT_MAXIMUM + 1); // every digit, leading zeros too; saturated past the bound
                digits++;
                at++;
            }
            if (!digits)
            {
                return false;
            }
            uint64_t high = low;
            bool open = false;
            if (_regex_is(parser, at, ','))
            {
                at++;
                uint32_t more = 0;
                uint64_t value = 0;
                while (at < parser.pattern.length && parser.pattern.data[at] >= '0' && parser.pattern.data[at] <= '9')
                {
                    value = minimum(value * 10 + (uint64_t)(parser.pattern.data[at] - '0'), (uint64_t)REGEX_REPEAT_MAXIMUM + 1);
                    more++;
                    at++;
                }
                high = value;
                open = !more; // `{n,}`: no upper bound - never a typed number, which is checked as one
            }
            if (!_regex_is(parser, at, '}'))
            {
                return false;
            }
            *least = low;
            *most = high;
            *unbounded = open;
            *end = at + 1;
            return true;
        }

        // ---- classes --------------------------------------------------------------------------------------------

        static bool _regex_push_range(_regex_parser_t *parser, uint32_t low, uint32_t high)
        {
            return _regex_room(parser, list_push(&parser->ranges, low)) && _regex_room(parser, list_push(&parser->ranges, high));
        }

        struct _regex_range_t
        {
            uint32_t low, high;
        };

        static int _regex_range_order(const void *left, const void *right)
        {
            const _regex_range_t *first = (const _regex_range_t *)left;
            const _regex_range_t *second = (const _regex_range_t *)right;
            return first->low < second->low ? -1 : first->low > second->low ? 1
                                                                            : 0;
        }

        // The ranges pushed since `first` (a pair index), sorted and merged where they touch, in place.
        static uint32_t _regex_merge_ranges(_regex_parser_t *parser, uint32_t first)
        {
            uint32_t count = parser->ranges.length / 2 - first;
            if (!count)
            {
                return 0;
            }
            _regex_range_t *ranges = (_regex_range_t *)(parser->ranges.data + (size_t)first * 2);
            qsort(ranges, count, sizeof(_regex_range_t), _regex_range_order);
            uint32_t kept = 0;
            for (uint32_t index = 1; index < count; index++)
            {
                if ((uint64_t)ranges[index].low <= (uint64_t)ranges[kept].high + 1)
                {
                    ranges[kept].high = maximum(ranges[kept].high, ranges[index].high);
                }
                else
                {
                    ranges[++kept] = ranges[index];
                }
            }
            parser->ranges.length = (first + kept + 1) * 2;
            return kept + 1;
        }

        struct _regex_category_name_t
        {
            const char *name;
            uint32_t categories;
        };

        static uint32_t _regex_bit(general_category_t category) { return 1u << (uint32_t)category; }

        // Unicode's short names for the general categories, and the one-letter groups (UTS #18's).
        static uint32_t _regex_category(string_t name, bool *known)
        {
            using category_t = general_category_t;
            const uint32_t letters = _regex_bit(category_t::uppercase_letter) | _regex_bit(category_t::lowercase_letter) | _regex_bit(category_t::titlecase_letter) |
                                     _regex_bit(category_t::modifier_letter) | _regex_bit(category_t::other_letter);
            const uint32_t marks = _regex_bit(category_t::nonspacing_mark) | _regex_bit(category_t::spacing_mark) | _regex_bit(category_t::enclosing_mark);
            const uint32_t numbers = _regex_bit(category_t::decimal_number) | _regex_bit(category_t::letter_number) | _regex_bit(category_t::other_number);
            const uint32_t punctuation = _regex_bit(category_t::connector_punctuation) | _regex_bit(category_t::dash_punctuation) | _regex_bit(category_t::open_punctuation) |
                                         _regex_bit(category_t::close_punctuation) | _regex_bit(category_t::initial_punctuation) |
                                         _regex_bit(category_t::final_punctuation) | _regex_bit(category_t::other_punctuation);
            const uint32_t symbols = _regex_bit(category_t::math_symbol) | _regex_bit(category_t::currency_symbol) | _regex_bit(category_t::modifier_symbol) |
                                     _regex_bit(category_t::other_symbol);
            const uint32_t separators = _regex_bit(category_t::space_separator) | _regex_bit(category_t::line_separator) | _regex_bit(category_t::paragraph_separator);
            const uint32_t others = _regex_bit(category_t::control) | _regex_bit(category_t::format) | _regex_bit(category_t::surrogate) | _regex_bit(category_t::private_use) |
                                    _regex_bit(category_t::unassigned);
            const _regex_category_name_t names[] = {
                {"L", letters},
                {"Lu", _regex_bit(category_t::uppercase_letter)},
                {"Ll", _regex_bit(category_t::lowercase_letter)},
                {"Lt", _regex_bit(category_t::titlecase_letter)},
                {"Lm", _regex_bit(category_t::modifier_letter)},
                {"Lo", _regex_bit(category_t::other_letter)},
                {"M", marks},
                {"Mn", _regex_bit(category_t::nonspacing_mark)},
                {"Mc", _regex_bit(category_t::spacing_mark)},
                {"Me", _regex_bit(category_t::enclosing_mark)},
                {"N", numbers},
                {"Nd", _regex_bit(category_t::decimal_number)},
                {"Nl", _regex_bit(category_t::letter_number)},
                {"No", _regex_bit(category_t::other_number)},
                {"P", punctuation},
                {"Pc", _regex_bit(category_t::connector_punctuation)},
                {"Pd", _regex_bit(category_t::dash_punctuation)},
                {"Ps", _regex_bit(category_t::open_punctuation)},
                {"Pe", _regex_bit(category_t::close_punctuation)},
                {"Pi", _regex_bit(category_t::initial_punctuation)},
                {"Pf", _regex_bit(category_t::final_punctuation)},
                {"Po", _regex_bit(category_t::other_punctuation)},
                {"S", symbols},
                {"Sm", _regex_bit(category_t::math_symbol)},
                {"Sc", _regex_bit(category_t::currency_symbol)},
                {"Sk", _regex_bit(category_t::modifier_symbol)},
                {"So", _regex_bit(category_t::other_symbol)},
                {"Z", separators},
                {"Zs", _regex_bit(category_t::space_separator)},
                {"Zl", _regex_bit(category_t::line_separator)},
                {"Zp", _regex_bit(category_t::paragraph_separator)},
                {"C", others},
                {"Cc", _regex_bit(category_t::control)},
                {"Cf", _regex_bit(category_t::format)},
                {"Cs", _regex_bit(category_t::surrogate)},
                {"Co", _regex_bit(category_t::private_use)},
                {"Cn", _regex_bit(category_t::unassigned)},
                {"Any", REGEX_ALL_CATEGORIES},
            };
            for (const _regex_category_name_t &entry : names)
            {
                if (string_equals(name, string(entry.name)))
                {
                    *known = true;
                    return entry.categories;
                }
            }
            *known = false;
            return 0;
        }

        // What an escape stands for: a code point, a set (a class's contents), or an assertion.
        enum class _regex_escape_kind_t : uint32_t
        {
            codepoint = 0,
            set,
            assertion,
        };

        struct _regex_escape_t
        {
            _regex_escape_kind_t kind;
            uint32_t codepoint;
            _regex_assertion_t assertion;
            // set: ranges pushed to the parser's list from `first_range`, and these
            uint32_t categories;
            bool word, not_word;
        };

        static uint32_t _regex_hex(uint32_t character)
        {
            if (character >= '0' && character <= '9')
            {
                return character - '0';
            }
            if (character >= 'a' && character <= 'f')
            {
                return character - 'a' + 10;
            }
            if (character >= 'A' && character <= 'F')
            {
                return character - 'A' + 10;
            }
            return 16;
        }

        // A backslash and what follows it, the parser at the backslash. `in_class`: what a class may hold - an
        // assertion is refused there.
        static bool _regex_escape(_regex_parser_t *parser, bool in_class, _regex_escape_t *out)
        {
            *out = {};
            uint32_t start = parser->at;
            parser->at++; // the backslash
            if (_regex_at_end(*parser))
            {
                _regex_fail(parser, start, "the pattern ends in a backslash");
                return false;
            }
            uint32_t next = 0;
            uint32_t character = _regex_peek(*parser, &next);
            parser->at = next;
            switch (character)
            {
            case 'd':
                out->kind = _regex_escape_kind_t::set;
                return _regex_push_range(parser, '0', '9');
            case 'D':
                out->kind = _regex_escape_kind_t::set;
                return _regex_push_range(parser, 0, '0' - 1) && _regex_push_range(parser, '9' + 1, 0x10ffff);
            case 's':
                out->kind = _regex_escape_kind_t::set;
                return _regex_push_range(parser, '\t', '\r') && _regex_push_range(parser, ' ', ' ');
            case 'S':
                out->kind = _regex_escape_kind_t::set;
                return _regex_push_range(parser, 0, '\t' - 1) && _regex_push_range(parser, '\r' + 1, ' ' - 1) && _regex_push_range(parser, ' ' + 1, 0x10ffff);
            case 'w':
                out->kind = _regex_escape_kind_t::set;
                out->word = true;
                return true;
            case 'W':
                out->kind = _regex_escape_kind_t::set;
                out->not_word = true;
                return true;
            case 'p':
            case 'P':
            {
                uint32_t name_begin = parser->at;
                uint32_t name_end = parser->at;
                if (_regex_is(*parser, parser->at, '{'))
                {
                    name_begin = parser->at + 1;
                    name_end = name_begin;
                    while (name_end < parser->pattern.length && parser->pattern.data[name_end] != '}' && name_end - name_begin <= REGEX_NAME_BYTES)
                    {
                        name_end++;
                    }
                    if (!_regex_is(*parser, name_end, '}'))
                    {
                        _regex_fail(parser, start, "\\%c{ has no closing brace", (char)character);
                        return false;
                    }
                    parser->at = name_end + 1;
                }
                else if (!_regex_at_end(*parser))
                {
                    name_end = name_begin + 1; // \pL: one letter
                    parser->at = name_end;
                }
                bool known = false;
                uint32_t categories = _regex_category({parser->pattern.data + name_begin, name_end - name_begin}, &known);
                if (!known)
                {
                    _regex_fail(parser, start, "\\%c{%.*s} is no general category pyco base knows: L, Lu, Nd, P and the like (scripts are not taken)", (char)character,
                                (int)minimum(name_end - name_begin, REGEX_NAME_BYTES), parser->pattern.data + name_begin);
                    return false;
                }
                out->kind = _regex_escape_kind_t::set;
                out->categories = character == 'p' ? categories : REGEX_ALL_CATEGORIES & ~categories;
                return true;
            }
            case 'b':
            case 'B':
            case 'A':
            case 'z':
                if (in_class)
                {
                    _regex_fail(parser, start, "\\%c is an assertion, which a class cannot hold", (char)character);
                    return false;
                }
                out->kind = _regex_escape_kind_t::assertion;
                out->assertion = character == 'b'   ? _regex_assertion_t::word_boundary
                                 : character == 'B' ? _regex_assertion_t::not_word_boundary
                                 : character == 'A' ? _regex_assertion_t::text_start
                                                    : _regex_assertion_t::text_end;
                return true;
            case 'Z':
                _regex_fail(parser, start, "\\Z is not taken: \\z is the text's end");
                return false;
            case 'k':
                _regex_fail(parser, start, "a backreference (\\k) needs backtracking, which is not taken");
                return false;
            case 'K':
            case 'G':
                _regex_fail(parser, start, "\\%c is not taken", (char)character);
                return false;
            case 'Q':
            case 'E':
                _regex_fail(parser, start, "quoting with \\Q and \\E is not taken: escape each character");
                return false;
            case 'x':
            {
                uint32_t value = 0;
                if (_regex_is(*parser, parser->at, '{'))
                {
                    uint32_t at = parser->at + 1;
                    uint32_t digits = 0;
                    while (at < parser->pattern.length && _regex_hex((uint8_t)parser->pattern.data[at]) < 16 && digits < 7)
                    {
                        value = value * 16 + _regex_hex((uint8_t)parser->pattern.data[at]);
                        digits++;
                        at++;
                    }
                    if (!digits || !_regex_is(*parser, at, '}') || value > 0x10ffff)
                    {
                        _regex_fail(parser, start, "\\x{...} takes one to six hex digits, at most 10FFFF");
                        return false;
                    }
                    parser->at = at + 1;
                }
                else
                {
                    uint32_t at = parser->at;
                    if (at + 1 >= parser->pattern.length || _regex_hex((uint8_t)parser->pattern.data[at]) >= 16 || _regex_hex((uint8_t)parser->pattern.data[at + 1]) >= 16)
                    {
                        _regex_fail(parser, start, "\\x takes two hex digits, or \\x{...}");
                        return false;
                    }
                    value = _regex_hex((uint8_t)parser->pattern.data[at]) * 16 + _regex_hex((uint8_t)parser->pattern.data[at + 1]);
                    parser->at = at + 2;
                }
                out->codepoint = value;
                return true;
            }
            case 't':
                out->codepoint = '\t';
                return true;
            case 'n':
                out->codepoint = '\n';
                return true;
            case 'r':
                out->codepoint = '\r';
                return true;
            case 'f':
                out->codepoint = '\f';
                return true;
            case 'v':
                out->codepoint = '\v';
                return true;
            case 'a':
                out->codepoint = 7;
                return true;
            case '0':
                if (!_regex_at_end(*parser) && parser->pattern.data[parser->at] >= '0' && parser->pattern.data[parser->at] <= '7')
                {
                    _regex_fail(parser, start, "octal escapes are not taken: \\x{...}");
                    return false;
                }
                out->codepoint = 0;
                return true;
            default:
                break;
            }
            if (character >= '1' && character <= '9')
            {
                _regex_fail(parser, start, "a backreference (\\%c) needs backtracking, which is not taken", (char)character);
                return false;
            }
            bool letter_or_digit = (character >= 'a' && character <= 'z') || (character >= 'A' && character <= 'Z') || (character >= '0' && character <= '9');
            if (character < 0x80 && !letter_or_digit)
            {
                out->codepoint = character; // an escaped punctuation character, a space or a control: itself
                return true;
            }
            _regex_fail(parser, start, "\\%.*s is no escape pyco base knows", (int)(next - start - 1), parser->pattern.data + start + 1);
            return false;
        }

        // A class, the parser at its `[`: a class node, or 0 having failed.
        static uint32_t _regex_class(_regex_parser_t *parser)
        {
            uint32_t start = parser->at;
            parser->at++; // [
            _regex_class_t made = {};
            made.fold = (parser->flags & REGEX_IGNORE_CASE) != 0;
            if (_regex_is(*parser, parser->at, '^'))
            {
                made.negated = true;
                parser->at++;
            }
            uint32_t first = parser->ranges.length / 2;
            bool leading = true;
            for (;;)
            {
                if (_regex_at_end(*parser))
                {
                    _regex_fail(parser, start, "a class [ is not closed");
                    return 0;
                }
                if (_regex_is(*parser, parser->at, ']') && !leading)
                {
                    parser->at++;
                    break;
                }
                leading = false;
                if (_regex_is(*parser, parser->at, '[') && _regex_is(*parser, parser->at + 1, ':'))
                {
                    uint32_t close = parser->at + 2;
                    while (close + 1 < parser->pattern.length && close - parser->at < 16 && parser->pattern.data[close] != ']')
                    {
                        close++;
                    }
                    if (_regex_is(*parser, close - 1, ':') && _regex_is(*parser, close, ']') && close > parser->at + 2)
                    {
                        _regex_fail(parser, parser->at, "POSIX classes like [:alpha:] are not taken: \\p{L}, \\d, \\s, \\w");
                        return 0;
                    }
                }
                uint32_t low = 0;
                uint32_t item = parser->at;
                if (_regex_is(*parser, parser->at, '\\'))
                {
                    _regex_escape_t escape = {};
                    if (!_regex_escape(parser, true, &escape))
                    {
                        return 0;
                    }
                    if (escape.kind == _regex_escape_kind_t::set)
                    {
                        made.categories |= escape.categories;
                        made.word = made.word || escape.word;
                        made.not_word = made.not_word || escape.not_word;
                        if (_regex_is(*parser, parser->at, '-') && !_regex_is(*parser, parser->at + 1, ']') && parser->at + 1 < parser->pattern.length)
                        {
                            _regex_fail(parser, item, "a range cannot begin at a set like \\d");
                            return 0;
                        }
                        continue;
                    }
                    low = escape.codepoint;
                }
                else
                {
                    uint32_t next = 0;
                    low = _regex_peek(*parser, &next);
                    parser->at = next;
                }
                uint32_t high = low;
                if (_regex_is(*parser, parser->at, '-') && !_regex_is(*parser, parser->at + 1, ']') && parser->at + 1 < parser->pattern.length)
                {
                    parser->at++; // -
                    if (_regex_is(*parser, parser->at, '\\'))
                    {
                        _regex_escape_t escape = {};
                        if (!_regex_escape(parser, true, &escape))
                        {
                            return 0;
                        }
                        if (escape.kind != _regex_escape_kind_t::codepoint)
                        {
                            _regex_fail(parser, item, "a range cannot end at a set like \\d");
                            return 0;
                        }
                        high = escape.codepoint;
                    }
                    else
                    {
                        uint32_t next = 0;
                        high = _regex_peek(*parser, &next);
                        parser->at = next;
                    }
                    if (high < low)
                    {
                        _regex_fail(parser, item, "a range runs backwards: %.*s", (int)minimum(parser->at - item, 16u), parser->pattern.data + item);
                        return 0;
                    }
                }
                if (!_regex_push_range(parser, low, high))
                {
                    return 0;
                }
            }
            made.first_range = first;
            made.range_count = _regex_merge_ranges(parser, first);
            if (!_regex_room(parser, list_push(&parser->classes, made)))
            {
                return 0;
            }
            uint32_t node = _regex_node(parser, _regex_node_kind_t::class_set);
            if (node)
            {
                parser->nodes.data[node].value = parser->classes.length - 1;
            }
            return node;
        }

        // A set an escape gave outside a class (\d, \w, \p{L}): a class of its own.
        static uint32_t _regex_set_node(_regex_parser_t *parser, const _regex_escape_t &escape, uint32_t first)
        {
            _regex_class_t made = {};
            made.fold = (parser->flags & REGEX_IGNORE_CASE) != 0;
            made.categories = escape.categories;
            made.word = escape.word;
            made.not_word = escape.not_word;
            made.first_range = first;
            made.range_count = _regex_merge_ranges(parser, first);
            if (!_regex_room(parser, list_push(&parser->classes, made)))
            {
                return 0;
            }
            uint32_t node = _regex_node(parser, _regex_node_kind_t::class_set);
            if (node)
            {
                parser->nodes.data[node].value = parser->classes.length - 1;
            }
            return node;
        }

        // ---- the grammar ----------------------------------------------------------------------------------------
        //
        // alternation := concat ('|' concat)*
        // concat      := repeat*
        // repeat      := atom quantifier?
        // Recursive, with the depth counted: a group past REGEX_NESTING is refused before it is entered, so no pattern
        // reaches the stack.

        static uint32_t _regex_alternation(_regex_parser_t *parser, uint32_t depth);

        static bool _regex_name_character(char character, bool first)
        {
            return (character >= 'a' && character <= 'z') || (character >= 'A' && character <= 'Z') || character == '_' || (!first && character >= '0' && character <= '9');
        }

        // A group's name, the parser past its `<`: true with the name recorded for the group about to be counted.
        static bool _regex_group_name(_regex_parser_t *parser, uint32_t start)
        {
            uint32_t begin = parser->at;
            uint32_t end = begin;
            while (end < parser->pattern.length && end - begin <= REGEX_NAME_BYTES && _regex_name_character(parser->pattern.data[end], end == begin))
            {
                end++;
            }
            if (end == begin || end - begin > REGEX_NAME_BYTES || !_regex_is(*parser, end, '>'))
            {
                _regex_fail(parser, start, "a group's name is a letter or _ and then letters, digits or _, at most %u, closed by >", REGEX_NAME_BYTES);
                return false;
            }
            string_t name = {parser->pattern.data + begin, end - begin};
            for (uint32_t group = 0; group < parser->name_of.length; group++)
            {
                uint32_t offset = parser->name_of.data[group];
                if (offset != UINT32_MAX && string_equals(string(parser->names.data + offset), name))
                {
                    _regex_fail(parser, start, "two groups are named %.*s", (int)name.length, name.data);
                    return false;
                }
            }
            uint32_t offset = parser->names.length;
            for (uint32_t index = 0; index < name.length; index++)
            {
                if (!_regex_room(parser, list_push(&parser->names, name.data[index])))
                {
                    return false;
                }
            }
            if (!_regex_room(parser, list_push(&parser->names, '\0')) || !_regex_room(parser, list_push(&parser->name_of, offset)))
            {
                return false;
            }
            parser->at = end + 1;
            return true;
        }

        // The flags of `(?ims-ims)` or `(?ims-ims:`, the parser past the `?`: the flags they give, false having failed.
        static bool _regex_flags(_regex_parser_t *parser, uint32_t start, uint32_t *flags)
        {
            uint32_t value = *flags;
            bool off = false;
            bool any = false;
            while (!_regex_at_end(*parser))
            {
                char character = parser->pattern.data[parser->at];
                uint32_t flag = 0;
                bool inverted = false; // `m` on is the default: lines' anchors; its flag is the text's
                if (character == 'i')
                {
                    flag = REGEX_IGNORE_CASE;
                }
                else if (character == 's')
                {
                    flag = REGEX_DOT_ALL;
                }
                else if (character == 'm')
                {
                    flag = REGEX_TEXT_ANCHORS;
                    inverted = true;
                }
                else if (character == '-' && !off)
                {
                    off = true;
                    parser->at++;
                    continue;
                }
                else if (character == ')' || character == ':')
                {
                    if (!any || (off && parser->pattern.data[parser->at - 1] == '-'))
                    {
                        break;
                    }
                    *flags = value;
                    return true;
                }
                else
                {
                    break;
                }
                bool set = off == inverted;
                value = set ? value | flag : value & ~flag;
                any = true;
                parser->at++;
            }
            _regex_fail(parser, start, "(?flags) takes i, s and m, with - before those turned off, and then ) or :");
            return false;
        }

        // A group, the parser at its `(`.
        static uint32_t _regex_group(_regex_parser_t *parser, uint32_t depth, bool *only_flags)
        {
            uint32_t start = parser->at;
            *only_flags = false;
            if (depth + 1 > REGEX_NESTING)
            {
                _regex_fail(parser, start, "groups nested past %u", REGEX_NESTING);
                return 0;
            }
            parser->at++; // (
            bool capturing = true;
            bool named = false;
            uint32_t saved = parser->flags;
            uint32_t flags = parser->flags;
            if (_regex_is(*parser, parser->at, '?'))
            {
                parser->at++;
                char kind = _regex_at_end(*parser) ? '\0' : parser->pattern.data[parser->at];
                if (kind == ':')
                {
                    capturing = false;
                    parser->at++;
                }
                else if (kind == '<' && (_regex_is(*parser, parser->at + 1, '=') || _regex_is(*parser, parser->at + 1, '!')))
                {
                    _regex_fail(parser, start, "lookbehind (?<= (?<! is not taken");
                    return 0;
                }
                else if (kind == '<' || (kind == 'P' && _regex_is(*parser, parser->at + 1, '<')))
                {
                    parser->at += kind == 'P' ? 2 : 1;
                    if (!_regex_group_name(parser, start))
                    {
                        return 0;
                    }
                    named = true;
                }
                else if (kind == '=' || kind == '!')
                {
                    _regex_fail(parser, start, "lookahead (?= (?! is not taken");
                    return 0;
                }
                else if (kind == '>')
                {
                    _regex_fail(parser, start, "atomic groups (?> are not taken");
                    return 0;
                }
                else if (kind == '#')
                {
                    _regex_fail(parser, start, "comments (?# are not taken");
                    return 0;
                }
                else if (kind == 'i' || kind == 's' || kind == 'm' || kind == '-')
                {
                    if (!_regex_flags(parser, start, &flags))
                    {
                        return 0;
                    }
                    if (parser->pattern.data[parser->at] == ')')
                    {
                        parser->at++;
                        parser->flags = flags; // for the rest of the enclosing group
                        *only_flags = true;
                        return 0;
                    }
                    parser->at++; // :
                    capturing = false;
                }
                else
                {
                    _regex_fail(parser, start, "(?%c is not taken: (?: (?<name> (?P<name> and (?flags) are", kind ? kind : '?');
                    return 0;
                }
            }
            uint32_t capture = 0;
            if (capturing)
            {
                capture = ++parser->groups;
                if (!named && !_regex_room(parser, list_push(&parser->name_of, (uint32_t)UINT32_MAX)))
                {
                    return 0;
                }
            }
            parser->flags = flags;
            uint32_t child = _regex_alternation(parser, depth + 1);
            parser->flags = saved;
            if (parser->failed)
            {
                return 0;
            }
            if (!_regex_is(*parser, parser->at, ')'))
            {
                _regex_fail(parser, start, "a group ( is not closed");
                return 0;
            }
            parser->at++;
            uint32_t node = _regex_node(parser, _regex_node_kind_t::group);
            if (node)
            {
                parser->nodes.data[node].value = capture;
                parser->nodes.data[node].first = child;
                _regex_sized(parser, node);
            }
            return node;
        }

        // An atom, or 0: having failed, or for a `(?flags)` that sets flags and matches nothing (`only_flags`).
        static uint32_t _regex_atom(_regex_parser_t *parser, uint32_t depth, bool *only_flags)
        {
            *only_flags = false;
            uint32_t start = parser->at;
            uint32_t next = 0;
            uint32_t character = _regex_peek(*parser, &next);
            switch (character)
            {
            case '(':
                return _regex_group(parser, depth, only_flags);
            case '[':
                return _regex_class(parser);
            case '.':
            {
                parser->at = next;
                uint32_t node = _regex_node(parser, _regex_node_kind_t::any);
                if (node)
                {
                    parser->nodes.data[node].dot_all = (parser->flags & REGEX_DOT_ALL) != 0;
                }
                return node;
            }
            case '^':
            case '$':
            {
                parser->at = next;
                bool text = (parser->flags & REGEX_TEXT_ANCHORS) != 0;
                uint32_t node = _regex_node(parser, _regex_node_kind_t::assertion);
                if (node)
                {
                    parser->nodes.data[node].value =
                        (uint32_t)(character == '^' ? (text ? _regex_assertion_t::text_start : _regex_assertion_t::line_start) : (text ? _regex_assertion_t::text_end : _regex_assertion_t::line_end));
                }
                return node;
            }
            case '*':
            case '+':
            case '?':
                _regex_fail(parser, start, "a quantifier %c on nothing", (char)character);
                return 0;
            case '\\':
            {
                uint32_t first = parser->ranges.length / 2;
                _regex_escape_t escape = {};
                if (!_regex_escape(parser, false, &escape))
                {
                    return 0;
                }
                if (escape.kind == _regex_escape_kind_t::set)
                {
                    return _regex_set_node(parser, escape, first);
                }
                uint32_t node = _regex_node(parser, escape.kind == _regex_escape_kind_t::assertion ? _regex_node_kind_t::assertion : _regex_node_kind_t::literal);
                if (node)
                {
                    parser->nodes.data[node].value = escape.kind == _regex_escape_kind_t::assertion ? (uint32_t)escape.assertion : escape.codepoint;
                    parser->nodes.data[node].fold = (parser->flags & REGEX_IGNORE_CASE) != 0;
                }
                return node;
            }
            default:
                break;
            }
            uint64_t low = 0, high = 0;
            bool open = false;
            uint32_t end = 0;
            if (character == '{' && _regex_counted(*parser, &low, &high, &open, &end))
            {
                _regex_fail(parser, start, "a quantifier {...} on nothing");
                return 0;
            }
            parser->at = next;
            uint32_t node = _regex_node(parser, _regex_node_kind_t::literal);
            if (node)
            {
                parser->nodes.data[node].value = character;
                parser->nodes.data[node].fold = (parser->flags & REGEX_IGNORE_CASE) != 0;
            }
            return node;
        }

        static uint32_t _regex_repeat(_regex_parser_t *parser, uint32_t depth, bool *only_flags)
        {
            uint32_t atom = _regex_atom(parser, depth, only_flags);
            if (parser->failed)
            {
                return 0;
            }
            bool repeated = false;
            while (!_regex_at_end(*parser))
            {
                uint32_t at = parser->at;
                char character = parser->pattern.data[at];
                uint64_t low = 0, high = 0;
                bool open = false;
                uint32_t end = at + 1;
                if (character == '*')
                {
                    open = true;
                }
                else if (character == '+')
                {
                    low = 1;
                    open = true;
                }
                else if (character == '?')
                {
                    high = 1;
                }
                else if (!(character == '{' && _regex_counted(*parser, &low, &high, &open, &end)))
                {
                    break;
                }
                if (!atom)
                {
                    _regex_fail(parser, at, "a quantifier on nothing");
                    return 0;
                }
                if (repeated)
                {
                    _regex_fail(parser, at, "a quantifier on a quantifier: group the first, (a*)*");
                    return 0;
                }
                if (low > REGEX_REPEAT_MAXIMUM || (!open && high > REGEX_REPEAT_MAXIMUM))
                {
                    _regex_fail(parser, at, "a repeat past %u", REGEX_REPEAT_MAXIMUM);
                    return 0;
                }
                if (!open && high < low)
                {
                    _regex_fail(parser, at, "a repeat {%llu,%llu} runs backwards", (unsigned long long)low, (unsigned long long)high);
                    return 0;
                }
                parser->at = end;
                bool greedy = true;
                if (_regex_is(*parser, parser->at, '?'))
                {
                    greedy = false;
                    parser->at++;
                }
                else if (_regex_is(*parser, parser->at, '+'))
                {
                    _regex_fail(parser, at, "possessive quantifiers are not taken");
                    return 0;
                }
                uint32_t node = _regex_node(parser, _regex_node_kind_t::repeat);
                if (!node)
                {
                    return 0;
                }
                _regex_node_t &made = parser->nodes.data[node];
                made.first = atom;
                made.minimum = (uint32_t)low;
                made.maximum = open ? REGEX_UNBOUNDED : (uint32_t)high; // at most REGEX_REPEAT_MAXIMUM here, never the sentinel
                made.greedy = greedy;
                _regex_sized(parser, node);
                atom = node;
                repeated = true;
            }
            return atom;
        }

        static uint32_t _regex_concat(_regex_parser_t *parser, uint32_t depth)
        {
            uint32_t first = 0;
            uint32_t last = 0;
            uint32_t count = 0;
            while (!_regex_at_end(*parser) && !_regex_is(*parser, parser->at, '|') && !_regex_is(*parser, parser->at, ')'))
            {
                bool only_flags = false;
                uint32_t node = _regex_repeat(parser, depth, &only_flags);
                if (parser->failed)
                {
                    return 0;
                }
                if (!node)
                {
                    continue; // (?i): the flags are set, and nothing matches
                }
                if (!parser->nodes.data[node].size)
                {
                    continue; // emits nothing - `(?:)`, a repeat of it - so it is no child: a concat's children each emit
                }
                if (last)
                {
                    parser->nodes.data[last].next = node;
                }
                else
                {
                    first = node;
                }
                last = node;
                count++;
            }
            if (count == 1)
            {
                return first;
            }
            uint32_t node = _regex_node(parser, count ? _regex_node_kind_t::concat : _regex_node_kind_t::empty);
            if (node)
            {
                parser->nodes.data[node].first = first;
                _regex_sized(parser, node);
            }
            return node;
        }

        static uint32_t _regex_alternation(_regex_parser_t *parser, uint32_t depth)
        {
            uint32_t first = _regex_concat(parser, depth);
            if (parser->failed || !_regex_is(*parser, parser->at, '|'))
            {
                return first;
            }
            uint32_t last = first;
            while (!parser->failed && _regex_is(*parser, parser->at, '|'))
            {
                parser->at++;
                uint32_t branch = _regex_concat(parser, depth);
                if (parser->failed)
                {
                    return 0;
                }
                parser->nodes.data[last].next = branch;
                last = branch;
            }
            uint32_t node = _regex_node(parser, _regex_node_kind_t::alternate);
            if (node)
            {
                parser->nodes.data[node].first = first;
                _regex_sized(parser, node);
            }
            return node;
        }

        // ---- the program's size, and the program --------------------------------------------------------------

        struct _regex_emitter_t
        {
            _regex_instruction_t *program;
            uint32_t count;
            uint32_t capacity;
            uint32_t visits; // nodes visited, bounded by REGEX_COMPILE_VISITS
        };

        // Within the room `_regex_size` counted: an emit past it is a fault of the count, caught in debug builds.
        static uint32_t _regex_emit(_regex_emitter_t *emitter, _regex_op_t op, uint32_t a = 0, uint32_t b = 0)
        {
            PYCO_ASSERT(emitter->count < emitter->capacity);
            if (emitter->count >= emitter->capacity)
            {
                return emitter->count; // never written past: the program is checked whole below
            }
            emitter->program[emitter->count] = {op, a, b};
            return emitter->count++;
        }

        static void _regex_patch(_regex_emitter_t *emitter, uint32_t at, uint32_t a, uint32_t b)
        {
            if (at < emitter->count)
            {
                emitter->program[at].a = a;
                emitter->program[at].b = b;
            }
        }

        static void _regex_compile_node(const _regex_parser_t &parser, _regex_emitter_t *emitter, uint32_t index)
        {
            const _regex_node_t &node = parser.nodes.data[index];
            if (!node.size || emitter->visits >= REGEX_COMPILE_VISITS)
            {
                return; // emits nothing; or past the visits, which the count below refuses
            }
            emitter->visits++;
            switch (node.kind)
            {
            case _regex_node_kind_t::empty:
                return;
            case _regex_node_kind_t::literal:
                _regex_emit(emitter, _regex_op_t::codepoint, node.fold ? _regex_simple_fold(node.value) : node.value, node.fold ? 1u : 0u); // folded once, here
                return;
            case _regex_node_kind_t::any:
                _regex_emit(emitter, _regex_op_t::any, node.dot_all ? 1u : 0u);
                return;
            case _regex_node_kind_t::class_set:
                _regex_emit(emitter, _regex_op_t::class_set, node.value);
                return;
            case _regex_node_kind_t::assertion:
                _regex_emit(emitter, _regex_op_t::assertion, node.value);
                return;
            case _regex_node_kind_t::group:
            {
                bool reported = node.value && node.value < REGEX_CAPTURES;
                if (reported)
                {
                    _regex_emit(emitter, _regex_op_t::save, 2 * node.value);
                }
                _regex_compile_node(parser, emitter, node.first);
                if (reported)
                {
                    _regex_emit(emitter, _regex_op_t::save, 2 * node.value + 1);
                }
                return;
            }
            case _regex_node_kind_t::concat:
                for (uint32_t child = node.first; child && emitter->visits < REGEX_COMPILE_VISITS; child = parser.nodes.data[child].next)
                {
                    _regex_compile_node(parser, emitter, child);
                }
                return;
            case _regex_node_kind_t::alternate:
            {
                // split L1 L2; L1: first; jump end; L2: split ...; the last branch falls through to the end.
                uint32_t pending_jump = UINT32_MAX; // a chain of jumps patched at the end: each jump's `a` holds the previous
                for (uint32_t child = node.first; child && emitter->visits < REGEX_COMPILE_VISITS; child = parser.nodes.data[child].next)
                {
                    bool last = parser.nodes.data[child].next == 0;
                    if (last)
                    {
                        _regex_compile_node(parser, emitter, child);
                        break;
                    }
                    uint32_t split = _regex_emit(emitter, _regex_op_t::split);
                    _regex_compile_node(parser, emitter, child);
                    uint32_t jump = _regex_emit(emitter, _regex_op_t::jump, pending_jump);
                    pending_jump = jump;
                    _regex_patch(emitter, split, split + 1, emitter->count);
                }
                for (uint32_t jump = pending_jump; jump != UINT32_MAX && jump < emitter->count;)
                {
                    uint32_t previous = emitter->program[jump].a;
                    emitter->program[jump].a = emitter->count;
                    jump = previous;
                }
                return;
            }
            case _regex_node_kind_t::repeat:
            {
                for (uint32_t copy = 0; copy < node.minimum && emitter->visits < REGEX_COMPILE_VISITS; copy++)
                {
                    _regex_compile_node(parser, emitter, node.first);
                }
                if (node.maximum == REGEX_UNBOUNDED)
                {
                    // loop: split body out; body: child; jump loop; out:
                    uint32_t loop = _regex_emit(emitter, _regex_op_t::split);
                    _regex_compile_node(parser, emitter, node.first);
                    _regex_emit(emitter, _regex_op_t::jump, loop);
                    uint32_t out = emitter->count;
                    _regex_patch(emitter, loop, node.greedy ? loop + 1 : out, node.greedy ? out : loop + 1);
                    return;
                }
                // optional copies, each: split body end; body: child - every split's `end` the end of all of them,
                // chained through `b` until it is known.
                uint32_t pending = UINT32_MAX;
                for (uint32_t copy = node.minimum; copy < node.maximum && emitter->visits < REGEX_COMPILE_VISITS; copy++)
                {
                    uint32_t split = _regex_emit(emitter, _regex_op_t::split, 0, pending); // `a` set below, with `b`
                    pending = split;
                    _regex_compile_node(parser, emitter, node.first);
                }
                uint32_t end = emitter->count;
                for (uint32_t split = pending; split != UINT32_MAX && split < emitter->count;)
                {
                    uint32_t previous = emitter->program[split].b;
                    emitter->program[split].a = node.greedy ? split + 1 : end;
                    emitter->program[split].b = node.greedy ? end : split + 1;
                    split = previous;
                }
                return;
            }
            }
        }

        // **Every index the VM reads, checked once here**, so the VM indexes without a check: a split's and a jump's
        // targets inside the program, a save's slot inside the captures', a class inside the classes and its ranges
        // inside the ranges, an assertion a kind there is. A program that fails is a fault of the compiler, said and
        // refused - never run.
        static bool _regex_program_valid(const regex_t &regex)
        {
            for (uint32_t index = 0; index < regex.program_size; index++)
            {
                const _regex_instruction_t &instruction = regex._program[index];
                switch (instruction.op)
                {
                case _regex_op_t::match:
                case _regex_op_t::codepoint:
                case _regex_op_t::any:
                    break;
                case _regex_op_t::class_set:
                {
                    if (instruction.a >= regex._class_count)
                    {
                        return false;
                    }
                    const _regex_class_t &made = regex._classes[instruction.a];
                    if ((uint64_t)made.first_range + made.range_count > regex._range_count)
                    {
                        return false;
                    }
                    break;
                }
                case _regex_op_t::split:
                    if (instruction.a >= regex.program_size || instruction.b >= regex.program_size)
                    {
                        return false;
                    }
                    break;
                case _regex_op_t::jump:
                    if (instruction.a >= regex.program_size)
                    {
                        return false;
                    }
                    break;
                case _regex_op_t::save:
                    if (instruction.a >= 2 * (regex.reported_groups + 1)) // the scratch's slots: 2 x the groups reported and the whole
                    {
                        return false;
                    }
                    break;
                case _regex_op_t::assertion:
                    if (instruction.a > (uint32_t)_regex_assertion_t::whole_word_end)
                    {
                        return false;
                    }
                    break;
                }
            }
            return regex.program_size && regex._program[regex.program_size - 1].op == _regex_op_t::match;
        }

        // The bytes every match begins with: the leading literals, case kept, of the pattern's first concatenation and
        // the groups that open it - at most REGEX_PREFIX_BYTES. True while the node was literal through, so the next may
        // add to it. U+FFFD stops it: a byte that is not UTF-8 reads as one, and its bytes are not U+FFFD's.
        static bool _regex_prefix(const _regex_parser_t &parser, uint32_t index, char *prefix, uint32_t *length)
        {
            const _regex_node_t &node = parser.nodes.data[index];
            switch (node.kind)
            {
            case _regex_node_kind_t::literal:
            {
                char bytes[4];
                uint32_t count = node.fold || node.value == 0xfffd ? 0 : encode(node.value, bytes);
                if (!count || *length + count > REGEX_PREFIX_BYTES)
                {
                    return false;
                }
                memcpy(prefix + *length, bytes, count);
                *length += count;
                return true;
            }
            case _regex_node_kind_t::group:
                return _regex_prefix(parser, node.first, prefix, length);
            case _regex_node_kind_t::concat:
                for (uint32_t child = node.first; child; child = parser.nodes.data[child].next)
                {
                    if (!_regex_prefix(parser, child, prefix, length))
                    {
                        return false;
                    }
                }
                return true;
            case _regex_node_kind_t::empty:
            case _regex_node_kind_t::any:
            case _regex_node_kind_t::class_set:
            case _regex_node_kind_t::assertion:
            case _regex_node_kind_t::alternate:
            case _regex_node_kind_t::repeat:
                return false;
            }
            return false;
        }

        static size_t _regex_align(size_t at, size_t alignment) { return (at + alignment - 1) & ~(alignment - 1); }

        // The program and everything it reads, in one block of the caller's allocator: freed whole by regex_free.
        static bool _regex_build(const _regex_parser_t &parser, uint32_t root, uint32_t size, allocator_t *allocator, uint32_t flags, regex_t *out, uint32_t *visits)
        {
            size_t program_at = 0;
            size_t classes_at = _regex_align(program_at + (size_t)size * sizeof(_regex_instruction_t), alignof(_regex_class_t));
            size_t ranges_at = _regex_align(classes_at + (size_t)parser.classes.length * sizeof(_regex_class_t), alignof(uint32_t));
            size_t name_of_at = ranges_at + (size_t)parser.ranges.length * sizeof(uint32_t);
            size_t names_at = name_of_at + (size_t)parser.name_of.length * sizeof(uint32_t);
            size_t bytes = names_at + parser.names.length;
            uint8_t *block = (uint8_t *)allocate(allocator, bytes, alignof(_regex_instruction_t));
            if (!block)
            {
                set_error("regex_compile: the room for a program of %u instructions (%zu bytes) was refused", size, bytes);
                return false;
            }
            regex_t made = {};
            made.allocator = allocator;
            made.flags = flags;
            made.group_count = parser.groups;
            made.reported_groups = minimum(parser.groups, REGEX_CAPTURES - 1);
            made._block = block;
            made._block_bytes = (uint32_t)bytes;
            made._program = (_regex_instruction_t *)(block + program_at);
            made._classes = (_regex_class_t *)(block + classes_at);
            made._class_count = parser.classes.length;
            made._ranges = (uint32_t *)(block + ranges_at);
            made._range_count = parser.ranges.length / 2;
            made._name_of = (uint32_t *)(block + name_of_at);
            made._names = (const char *)(block + names_at);
            _regex_prefix(parser, root, made._prefix, &made._prefix_length);
            if (parser.classes.length)
            {
                memcpy(block + classes_at, parser.classes.data, (size_t)parser.classes.length * sizeof(_regex_class_t));
            }
            if (parser.ranges.length)
            {
                memcpy(block + ranges_at, parser.ranges.data, (size_t)parser.ranges.length * sizeof(uint32_t));
            }
            if (parser.name_of.length)
            {
                memcpy(block + name_of_at, parser.name_of.data, (size_t)parser.name_of.length * sizeof(uint32_t));
            }
            if (parser.names.length)
            {
                memcpy(block + names_at, parser.names.data, parser.names.length);
            }
            _regex_emitter_t emitter = {(_regex_instruction_t *)(block + program_at), 0, size, 0};
            _regex_emit(&emitter, _regex_op_t::save, 0);
            if (flags & REGEX_WHOLE_WORD)
            {
                _regex_emit(&emitter, _regex_op_t::assertion, (uint32_t)_regex_assertion_t::whole_word_start);
            }
            _regex_compile_node(parser, &emitter, root);
            if (flags & REGEX_WHOLE_WORD)
            {
                _regex_emit(&emitter, _regex_op_t::assertion, (uint32_t)_regex_assertion_t::whole_word_end);
            }
            _regex_emit(&emitter, _regex_op_t::save, 1);
            _regex_emit(&emitter, _regex_op_t::match);
            made.program_size = emitter.count;
            made.compile_visits = emitter.visits;
            *visits = emitter.visits;
            if (emitter.visits >= REGEX_COMPILE_VISITS)
            {
                free(allocator, block, bytes);
                return false; // said by the caller, in words: the compile's work is bounded
            }
            if (emitter.count != size || !_regex_program_valid(made))
            {
                set_error("regex_compile: a program of %u instructions where %u were counted, or an index outside it: a fault of the compiler", emitter.count, size);
                free(allocator, block, bytes);
                return false;
            }
            for (uint32_t index = 0; index < made.program_size && !made.crosses_lines; index++)
            {
                made.crosses_lines = _regex_takes(made, made._program[index], '\n'); // the VM's own answer, so the two never disagree
            }
            *out = made;
            return true;
        }

        bool regex_compile(string_t pattern, uint32_t flags, allocator_t *allocator, regex_t *out, regex_error_t *error)
        {
            regex_error_t unread = {};
            regex_error_t *said = error ? error : &unread;
            *said = {};
            if (!out || !allocator)
            {
                set_error("regex_compile: nowhere to compile into, or no allocator");
                return false;
            }
            *out = {};
            if (flags & ~(REGEX_IGNORE_CASE | REGEX_WHOLE_WORD | REGEX_DOT_ALL | REGEX_TEXT_ANCHORS))
            {
                snprintf(said->message, sizeof(said->message), "flags 0x%x are no REGEX_* flag", flags & ~(REGEX_IGNORE_CASE | REGEX_WHOLE_WORD | REGEX_DOT_ALL | REGEX_TEXT_ANCHORS));
                return false;
            }
            if (pattern.length > REGEX_PATTERN_BYTES || (pattern.length && !pattern.data))
            {
                snprintf(said->message, sizeof(said->message), pattern.data ? "a pattern of %u bytes, past %u" : "a pattern of %u bytes with none to read", pattern.length, REGEX_PATTERN_BYTES);
                return false;
            }
            _regex_parser_t parser = {};
            parser.pattern = pattern.data ? pattern : string("");
            parser.flags = flags;
            parser.error = said;
            list_init(&parser.nodes, allocator, 16);
            list_init(&parser.ranges, allocator);
            list_init(&parser.classes, allocator);
            list_init(&parser.names, allocator);
            list_init(&parser.name_of, allocator);
            bool made = false;
            if (_regex_room(&parser, list_push(&parser.nodes, _regex_node_t{}))) // node 0: the sentinel no child is
            {
                uint32_t root = _regex_alternation(&parser, 0);
                if (!parser.failed && parser.at < parser.pattern.length)
                {
                    _regex_fail(&parser, parser.at, "a ) with no ( before it");
                }
                if (!parser.failed && !root)
                {
                    _regex_fail(&parser, 0, "nothing to compile"); // a node refused its room: said already
                }
                if (!parser.failed)
                {
                    uint64_t size = (uint64_t)parser.nodes.data[root].size + 3 + ((flags & REGEX_WHOLE_WORD) ? 2 : 0); // save 0, save 1, match; whole word's two
                    if (size > REGEX_PROGRAM_INSTRUCTIONS)
                    {
                        _regex_fail(&parser, 0, "past %u instructions once its repeats are written out", REGEX_PROGRAM_INSTRUCTIONS);
                    }
                    else
                    {
                        uint32_t visits = 0;
                        made = _regex_build(parser, root, (uint32_t)size, allocator, flags, out, &visits);
                        if (!made)
                        {
                            if (visits >= REGEX_COMPILE_VISITS)
                            {
                                _regex_fail(&parser, 0, "past %u steps to write its program out", REGEX_COMPILE_VISITS);
                            }
                            else
                            {
                                _regex_fail(&parser, 0, "the room for its program was refused");
                            }
                        }
                    }
                }
            }
            list_free(&parser.nodes);
            list_free(&parser.ranges);
            list_free(&parser.classes);
            list_free(&parser.names);
            list_free(&parser.name_of);
            return made;
        }

        void regex_free(regex_t *regex)
        {
            if (!regex)
            {
                return;
            }
            if (regex->_block && regex->allocator)
            {
                free(regex->allocator, regex->_block, regex->_block_bytes);
            }
            *regex = {};
        }

        // ---- the VM: Pike's, over code points ---------------------------------------------------------------------
        //
        // Every thread is a place in the program with its capture slots. A list holds each place at most once per
        // position (a sparse set), so a step visits at most the program's instructions, whatever the pattern: the time
        // is the text's code points times the program, and nothing backtracks. The lists, the slots, the closure's stack
        // and its working slots are the scratch's, made once for the program (`regex_scratch_make`): a search allocates
        // nothing.

        static uint32_t _regex_simple_fold(uint32_t codepoint)
        {
            if (codepoint < 0x80)
            {
                return codepoint >= 'A' && codepoint <= 'Z' ? codepoint - 'A' + 'a' : codepoint;
            }
            uint32_t folded[MAXIMUM_CASE_FOLD_CODEPOINTS] = {};
            return case_fold(codepoint, folded) == 1 ? folded[0] : codepoint;
        }

        static bool _regex_ranges_hold(const regex_t &regex, const _regex_class_t &made, uint32_t codepoint)
        {
            const uint32_t *ranges = regex._ranges + (size_t)made.first_range * 2; // inside the ranges: checked at the compile
            uint32_t low = 0;
            uint32_t high = made.range_count;
            while (low < high)
            {
                uint32_t middle = low + (high - low) / 2;
                if (ranges[middle * 2 + 1] < codepoint)
                {
                    low = middle + 1;
                }
                else
                {
                    high = middle;
                }
            }
            return low < made.range_count && ranges[low * 2] <= codepoint;
        }

        static bool _regex_class_holds_exactly(const regex_t &regex, const _regex_class_t &made, uint32_t codepoint)
        {
            if (_regex_ranges_hold(regex, made, codepoint))
            {
                return true;
            }
            if (made.categories && (made.categories & (1u << (uint32_t)general_category(codepoint))))
            {
                return true;
            }
            if (made.word && is_word_character(codepoint))
            {
                return true;
            }
            return made.not_word && !is_word_character(codepoint);
        }

        static bool _regex_class_holds(const regex_t &regex, const _regex_class_t &made, uint32_t codepoint)
        {
            bool held = _regex_class_holds_exactly(regex, made, codepoint);
            if (!held && made.fold)
            {
                uint32_t folded = _regex_simple_fold(codepoint);
                held = (folded != codepoint && _regex_class_holds_exactly(regex, made, folded));
                uint32_t upper = simple_uppercase(folded);
                held = held || (upper != codepoint && upper != folded && _regex_class_holds_exactly(regex, made, upper));
            }
            return held != made.negated;
        }

        // ---- reading: a string, or a piece table's chunks, a code point at a time ---------------------------------

        // REGEX_NONE (pyco_base.h) is also "no code point": before the text's start, past its end.

        struct _regex_reader_t
        {
            string_t text;          // the text, or for a buffer the chunk holding `chunk_at`
            const buffer_t *buffer; // null for a string
            buffer_cursor_t cursor; // the buffer's chunks after `text`
            uint32_t chunk_at;      // where `text` begins in the whole
            uint32_t length;        // the whole's bytes
            // The code points from `at` on, decoded ahead: `looked` of them, each with where the next begins.
            uint32_t at;
            uint32_t look[3];
            uint32_t after[3];
            uint32_t looked;
        };

        // Up to four bytes from `offset`, the whole's: from the chunk holding it and, past its end, from the next ones
        // through a copy of the cursor - the reader's own never moves back.
        static uint32_t _regex_bytes(_regex_reader_t *reader, uint32_t offset, char out[4])
        {
            uint32_t wanted = (uint32_t)minimum<uint64_t>(4, (uint64_t)reader->length - minimum(offset, reader->length));
            if (!reader->buffer)
            {
                memcpy(out, reader->text.data + offset, wanted);
                return wanted;
            }
            while (offset >= reader->chunk_at + reader->text.length)
            {
                string_t chunk = {};
                uint32_t end = reader->chunk_at + reader->text.length;
                if (!buffer_next_chunk(&reader->cursor, &chunk))
                {
                    return 0;
                }
                reader->chunk_at = end;
                reader->text = chunk;
            }
            uint32_t copied = 0;
            uint32_t within = offset - reader->chunk_at;
            while (copied < wanted && within + copied < reader->text.length)
            {
                out[copied] = reader->text.data[within + copied];
                copied++;
            }
            if (copied < wanted)
            {
                buffer_cursor_t ahead = reader->cursor;
                string_t chunk = {};
                while (copied < wanted && buffer_next_chunk(&ahead, &chunk))
                {
                    for (uint32_t index = 0; index < chunk.length && copied < wanted; index++)
                    {
                        out[copied++] = chunk.data[index];
                    }
                }
            }
            return copied;
        }

        // The code point at `offset` and where the next begins, as `decode` reads it - a byte that is not UTF-8 alone, as
        // U+FFFD - or REGEX_NONE at the end.
        static uint32_t _regex_decode_at(_regex_reader_t *reader, uint32_t offset, uint32_t *next)
        {
            if (offset >= reader->length)
            {
                *next = offset;
                return REGEX_NONE;
            }
            char bytes[4];
            uint32_t count = _regex_bytes(reader, offset, bytes);
            if (!count)
            {
                *next = reader->length;
                return REGEX_NONE;
            }
            uint32_t codepoint = 0;
            uint32_t length = decode({bytes, count}, 0, &codepoint);
            *next = offset + maximum(length, 1u);
            return codepoint;
        }

        // The k-th code point from the reader's place (k < 3).
        static uint32_t _regex_look(_regex_reader_t *reader, uint32_t k, uint32_t *next = nullptr)
        {
            while (reader->looked <= k)
            {
                uint32_t from = reader->looked ? reader->after[reader->looked - 1] : reader->at;
                reader->look[reader->looked] = _regex_decode_at(reader, from, &reader->after[reader->looked]);
                reader->looked++;
            }
            if (next)
            {
                *next = reader->after[k];
            }
            return reader->look[k];
        }

        static void _regex_advance(_regex_reader_t *reader)
        {
            uint32_t next = 0;
            _regex_look(reader, 0, &next);
            reader->at = next;
            reader->look[0] = reader->look[1];
            reader->after[0] = reader->after[1];
            reader->look[1] = reader->look[2];
            reader->after[1] = reader->after[2];
            reader->looked = reader->looked ? reader->looked - 1 : 0;
        }

        static void _regex_reader_open(_regex_reader_t *reader, string_t text, const buffer_t *buffer, uint32_t at)
        {
            *reader = {};
            reader->buffer = buffer;
            reader->length = buffer ? buffer_length(*buffer) : text.length;
            reader->at = minimum(at, reader->length);
            if (buffer)
            {
                reader->cursor = buffer_chunks(*buffer, reader->at, reader->length);
                reader->chunk_at = reader->at;
                reader->text = {};
            }
            else
            {
                reader->text = text;
            }
        }

        // The code point ending at `offset`: decoded from four bytes before it, where a sequence ending there begins,
        // UTF-8 finding its own start again - REGEX_NONE at the text's start.
        static uint32_t _regex_before(string_t text, const buffer_t *buffer, uint32_t offset)
        {
            if (!offset)
            {
                return REGEX_NONE;
            }
            _regex_reader_t back = {};
            uint32_t from = offset > 4 ? offset - 4 : 0;
            _regex_reader_open(&back, text, buffer, from);
            back.length = offset; // never past it
            uint32_t codepoint = REGEX_NONE;
            uint32_t at = from;
            while (at < offset)
            {
                uint32_t next = 0;
                codepoint = _regex_decode_at(&back, at, &next);
                at = next;
            }
            return codepoint;
        }

        // ---- assertions --------------------------------------------------------------------------------------------

        static bool _regex_whole_word_value(uint32_t codepoint) { return codepoint != REGEX_NONE && (codepoint >= 0x80 || _is_word_character(codepoint)); }

        static bool _regex_word(uint32_t codepoint) { return codepoint != REGEX_NONE && is_word_character(codepoint); }

        struct _regex_place_t
        {
            uint32_t offset;
            uint32_t before; // the code point before it
            uint32_t next;   // at it
            uint32_t then;   // after that
        };

        static bool _regex_holds(_regex_assertion_t assertion, const _regex_place_t &place)
        {
            switch (assertion)
            {
            case _regex_assertion_t::line_start:
                return place.before == REGEX_NONE || place.before == '\n';
            case _regex_assertion_t::line_end:
                return place.next == REGEX_NONE || place.next == '\n' || (place.next == '\r' && place.then == '\n');
            case _regex_assertion_t::text_start:
                return place.before == REGEX_NONE;
            case _regex_assertion_t::text_end:
                return place.next == REGEX_NONE;
            case _regex_assertion_t::word_boundary:
                return _regex_word(place.before) != _regex_word(place.next);
            case _regex_assertion_t::not_word_boundary:
                return _regex_word(place.before) == _regex_word(place.next);
            case _regex_assertion_t::whole_word_start:
                return !_regex_whole_word_value(place.before);
            case _regex_assertion_t::whole_word_end:
                return !_regex_whole_word_value(place.next);
            }
            return false;
        }

        // ---- the scratch -------------------------------------------------------------------------------------------

        struct _regex_list_t
        {
            uint32_t *dense;  // the places, in priority order
            uint32_t *sparse; // place -> its index in `dense`, read only below `count`
            uint32_t *slots;  // per dense index, the thread's slots
            uint32_t count;
        };

        struct _regex_frame_t
        {
            uint32_t place; // REGEX_NONE: a slot to put back
            uint32_t slot;
            uint32_t value;
        };

        // The closure's stack: two frames for each place a list takes - a split's two, or a save's next and the slot it puts
        // back - and the first, so 2 x the program and two more.
        constexpr uint32_t REGEX_STACK_PER_PLACE = 2;

        // A scratch for the largest program reporting every group: the bound REGEX_PROGRAM_INSTRUCTIONS and
        // REGEX_CAPTURES put on a search's memory, said here so a change to either is seen.
        constexpr uint64_t REGEX_SCRATCH_BYTES_LARGEST = 2ull * ((uint64_t)REGEX_PROGRAM_INSTRUCTIONS * 4 * (2 + 2 * REGEX_CAPTURES)) +
                                                         (uint64_t)(REGEX_STACK_PER_PLACE * REGEX_PROGRAM_INSTRUCTIONS + 2) * 12 + 2ull * 2 * REGEX_CAPTURES * 4;
        static_assert(REGEX_SCRATCH_BYTES_LARGEST <= 8ull * 1024 * 1024, "a search's scratch past 8 MB: lower REGEX_PROGRAM_INSTRUCTIONS or REGEX_CAPTURES");

        struct _regex_scratch_layout_t
        {
            size_t lists[2][3]; // dense, sparse, slots
            size_t stack, current, best, bytes;
        };

        static _regex_scratch_layout_t _regex_scratch_layout(uint32_t places, uint32_t slots)
        {
            _regex_scratch_layout_t layout = {};
            size_t at = 0;
            for (uint32_t list = 0; list < 2; list++)
            {
                layout.lists[list][0] = at;
                at += (size_t)places * sizeof(uint32_t);
                layout.lists[list][1] = at;
                at += (size_t)places * sizeof(uint32_t);
                layout.lists[list][2] = at;
                at += (size_t)places * slots * sizeof(uint32_t);
            }
            layout.stack = at;
            at += ((size_t)REGEX_STACK_PER_PLACE * places + 2) * sizeof(_regex_frame_t);
            layout.current = at;
            at += (size_t)slots * sizeof(uint32_t);
            layout.best = at;
            at += (size_t)slots * sizeof(uint32_t);
            layout.bytes = at;
            return layout;
        }

        // ---- the search ----------------------------------------------------------------------------------------------

        struct _regex_search_t
        {
            const regex_t *regex;
            _regex_list_t lists[2];
            _regex_frame_t *stack;
            uint32_t stack_capacity;
            uint32_t *current; // the slots of the thread being followed through its closure
            uint32_t *best;    // the slots of the match found
            uint32_t slots;
            uint64_t steps;
        };

        // A thread at `place` and every place its closure reaches without taking a code point, in priority order - a
        // split's first before its second - each at most once in the list. Iterative: the stack holds at most two
        // frames for each place the list takes (a split's two, or a save's next and the slot it puts back), so
        // 2 x the program and the first frame, the room `_regex_scratch_layout` gives.
        static void _regex_add(_regex_search_t *search, _regex_list_t *list, uint32_t place, const _regex_place_t &at)
        {
            const regex_t &regex = *search->regex;
            uint32_t top = 0;
            search->stack[top++] = {place, 0, 0};
            while (top)
            {
                _regex_frame_t frame = search->stack[--top];
                if (frame.place == REGEX_NONE)
                {
                    search->current[frame.slot] = frame.value; // the slot put back once its continuation was followed
                    continue;
                }
                uint32_t index = list->sparse[frame.place]; // a place is inside the program: every target checked at the compile
                if (index < list->count && list->dense[index] == frame.place)
                {
                    continue;
                }
                index = list->count++;
                list->dense[index] = frame.place;
                list->sparse[frame.place] = index;
                search->steps++;
                const _regex_instruction_t &instruction = regex._program[frame.place];
                bool room = top + 2 <= search->stack_capacity;
                PYCO_ASSERT(room); // two a place, which the room counts
                switch (instruction.op)
                {
                case _regex_op_t::jump:
                    if (room)
                    {
                        search->stack[top++] = {instruction.a, 0, 0};
                    }
                    break;
                case _regex_op_t::split:
                    if (room)
                    {
                        search->stack[top++] = {instruction.b, 0, 0};
                        search->stack[top++] = {instruction.a, 0, 0}; // popped first: the preferred
                    }
                    break;
                case _regex_op_t::save:
                    if (room)
                    {
                        search->stack[top++] = {REGEX_NONE, instruction.a, search->current[instruction.a]}; // a slot inside the scratch's: checked at the compile
                        search->current[instruction.a] = at.offset;
                        search->stack[top++] = {frame.place + 1, 0, 0}; // never the last: the last is `match`
                    }
                    break;
                case _regex_op_t::assertion:
                    if (room && _regex_holds((_regex_assertion_t)instruction.a, at))
                    {
                        search->stack[top++] = {frame.place + 1, 0, 0};
                    }
                    break;
                case _regex_op_t::match:
                case _regex_op_t::codepoint:
                case _regex_op_t::any:
                case _regex_op_t::class_set:
                    memcpy(list->slots + (size_t)index * search->slots, search->current, (size_t)search->slots * sizeof(uint32_t));
                    break;
                }
            }
        }

        static bool _regex_takes(const regex_t &regex, const _regex_instruction_t &instruction, uint32_t codepoint)
        {
            switch (instruction.op)
            {
            case _regex_op_t::codepoint:
                return instruction.b ? _regex_simple_fold(codepoint) == instruction.a : codepoint == instruction.a;
            case _regex_op_t::any:
                return instruction.a || codepoint != '\n';
            case _regex_op_t::class_set:
                return _regex_class_holds(regex, regex._classes[instruction.a], codepoint); // a class inside the classes: checked at the compile
            case _regex_op_t::match:
            case _regex_op_t::split:
            case _regex_op_t::jump:
            case _regex_op_t::save:
            case _regex_op_t::assertion:
                return false;
            }
            return false;
        }

        // **The leftmost-first match, in steps**: beginning in [from, last_start], ending by `limit`, its slots in `best` -
        // taken up where the scratch's search stopped, and stopped again before the code point that would take its steps
        // past `allowance`. A thread begun more than REGEX_MATCH_BYTES before where it is dies there.
        static regex_search_state_t _regex_run(_regex_search_t *search, regex_scratch_t *scratch, string_t text, const buffer_t *buffer, uint64_t allowance)
        {
            const regex_t &regex = *search->regex;
            if (!scratch->_placed)
            {
                // The first step: the window, from the text as it is.
                uint32_t length = buffer ? buffer_length(*buffer) : text.length;
                scratch->_limit = scratch->_to ? minimum(scratch->_to, length) : length;
                scratch->_last_start = scratch->_starts_before ? minimum(scratch->_limit, scratch->_starts_before - 1) : scratch->_limit;
                scratch->_placed = true;
                if (scratch->_from > scratch->_last_start || (scratch->_starts_before && scratch->_from >= scratch->_starts_before))
                {
                    scratch->_searching = false;
                    scratch->settled = scratch->_limit;
                    return regex_search_state_t::none;
                }
                scratch->_at = scratch->_from;
                scratch->_before = _regex_before(text, buffer, scratch->_from);
                scratch->_now = 0;
                scratch->_now_count = 0;
                scratch->_matched = false;
            }
            uint32_t last_start = scratch->_last_start;
            uint32_t limit = scratch->_limit;
            _regex_reader_t reader = {};
            _regex_reader_open(&reader, text, buffer, scratch->_at);
            uint32_t before = scratch->_before;
            _regex_list_t *now = &search->lists[scratch->_now & 1];
            _regex_list_t *next = &search->lists[(scratch->_now & 1) ^ 1];
            now->count = scratch->_now_count; // the threads the last step left, in the scratch's lists
            bool matched = scratch->_matched;
            string_t prefix = {regex._prefix, regex._prefix_length};
            bool moved = false; // a code point taken, or a prefix jumped to, in this step: every step makes progress, whatever its allowance
            for (;;)
            {
                if (moved && search->steps >= allowance)
                {
                    // Paused before this code point: where the reader stands and what it holds, for the next step.
                    scratch->_at = reader.at;
                    scratch->_before = before;
                    scratch->_now = now == &search->lists[0] ? 0u : 1u;
                    scratch->_now_count = now->count;
                    scratch->_matched = matched;
                    uint32_t settled = matched ? search->best[0] : reader.at;
                    for (uint32_t index = 0; index < now->count; index++)
                    {
                        // Only a thread waiting to take a code point, or at `match`, has slots: the places its closure passed
                        // through - a split, a jump, a save, an assertion - are in the list to be visited once, their rows
                        // never written.
                        _regex_op_t op = regex._program[now->dense[index]].op;
                        if (op != _regex_op_t::codepoint && op != _regex_op_t::any && op != _regex_op_t::class_set && op != _regex_op_t::match)
                        {
                            continue;
                        }
                        uint32_t begun = now->slots[(size_t)index * search->slots]; // slot 0: where the thread began
                        settled = begun != REGEX_NONE ? minimum(settled, begun) : settled;
                    }
                    scratch->settled = settled;
                    return regex_search_state_t::paused;
                }
                uint32_t offset = reader.at;
                uint32_t after = 0;
                _regex_place_t place = {offset, before, _regex_look(&reader, 0, &after), _regex_look(&reader, 1)};
                if (!matched && offset <= last_start)
                {
                    if (!now->count && prefix.length)
                    {
                        // Nothing under way and every match begins with the prefix: on to its next occurrence, at
                        // memchr's pace, where the VM begins again.
                        find_options_t options = {};
                        options.to = limit;
                        uint32_t found = 0;
                        bool any = buffer ? buffer_find(*buffer, prefix, offset, options, &found) : find(text, prefix, offset, options, &found);
                        if (!any || found > last_start)
                        {
                            break;
                        }
                        if (found != offset)
                        {
                            _regex_reader_open(&reader, text, buffer, found);
                            before = _regex_before(text, buffer, found);
                            moved = true;
                            continue;
                        }
                    }
                    for (uint32_t slot = 0; slot < search->slots; slot++)
                    {
                        search->current[slot] = REGEX_NONE;
                    }
                    _regex_add(search, now, 0, place);
                }
                if (!now->count)
                {
                    break;
                }
                uint32_t codepoint = place.next;
                bool taking = codepoint != REGEX_NONE && offset < limit && after <= limit;
                _regex_place_t then = {after, codepoint, taking ? _regex_look(&reader, 1) : REGEX_NONE, taking ? _regex_look(&reader, 2) : REGEX_NONE};
                next->count = 0;
                for (uint32_t index = 0; index < now->count; index++)
                {
                    search->steps++;
                    const _regex_instruction_t &instruction = regex._program[now->dense[index]];
                    const uint32_t *row = now->slots + (size_t)index * search->slots;
                    if (instruction.op == _regex_op_t::match)
                    {
                        memcpy(search->best, row, (size_t)search->slots * sizeof(uint32_t));
                        matched = true;
                        break; // the threads after it are lower: cut
                    }
                    // The take is asked before the age: only a thread at a code point, `any` or a class has its row written
                    // (as at the pause above) - a save's or a split's holds a former search's places, which may lie past `offset`.
                    if (!taking || !_regex_takes(regex, instruction, codepoint) || (row[0] != REGEX_NONE && offset - row[0] > REGEX_MATCH_BYTES))
                    {
                        continue;
                    }
                    memcpy(search->current, row, (size_t)search->slots * sizeof(uint32_t));
                    _regex_add(search, next, now->dense[index] + 1, then); // never the last: the last is `match`
                }
                if (!taking)
                {
                    break;
                }
                _regex_list_t *swapped = now;
                now = next;
                next = swapped;
                _regex_advance(&reader);
                before = codepoint;
                moved = true;
            }
            scratch->_searching = false;
            scratch->settled = limit;
            return matched ? regex_search_state_t::found : regex_search_state_t::none;
        }

        static void _regex_search_open(const regex_t &regex, regex_scratch_t *scratch, _regex_search_t *search)
        {
            *search = {};
            search->regex = &regex;
            search->slots = scratch->_slots;
            _regex_scratch_layout_t layout = _regex_scratch_layout(scratch->_places, scratch->_slots);
            uint8_t *block = (uint8_t *)scratch->_block;
            for (uint32_t list = 0; list < 2; list++)
            {
                search->lists[list].dense = (uint32_t *)(block + layout.lists[list][0]);
                search->lists[list].sparse = (uint32_t *)(block + layout.lists[list][1]);
                search->lists[list].slots = (uint32_t *)(block + layout.lists[list][2]);
            }
            search->stack = (_regex_frame_t *)(block + layout.stack);
            search->stack_capacity = REGEX_STACK_PER_PLACE * scratch->_places + 2;
            search->current = (uint32_t *)(block + layout.current);
            search->best = (uint32_t *)(block + layout.best);
        }

        bool regex_scratch_make(const regex_t &regex, allocator_t *allocator, regex_scratch_t *out)
        {
            if (!out)
            {
                return false;
            }
            *out = {};
            if (!regex.program_size || !allocator)
            {
                set_error("regex_scratch_make: no program, or no allocator");
                return false;
            }
            uint32_t slots = 2 * (regex.reported_groups + 1);
            _regex_scratch_layout_t layout = _regex_scratch_layout(regex.program_size, slots);
            void *block = allocate_zeroed(allocator, layout.bytes, alignof(_regex_frame_t));
            if (!block)
            {
                set_error("regex_scratch_make: the room for a search of %u instructions (%zu bytes) was refused", regex.program_size, layout.bytes);
                return false;
            }
            out->allocator = allocator;
            out->_block = block;
            out->_block_bytes = (uint32_t)layout.bytes;
            out->_places = regex.program_size;
            out->_slots = slots;
            return true;
        }

        void regex_scratch_free(regex_scratch_t *scratch)
        {
            if (!scratch)
            {
                return;
            }
            if (scratch->_block && scratch->allocator)
            {
                free(scratch->allocator, scratch->_block, scratch->_block_bytes);
            }
            *scratch = {};
        }

        // Where the next code point after `offset` begins: what an empty match steps over.
        static uint32_t _regex_step(string_t text, const buffer_t *buffer, uint32_t offset)
        {
            _regex_reader_t reader = {};
            _regex_reader_open(&reader, text, buffer, offset);
            uint32_t next = 0;
            _regex_decode_at(&reader, reader.at, &next);
            return next;
        }

        // The match the search found, in the caller's terms: group 0 the whole, each reported group's two ends or
        // REGEX_NONE for one that took no part, the rest REGEX_NONE.
        static void _regex_answer(const regex_t &regex, const _regex_search_t &search, regex_match_t *out)
        {
            out->begin = search.best[0];
            out->end = search.best[1];
            for (uint32_t group = 0; group < REGEX_CAPTURES; group++)
            {
                bool reported = group <= regex.reported_groups; // its slots are inside the scratch's: 2 x (reported + 1)
                out->group_begin[group] = reported ? search.best[2 * group] : REGEX_NONE;
                out->group_end[group] = reported ? search.best[2 * group + 1] : REGEX_NONE;
            }
        }

        bool regex_search_begin(const regex_t &regex, regex_scratch_t *scratch, uint32_t from, const find_options_t &options)
        {
            if (!scratch)
            {
                set_error("regex_search_begin: no scratch");
                return false;
            }
            scratch->_searching = false;
            scratch->steps = 0;
            if (!regex.program_size || scratch->_places < regex.program_size || scratch->_slots != 2 * (regex.reported_groups + 1) || !scratch->_block)
            {
                set_error("regex_search_begin: a program and a scratch made for it");
                return false;
            }
            if (options.ignore_case || options.whole_word)
            {
                set_error("regex_find: case and whole word are the compile's (REGEX_IGNORE_CASE, REGEX_WHOLE_WORD), not a search's");
                return false;
            }
            if (options.backwards)
            {
                set_error("regex_search_begin: a search in steps goes forward; backwards is regex_find's");
                return false;
            }
            scratch->_program = regex._program;
            scratch->_from = from;
            scratch->_to = options.to;
            scratch->_starts_before = options.starts_before;
            scratch->_placed = false;
            scratch->_searching = true;
            scratch->settled = from;
            return true;
        }

        static regex_search_state_t _regex_search_step(const regex_t &regex, regex_scratch_t *scratch, string_t text, const buffer_t *buffer, uint64_t allowance, regex_match_t *out)
        {
            if (out)
            {
                *out = {};
            }
            if (!scratch || !out)
            {
                set_error("regex_search_step: no scratch, or nowhere to answer");
                return regex_search_state_t::none;
            }
            scratch->steps = 0;
            if (!scratch->_searching || scratch->_program != regex._program)
            {
                set_error("regex_search_step: no search of this pattern is under way: regex_search_begin first");
                return regex_search_state_t::none;
            }
            if (!regex.program_size || scratch->_places < regex.program_size || scratch->_slots != 2 * (regex.reported_groups + 1) || !scratch->_block)
            {
                // Begin's fit, asked again: a pattern freed and compiled anew can have the old one's address, and a step
                // indexes the lists by its program - so a scratch too small for it ends the search here, never past them.
                scratch->_searching = false;
                set_error("regex_search_step: the scratch was not made for a program of %u instructions and %u groups: the search is ended", regex.program_size, regex.reported_groups);
                return regex_search_state_t::none;
            }
            if (!buffer && text.length && !text.data)
            {
                scratch->_searching = false;
                return regex_search_state_t::none;
            }
            _regex_search_t search = {};
            _regex_search_open(regex, scratch, &search);
            regex_search_state_t state = _regex_run(&search, scratch, text, buffer, allowance);
            scratch->steps = search.steps;
            if (state == regex_search_state_t::found)
            {
                _regex_answer(regex, search, out);
            }
            return state;
        }

        regex_search_state_t regex_search_step(const regex_t &regex, regex_scratch_t *scratch, string_t text, uint64_t allowance, regex_match_t *out)
        {
            return _regex_search_step(regex, scratch, text, nullptr, allowance, out);
        }

        regex_search_state_t buffer_regex_search_step(const buffer_t &buffer, const regex_t &regex, regex_scratch_t *scratch, uint64_t allowance, regex_match_t *out)
        {
            return _regex_search_step(regex, scratch, {}, &buffer, allowance, out);
        }

        static bool _regex_find(const regex_t &regex, regex_scratch_t *scratch, string_t text, const buffer_t *buffer, uint32_t from, const find_options_t &options,
                                regex_match_t *out)
        {
            if (out)
            {
                *out = {};
            }
            if (!out)
            {
                set_error("regex_find: nowhere to answer");
                return false;
            }
            if (!options.backwards)
            {
                return regex_search_begin(regex, scratch, from, options) && _regex_search_step(regex, scratch, text, buffer, UINT64_MAX, out) == regex_search_state_t::found;
            }
            // The last of the matches a forward walk from the start finds that begins before `from`: each search goes on
            // from the last one's end, one code point on from an empty one, so the walk is the text's once.
            uint32_t length = buffer ? buffer_length(*buffer) : text.length;
            uint32_t limit = options.to ? minimum(options.to, length) : length;
            uint32_t last_start = minimum(from, options.starts_before ? minimum(limit, options.starts_before) : limit);
            find_options_t forward = {};
            forward.to = limit;
            forward.starts_before = last_start;
            uint64_t steps = 0;
            bool found = false;
            uint32_t at = 0;
            regex_match_t match = {};
            while (last_start && at < last_start)
            {
                if (!regex_search_begin(regex, scratch, at, forward))
                {
                    return false;
                }
                regex_search_state_t state = _regex_search_step(regex, scratch, text, buffer, UINT64_MAX, &match);
                steps += scratch->steps;
                if (state != regex_search_state_t::found)
                {
                    break;
                }
                *out = match;
                found = true;
                at = match.end > match.begin ? match.end : _regex_step(text, buffer, match.begin);
            }
            if (scratch)
            {
                scratch->steps = steps;
            }
            return found;
        }

        bool regex_find(const regex_t &regex, regex_scratch_t *scratch, string_t text, uint32_t from, const find_options_t &options, regex_match_t *out)
        {
            return _regex_find(regex, scratch, text, nullptr, from, options, out);
        }

        bool buffer_regex_find(const buffer_t &buffer, const regex_t &regex, regex_scratch_t *scratch, uint32_t from, const find_options_t &options, regex_match_t *out)
        {
            return _regex_find(regex, scratch, {}, &buffer, from, options, out);
        }

        // ---- names and the replacement --------------------------------------------------------------------------------

        uint32_t regex_group_named(const regex_t &regex, string_t name)
        {
            for (uint32_t group = 0; group < regex.group_count && regex._name_of; group++)
            {
                uint32_t offset = regex._name_of[group];
                if (offset != UINT32_MAX && string_equals(string(regex._names + offset), name))
                {
                    return group + 1;
                }
            }
            return 0;
        }

        static bool _regex_put(list_t<char> *out, const char *bytes, uint32_t count, regex_error_t *error)
        {
            if ((uint64_t)out->length + count > REGEX_REPLACEMENT_BYTES)
            {
                snprintf(error->message, sizeof(error->message), "the replacement comes to past %u bytes", REGEX_REPLACEMENT_BYTES);
                return false;
            }
            if (!list_reserve_more(out, count))
            {
                set_error("regex_expand: the room for %u more bytes was refused", count);
                snprintf(error->message, sizeof(error->message), "the room for the replacement was refused");
                return false;
            }
            if (count)
            {
                memcpy(out->data + out->length, bytes, count);
                out->length += count;
            }
            return true;
        }

        // **The replacement's case escapes** (`\u \l \U \L \E`): what a group or the literal text writes, cased a code point at a
        // time. `\u` and `\l` are the next code point's alone, over `\U` and `\L`, which hold until `\E` or the end. One rule
        // each, both pyco base's own tables and both one code point to one: upper is `simple_uppercase`, so a character
        // whose full uppercase is two code points (`ß`, "SS") stays itself; lower is the simple case fold where that is one
        // code point and not an uppercase letter, so a script whose fold is its capitals (Cherokee) is left as it is. A
        // byte that is not UTF-8 is written as it was. Counted after casing: REGEX_REPLACEMENT_BYTES bounds the bytes cased.
        enum class _regex_case_t : uint32_t
        {
            none = 0,
            upper,
            lower,
        };

        struct _regex_casing_t
        {
            _regex_case_t mode; // \U or \L, until \E
            _regex_case_t once; // \u or \l, the next code point's
        };

        static uint32_t _regex_lower(uint32_t codepoint)
        {
            uint32_t folded[MAXIMUM_CASE_FOLD_CODEPOINTS] = {};
            if (case_fold(codepoint, folded) != 1)
            {
                return codepoint;
            }
            return general_category(folded[0]) == general_category_t::uppercase_letter ? codepoint : folded[0];
        }

        static bool _regex_put_cased(list_t<char> *out, const char *bytes, uint32_t count, _regex_casing_t *casing, regex_error_t *error)
        {
            string_t text = {bytes, count};
            uint32_t at = 0;
            while (at < count)
            {
                if (casing->mode == _regex_case_t::none && casing->once == _regex_case_t::none)
                {
                    return _regex_put(out, bytes + at, count - at, error); // nothing to case: the rest as it is
                }
                uint32_t codepoint = 0;
                uint32_t next = maximum(decode(text, at, &codepoint), at + 1);
                _regex_case_t wanted = casing->once != _regex_case_t::none ? casing->once : casing->mode;
                casing->once = _regex_case_t::none;
                bool written = codepoint == 0xfffd && next - at != 3; // a byte that is not UTF-8: as it was
                char encoded[4];
                uint32_t length = 0;
                if (!written && wanted != _regex_case_t::none)
                {
                    length = encode(wanted == _regex_case_t::upper ? simple_uppercase(codepoint) : _regex_lower(codepoint), encoded);
                }
                if (!(length ? _regex_put(out, encoded, length, error) : _regex_put(out, bytes + at, next - at, error)))
                {
                    return false;
                }
                at = next;
            }
            return true;
        }

        // A group's text, nothing for one that took no part or is not reported.
        static bool _regex_put_group(const regex_t &regex, string_t subject, const regex_match_t &match, uint32_t group, list_t<char> *out, _regex_casing_t *casing,
                                     regex_error_t *error)
        {
            if (group > regex.reported_groups || group >= REGEX_CAPTURES)
            {
                return true;
            }
            uint32_t begin = group ? match.group_begin[group] : match.begin;
            uint32_t end = group ? match.group_end[group] : match.end;
            if (begin == REGEX_NONE || end == REGEX_NONE)
            {
                return true;
            }
            if (begin > end || end > subject.length)
            {
                snprintf(error->message, sizeof(error->message), "group %u is [%u, %u), outside a subject of %u bytes", group, begin, end, subject.length);
                return false;
            }
            return _regex_put_cased(out, subject.data + begin, end - begin, casing, error);
        }

        bool regex_expand(const regex_t &regex, string_t replacement, string_t subject, const regex_match_t &match, list_t<char> *out, regex_error_t *error)
        {
            regex_error_t unread = {};
            regex_error_t *said = error ? error : &unread;
            *said = {};
            if (!out)
            {
                return false;
            }
            list_clear(out);
            if ((replacement.length && !replacement.data) || (subject.length && !subject.data))
            {
                snprintf(said->message, sizeof(said->message), "a replacement or a subject with no bytes to read");
                return false;
            }
            _regex_casing_t casing = {};
            uint32_t at = 0;
            while (at < replacement.length)
            {
                char character = replacement.data[at];
                bool written = true;
                if (character == '$' && at + 1 < replacement.length)
                {
                    char kind = replacement.data[at + 1];
                    if (kind == '$')
                    {
                        written = _regex_put_cased(out, "$", 1, &casing, said);
                        at += 2;
                    }
                    else if (kind == '&')
                    {
                        written = _regex_put_group(regex, subject, match, 0, out, &casing, said);
                        at += 2;
                    }
                    else if (kind >= '0' && kind <= '9')
                    {
                        // Two digits where they name a group, else one where it does - JavaScript's rule, VS Code's - else
                        // the `$` as it stands.
                        uint32_t one = (uint32_t)(kind - '0');
                        bool two_digits = at + 2 < replacement.length && replacement.data[at + 2] >= '0' && replacement.data[at + 2] <= '9';
                        uint32_t two = two_digits ? one * 10 + (uint32_t)(replacement.data[at + 2] - '0') : 0;
                        if (two_digits && two && two <= regex.group_count)
                        {
                            written = _regex_put_group(regex, subject, match, two, out, &casing, said);
                            at += 3;
                        }
                        else if (one <= regex.group_count)
                        {
                            written = _regex_put_group(regex, subject, match, one, out, &casing, said);
                            at += 2;
                        }
                        else
                        {
                            written = _regex_put_cased(out, "$", 1, &casing, said);
                            at += 1;
                        }
                    }
                    else if (kind == '{')
                    {
                        uint32_t close = at + 2;
                        while (close < replacement.length && close - at <= REGEX_NAME_BYTES + 2 && replacement.data[close] != '}')
                        {
                            close++;
                        }
                        string_t name = {replacement.data + at + 2, close - at - 2};
                        uint32_t group = 0;
                        bool named = close < replacement.length && replacement.data[close] == '}' && name.length;
                        bool number = named;
                        for (uint32_t index = 0; named && index < name.length; index++)
                        {
                            number = number && name.data[index] >= '0' && name.data[index] <= '9';
                        }
                        if (named && number && name.length <= 3)
                        {
                            for (uint32_t index = 0; index < name.length; index++)
                            {
                                group = group * 10 + (uint32_t)(name.data[index] - '0');
                            }
                            named = group <= regex.group_count;
                        }
                        else if (named)
                        {
                            group = regex_group_named(regex, name);
                            named = group != 0;
                        }
                        if (named)
                        {
                            written = _regex_put_group(regex, subject, match, group, out, &casing, said);
                            at = close + 1;
                        }
                        else
                        {
                            written = _regex_put_cased(out, "$", 1, &casing, said); // a name no group has: written as it stands
                            at += 1;
                        }
                    }
                    else
                    {
                        written = _regex_put_cased(out, "$", 1, &casing, said);
                        at += 1;
                    }
                }
                else if (character == '\\' && at + 1 < replacement.length &&
                         (replacement.data[at + 1] == 'u' || replacement.data[at + 1] == 'l' || replacement.data[at + 1] == 'U' || replacement.data[at + 1] == 'L' || replacement.data[at + 1] == 'E'))
                {
                    char kind = replacement.data[at + 1];
                    if (kind == 'u' || kind == 'l')
                    {
                        casing.once = kind == 'u' ? _regex_case_t::upper : _regex_case_t::lower;
                    }
                    else
                    {
                        casing.mode = kind == 'U' ? _regex_case_t::upper : kind == 'L' ? _regex_case_t::lower
                                                                                       : _regex_case_t::none; // \E with none open: nothing
                    }
                    at += 2;
                }
                else if (character == '\\' && at + 1 < replacement.length && (replacement.data[at + 1] == 'n' || replacement.data[at + 1] == 't' || replacement.data[at + 1] == '\\'))
                {
                    char escaped = replacement.data[at + 1] == 'n' ? '\n' : replacement.data[at + 1] == 't' ? '\t'
                                                                                                            : '\\';
                    written = _regex_put_cased(out, &escaped, 1, &casing, said);
                    at += 2;
                }
                else
                {
                    uint32_t run = at + 1;
                    while (run < replacement.length && replacement.data[run] != '$' && replacement.data[run] != '\\')
                    {
                        run++;
                    }
                    written = _regex_put_cased(out, replacement.data + at, run - at, &casing, said);
                    at = run;
                }
                if (!written)
                {
                    list_clear(out);
                    return false;
                }
            }
            return true;
        }
    } // namespace text
} // namespace pyco
