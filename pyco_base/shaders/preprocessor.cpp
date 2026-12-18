// preprocessor.cpp - #define / #if handling. Line structure is preserved so that
// every later diagnostic still points at the original line.

#include "internal.h"

namespace pyco
{
    namespace shaders
    {
        struct macro_t
        {
            string_t name;
            string_t value;
        };

        struct condition_t
        {
            bool parent_active;
            bool active;
            bool taken;
            bool seen_else;
        };

        struct preprocessor_t
        {
            compiler_t *compiler;
            list_t<macro_t> macros;
            list_t<condition_t> conditions;
            list_t<char> output;
            uint32_t line;
            bool in_block_comment;
            bool failed;
            bool not_held;            // a push was refused: said once, and the preprocess fails
            bool too_large;           // a text passed MAXIMUM_SHADER_TEXT_BYTES: said once, and the preprocess fails
            bool too_deep;            // a path of macros passed MAXIMUM_MACRO_DEPTH: said once, and the preprocess fails
            uint64_t condition_bytes; // what every #if of the compile made together: its lists live until the arena does
        };

        // **The path of macros being expanded**: one link on each expanding caller's frame, the innermost
        // first. A macro found on it is not expanded inside its own expansion - C's rule, so `#define A A+1` makes `A+1` -
        // and a path holds MAXIMUM_MACRO_DEPTH macros at most. Siblings share no link: `#define SQ T*T` expands both Ts.
        struct expansion_t
        {
            const macro_t *macro; // stable for the path's life: no define or undef happens inside an expansion
            const expansion_t *outer;
            uint32_t depth; // macros on the path, this one counted
        };

        static bool _is_identifier_start(char character) { return (character >= 'a' && character <= 'z') || (character >= 'A' && character <= 'Z') || character == '_'; }
        static bool _is_identifier_character(char character) { return _is_identifier_start(character) || (character >= '0' && character <= '9'); }
        static bool _is_space(char character) { return character == ' ' || character == '\t' || character == '\r'; }

        // **The macros are kept sorted**, by length and then bytes, and found by a binary search: at most
        // 13 compares at MAXIMUM_MACROS whatever the names. A hash keyed on nothing a file cannot choose would let a file
        // of names chosen to collide cost every lookup the whole table; this costs what it costs for any names. Every
        // compare is counted in the compiler, so a case asks the bound by its count and not by a clock.
        static int32_t _macro_order(string_t first, string_t second)
        {
            if (first.length != second.length)
            {
                return first.length < second.length ? -1 : 1;
            }
            return first.length ? memcmp(first.data, second.data, first.length) : 0;
        }

        // The name's place: true and its index when it is defined, false and the index it would be inserted at when not.
        static bool _macro_place(preprocessor_t *preprocessor, string_t name, uint32_t *place)
        {
            uint32_t low = 0;
            uint32_t high = preprocessor->macros.length;
            while (low < high)
            {
                uint32_t middle = low + (high - low) / 2;
                preprocessor->compiler->macro_compares++;
                int32_t order = _macro_order(preprocessor->macros.data[middle].name, name);
                if (order == 0)
                {
                    *place = middle;
                    return true;
                }
                if (order < 0)
                {
                    low = middle + 1;
                }
                else
                {
                    high = middle;
                }
            }
            *place = low;
            return false;
        }

        static macro_t *_find_macro(preprocessor_t *preprocessor, string_t name)
        {
            uint32_t place = 0;
            return _macro_place(preprocessor, name, &place) ? &preprocessor->macros.data[place] : nullptr;
        }

        static void _preprocessor_error(preprocessor_t *preprocessor, uint32_t column, const char *message);

        // **Every push is asked**: a refused push writes nothing, and a preprocessor that went on would
        // hand the lexer a different shader - a character, a line, a macro or a condition missing - or an output with no
        // terminator, which the lexer reads past. So the first refusal is said once and fails the preprocess; what was
        // made after it is never read.
        static void _not_held(preprocessor_t *preprocessor)
        {
            if (!preprocessor->not_held)
            {
                preprocessor->not_held = true;
                _preprocessor_error(preprocessor, 1, "the shader's text could not be held");
            }
            preprocessor->failed = true;
        }

        // Once a text is too large or not held, nothing more is made: every loop that makes text asks this, so the work
        // after a refusal is none - not the rest of a doubling's 2^31 leaves, each pushed and refused in turn.
        static bool _stopped(const preprocessor_t *preprocessor) { return preprocessor->not_held || preprocessor->too_large || preprocessor->too_deep; }

        static void _too_deep(preprocessor_t *preprocessor)
        {
            if (!preprocessor->too_deep)
            {
                preprocessor->too_deep = true;
                _preprocessor_error(preprocessor, 1, "macros nested too deeply");
            }
            preprocessor->failed = true;
        }

        static void _too_large(preprocessor_t *preprocessor, const char *what)
        {
            if (!preprocessor->too_large)
            {
                preprocessor->too_large = true;
                location_t location = {preprocessor->line, 1};
                _error(preprocessor->compiler, location, "%s grows past %u bytes", what, MAXIMUM_SHADER_TEXT_BYTES);
            }
            preprocessor->failed = true;
        }

        // **Every character the preprocess makes is counted**, in two counts each held to
        // MAXIMUM_SHADER_TEXT_BYTES: the output's, and every #if's together - an #if's lists live until the compiler's
        // arena does, so a file of #ifs each under a bound of its own would ask the bound times their count. Past
        // either, the push is refused once, at the line that made it, and the preprocess stops.
        static void _push_character(preprocessor_t *preprocessor, list_t<char> *list, char character)
        {
            if (_stopped(preprocessor))
            {
                return;
            }
            if (list == &preprocessor->output)
            {
                if (list->length >= MAXIMUM_SHADER_TEXT_BYTES)
                {
                    _too_large(preprocessor, "the shader's text");
                    return;
                }
            }
            else
            {
                if (preprocessor->condition_bytes >= MAXIMUM_SHADER_TEXT_BYTES)
                {
                    _too_large(preprocessor, "the shader's #if text");
                    return;
                }
                preprocessor->condition_bytes++;
            }
            if (!list_push(list, character))
            {
                _not_held(preprocessor);
            }
        }

        // The lexer reads to this terminator: unasked, a refused one left it reading past the block. It
        // is not text, so no count holds it.
        static void _push_terminator(preprocessor_t *preprocessor)
        {
            if (!list_push(&preprocessor->output, '\0'))
            {
                _not_held(preprocessor);
            }
        }

        // A redefinition writes its value in place; a new name is inserted at its place, and past MAXIMUM_MACROS - the
        // compile call's defines, the source's and the predefined target together - it is refused, once, at its line.
        static void _define_macro(preprocessor_t *preprocessor, string_t name, string_t value)
        {
            uint32_t place = 0;
            if (_macro_place(preprocessor, name, &place))
            {
                preprocessor->macros.data[place].value = value;
                return;
            }
            if (preprocessor->macros.length >= MAXIMUM_MACROS)
            {
                location_t location = {preprocessor->line, 1};
                _error(preprocessor->compiler, location, "more than %u macros", MAXIMUM_MACROS);
                preprocessor->failed = true;
                return;
            }
            macro_t macro = {name, value};
            if (!list_insert(&preprocessor->macros, place, macro))
            {
                _not_held(preprocessor);
            }
        }

        static void _undefine_macro(preprocessor_t *preprocessor, string_t name)
        {
            uint32_t place = 0;
            if (_macro_place(preprocessor, name, &place))
            {
                list_remove_ordered(&preprocessor->macros, place);
            }
        }

        static void _preprocessor_error(preprocessor_t *preprocessor, uint32_t column, const char *message)
        {
            location_t location = {preprocessor->line, column};
            _error(preprocessor->compiler, location, "%s", message);
            preprocessor->failed = true;
        }

        static void _append(preprocessor_t *preprocessor, list_t<char> *output, const char *text, uint32_t length)
        {
            for (uint32_t character_index = 0; character_index < length && !_stopped(preprocessor); character_index++)
            {
                _push_character(preprocessor, output, text[character_index]);
            }
        }

        static bool _is_active(preprocessor_t *preprocessor)
        {
            return preprocessor->conditions.length == 0 || list_last(&preprocessor->conditions)->active;
        }

        // Expands macros in [text, text + length) into output, under the path `outer` (null at a line's or a condition's
        // top). Comments are copied verbatim. A macro on the path is copied as its name; one past MAXIMUM_MACRO_DEPTH on
        // the path is refused (see expansion_t).
        static void _expand(preprocessor_t *preprocessor, const char *text, uint32_t length, list_t<char> *output, const expansion_t *outer, bool *in_block_comment)
        {
            uint32_t index = 0;
            while (index < length)
            {
                if (_stopped(preprocessor))
                {
                    return;
                }
                if (*in_block_comment)
                {
                    if (index + 1 < length && text[index] == '*' && text[index + 1] == '/')
                    {
                        _append(preprocessor, output, "*/", 2);
                        index += 2;
                        *in_block_comment = false;
                    }
                    else
                    {
                        _push_character(preprocessor, output, text[index]);
                        index++;
                    }
                    continue;
                }
                if (index + 1 < length && text[index] == '/' && text[index + 1] == '/')
                {
                    _append(preprocessor, output, text + index, length - index);
                    return;
                }
                if (index + 1 < length && text[index] == '/' && text[index + 1] == '*')
                {
                    _append(preprocessor, output, "/*", 2);
                    index += 2;
                    *in_block_comment = true;
                    continue;
                }
                if (_is_identifier_start(text[index]))
                {
                    uint32_t start = index;
                    while (index < length && _is_identifier_character(text[index]))
                    {
                        index++;
                    }
                    string_t identifier = {text + start, index - start};
                    const macro_t *macro = _find_macro(preprocessor, identifier);
                    for (const expansion_t *link = outer; macro && link; link = link->outer)
                    {
                        if (link->macro == macro)
                        {
                            macro = nullptr; // inside its own expansion: its name stands, as C has it
                        }
                    }
                    if (!macro)
                    {
                        _append(preprocessor, output, identifier.data, identifier.length);
                        continue;
                    }
                    uint32_t depth = outer ? outer->depth : 0;
                    if (depth >= MAXIMUM_MACRO_DEPTH)
                    {
                        _too_deep(preprocessor);
                        return;
                    }
                    expansion_t inner = {macro, outer, depth + 1};
                    bool nested_comment = false;
                    _expand(preprocessor, macro->value.data, macro->value.length, output, &inner, &nested_comment);
                    continue;
                }
                if (text[index] >= '0' && text[index] <= '9')
                {
                    // numbers are copied whole so "1e3" or "0xFF" never expand a macro named e3 / xFF
                    uint32_t start = index;
                    while (index < length && (_is_identifier_character(text[index]) || text[index] == '.'))
                    {
                        index++;
                    }
                    _append(preprocessor, output, text + start, index - start);
                    continue;
                }
                _push_character(preprocessor, output, text[index]);
                index++;
            }
        }

        // ---- #if expression evaluation ---------------------------------------------

        struct evaluator_t
        {
            preprocessor_t *preprocessor;
            const char *text;
            uint32_t length;
            uint32_t index;
            bool failed;
            uint32_t depth;       // nesting, counted at its two doors (_evaluator_enter): see below
            bool too_deep;        // ... and refused past MAXIMUM_CONDITION_DEPTH: said as such, not as an expression it cannot read
            uint32_t unevaluated; // operands walked but not evaluated, as C has them: a decided && or ||'s right, ?:'s other arm
            const char *refused;  // the first operation refused by its own words (a division by zero, a shift's count)
        };

        // **An #if's arithmetic is defined for every operand**: `+`, `-`, `*` and unary `-` wrap in 64
        // bits, `INT64_MIN / -1` is INT64_MIN and `% -1` is 0, and what C leaves undefined and no wrap can answer - a
        // division by zero, a shift by a count outside 0..63 - is said by its words. Each wrap is a function of its own,
        // made in uint64 and listed in unsigned.ignore.in by name, so the sanitizer still checks every other sum here.
        static int64_t _wrapping_sum(int64_t first, int64_t second) { return (int64_t)((uint64_t)first + (uint64_t)second); }
        static int64_t _wrapping_difference(int64_t first, int64_t second) { return (int64_t)((uint64_t)first - (uint64_t)second); }
        static int64_t _wrapping_product(int64_t first, int64_t second) { return (int64_t)((uint64_t)first * (uint64_t)second); }

        // A division by zero or a shift's count outside 0..63 in an operand C evaluates is refused by its words; in one
        // it does not (`0 && 1 / 0`) it is walked and answers 0, as `defined(N) && 10 / N` has always compiled.
        static void _evaluator_refuse(evaluator_t *evaluator, const char *words)
        {
            if (evaluator->unevaluated)
            {
                return;
            }
            evaluator->failed = true;
            if (!evaluator->refused)
            {
                evaluator->refused = words;
            }
        }

        static int64_t _divide(evaluator_t *evaluator, int64_t value, int64_t divisor, bool remainder)
        {
            if (divisor == 0)
            {
                _evaluator_refuse(evaluator, "division by zero in #if");
                return 0;
            }
            if (divisor == -1)
            {
                return remainder ? 0 : _wrapping_difference(0, value); // INT64_MIN / -1 is INT64_MIN, as the wrap has it
            }
            return remainder ? value % divisor : value / divisor;
        }

        static int64_t _shift(evaluator_t *evaluator, int64_t value, int64_t count, bool left)
        {
            if (count < 0 || count > 63)
            {
                _evaluator_refuse(evaluator, "#if shift count outside 0..63");
                return 0;
            }
            return left ? (int64_t)((uint64_t)value << count) : value >> count; // a right shift keeps the sign
        }

        static void _skip_spaces(evaluator_t *evaluator)
        {
            while (evaluator->index < evaluator->length && _is_space(evaluator->text[evaluator->index]))
            {
                evaluator->index++;
            }
        }

        static bool _match(evaluator_t *evaluator, const char *operator_text)
        {
            _skip_spaces(evaluator);
            uint32_t operator_length = (uint32_t)strlen(operator_text);
            if (evaluator->index + operator_length <= evaluator->length && memcmp(evaluator->text + evaluator->index, operator_text, operator_length) == 0)
            {
                evaluator->index += operator_length;
                return true;
            }
            return false;
        }

        // **A one-character operator that doubles into another**: `&` is not the first half of `&&`, nor
        // `|` of `||`. Looked at, not consumed: a level that matched the longer one to refuse it ate it, and the level
        // above found nothing - `#if A && B` failed as an expression it could not read. Every other operator that is a
        // prefix of another is matched longest first at its level, or lies one level below the longer one, which the
        // lower level has consumed already (the record's table).
        static bool _match_single(evaluator_t *evaluator, char operator_character)
        {
            _skip_spaces(evaluator);
            uint32_t index = evaluator->index;
            if (index < evaluator->length && evaluator->text[index] == operator_character && !(index + 1 < evaluator->length && evaluator->text[index + 1] == operator_character))
            {
                evaluator->index++;
                return true;
            }
            return false;
        }

        static int64_t _evaluate_ternary(evaluator_t *evaluator);

        // **An #if nests where it recurses, and is counted there**: a parenthesis or a unary operator in
        // _evaluate_primary, the arms of `?:` in _evaluate_ternary - each binary operator loops. Past
        // MAXIMUM_CONDITION_DEPTH the condition is refused as nested too deeply, before the stack is: 100,000 `!` once
        // faulted a jobs worker. Each door pairs _evaluator_enter with _evaluator_leave around one call.
        static bool _evaluator_enter(evaluator_t *evaluator)
        {
            if (evaluator->depth >= MAXIMUM_CONDITION_DEPTH)
            {
                evaluator->failed = true;
                evaluator->too_deep = true;
                return false;
            }
            evaluator->depth++;
            return true;
        }

        static void _evaluator_leave(evaluator_t *evaluator) { evaluator->depth--; }

        static int64_t _evaluate_primary_inner(evaluator_t *evaluator);

        // A digit's value in `base`, or `base` itself where the character is not one.
        static uint32_t _digit_value(char character, uint32_t base)
        {
            uint32_t value = base;
            if (character >= '0' && character <= '9')
            {
                value = (uint32_t)(character - '0');
            }
            else if (character >= 'a' && character <= 'f')
            {
                value = (uint32_t)(character - 'a') + 10;
            }
            else if (character >= 'A' && character <= 'F')
            {
                value = (uint32_t)(character - 'A') + 10;
            }
            return value < base ? value : base;
        }

        // **A number is read inside the text's length**: the text is the expansion's list, which nothing
        // ends, so a reader that runs to a terminator - strtoll did - reads past its block once an expansion fills it.
        // The spellings are C's, as an #if's were: decimal, `0x` hex (a `0x` with no hex digit after it is a 0 followed by
        // an x), a leading 0 octal (`08` is a 0 followed by an 8), then any run of u U l L. The value is made in uint64,
        // and past INT64_MAX the number is refused as too large - in any operand, evaluated or not - never narrowed.
        static int64_t _read_number(evaluator_t *evaluator)
        {
            const char *text = evaluator->text;
            uint32_t length = evaluator->length;
            uint32_t index = evaluator->index;
            uint32_t base = 10;
            if (text[index] == '0')
            {
                base = 8;
                if (index + 2 < length && (text[index + 1] == 'x' || text[index + 1] == 'X') && _digit_value(text[index + 2], 16) < 16)
                {
                    base = 16;
                    index += 2;
                }
            }
            uint64_t value = 0;
            bool too_large = false;
            while (index < length && _digit_value(text[index], base) < base)
            {
                uint32_t digit = _digit_value(text[index], base);
                if (value > ((uint64_t)INT64_MAX - digit) / base)
                {
                    too_large = true; // the rest of its digits are still read: the number is refused whole
                }
                else
                {
                    value = value * base + digit;
                }
                index++;
            }
            while (index < length && (text[index] == 'u' || text[index] == 'U' || text[index] == 'l' || text[index] == 'L'))
            {
                index++;
            }
            evaluator->index = index;
            if (too_large)
            {
                evaluator->failed = true;
                if (!evaluator->refused)
                {
                    evaluator->refused = "an #if number too large";
                }
                return 0;
            }
            return (int64_t)value;
        }

        static int64_t _evaluate_primary(evaluator_t *evaluator)
        {
            if (!_evaluator_enter(evaluator))
            {
                return 0;
            }
            int64_t value = _evaluate_primary_inner(evaluator);
            _evaluator_leave(evaluator);
            return value;
        }

        static int64_t _evaluate_primary_inner(evaluator_t *evaluator)
        {
            _skip_spaces(evaluator);
            if (evaluator->index >= evaluator->length)
            {
                evaluator->failed = true;
                return 0;
            }
            char character = evaluator->text[evaluator->index];
            if (character == '(')
            {
                evaluator->index++;
                int64_t value = _evaluate_ternary(evaluator);
                if (!_match(evaluator, ")"))
                {
                    evaluator->failed = true;
                }
                return value;
            }
            if (character == '!')
            {
                evaluator->index++;
                return !_evaluate_primary(evaluator);
            }
            if (character == '~')
            {
                evaluator->index++;
                return ~_evaluate_primary(evaluator);
            }
            if (character == '-')
            {
                evaluator->index++;
                return _wrapping_difference(0, _evaluate_primary(evaluator));
            }
            if (character == '+')
            {
                evaluator->index++;
                return _evaluate_primary(evaluator);
            }
            if (character >= '0' && character <= '9')
            {
                return _read_number(evaluator);
            }
            if (_is_identifier_start(character))
            {
                uint32_t start = evaluator->index;
                while (evaluator->index < evaluator->length && _is_identifier_character(evaluator->text[evaluator->index]))
                {
                    evaluator->index++;
                }
                string_t identifier = {evaluator->text + start, evaluator->index - start};
                if (string_equals(identifier, string("true")))
                {
                    return 1;
                }
                return 0; // unexpanded identifier (undefined macro) evaluates to 0, as in C
            }
            evaluator->failed = true;
            return 0;
        }

        static int64_t _evaluate_multiplicative(evaluator_t *evaluator)
        {
            int64_t value = _evaluate_primary(evaluator);
            for (;;)
            {
                if (_match(evaluator, "*"))
                {
                    value = _wrapping_product(value, _evaluate_primary(evaluator));
                }
                else if (_match(evaluator, "/"))
                {
                    value = _divide(evaluator, value, _evaluate_primary(evaluator), false);
                }
                else if (_match(evaluator, "%"))
                {
                    value = _divide(evaluator, value, _evaluate_primary(evaluator), true);
                }
                else
                {
                    return value;
                }
            }
        }

        static int64_t _evaluate_additive(evaluator_t *evaluator)
        {
            int64_t value = _evaluate_multiplicative(evaluator);
            for (;;)
            {
                if (_match(evaluator, "+"))
                {
                    value = _wrapping_sum(value, _evaluate_multiplicative(evaluator));
                }
                else if (_match(evaluator, "-"))
                {
                    value = _wrapping_difference(value, _evaluate_multiplicative(evaluator));
                }
                else
                {
                    return value;
                }
            }
        }

        static int64_t _evaluate_shift(evaluator_t *evaluator)
        {
            int64_t value = _evaluate_additive(evaluator);
            for (;;)
            {
                if (_match(evaluator, "<<"))
                {
                    value = _shift(evaluator, value, _evaluate_additive(evaluator), true);
                }
                else if (_match(evaluator, ">>"))
                {
                    value = _shift(evaluator, value, _evaluate_additive(evaluator), false);
                }
                else
                {
                    return value;
                }
            }
        }

        static int64_t _evaluate_relational(evaluator_t *evaluator)
        {
            int64_t value = _evaluate_shift(evaluator);
            for (;;)
            {
                if (_match(evaluator, "<="))
                {
                    value = value <= _evaluate_shift(evaluator);
                }
                else if (_match(evaluator, ">="))
                {
                    value = value >= _evaluate_shift(evaluator);
                }
                else if (_match(evaluator, "<"))
                {
                    value = value < _evaluate_shift(evaluator);
                }
                else if (_match(evaluator, ">"))
                {
                    value = value > _evaluate_shift(evaluator);
                }
                else
                {
                    return value;
                }
            }
        }

        static int64_t _evaluate_equality(evaluator_t *evaluator)
        {
            int64_t value = _evaluate_relational(evaluator);
            for (;;)
            {
                if (_match(evaluator, "=="))
                {
                    value = value == _evaluate_relational(evaluator);
                }
                else if (_match(evaluator, "!="))
                {
                    value = value != _evaluate_relational(evaluator);
                }
                else
                {
                    return value;
                }
            }
        }

        static int64_t _evaluate_bitwise_and(evaluator_t *evaluator)
        {
            int64_t value = _evaluate_equality(evaluator);
            while (_match_single(evaluator, '&'))
            {
                value = value & _evaluate_equality(evaluator);
            }
            return value;
        }

        static int64_t _evaluate_bitwise_xor(evaluator_t *evaluator)
        {
            int64_t value = _evaluate_bitwise_and(evaluator);
            while (_match(evaluator, "^"))
            {
                value = value ^ _evaluate_bitwise_and(evaluator);
            }
            return value;
        }

        static int64_t _evaluate_bitwise_or(evaluator_t *evaluator)
        {
            int64_t value = _evaluate_bitwise_xor(evaluator);
            while (_match_single(evaluator, '|'))
            {
                value = value | _evaluate_bitwise_xor(evaluator);
            }
            return value;
        }

        static int64_t _evaluate_logical_and(evaluator_t *evaluator)
        {
            int64_t value = _evaluate_bitwise_or(evaluator);
            while (_match(evaluator, "&&"))
            {
                bool decided = !value; // the right is walked, not evaluated
                evaluator->unevaluated += decided ? 1 : 0;
                int64_t right = _evaluate_bitwise_or(evaluator);
                evaluator->unevaluated -= decided ? 1 : 0;
                value = value && right;
            }
            return value;
        }

        static int64_t _evaluate_logical_or(evaluator_t *evaluator)
        {
            int64_t value = _evaluate_logical_and(evaluator);
            while (_match(evaluator, "||"))
            {
                bool decided = value != 0; // the right is walked, not evaluated
                evaluator->unevaluated += decided ? 1 : 0;
                int64_t right = _evaluate_logical_and(evaluator);
                evaluator->unevaluated -= decided ? 1 : 0;
                value = value || right;
            }
            return value;
        }

        // The arms of `?:`, counted as one level: `1?1:1?1:...` recurses through no _evaluate_primary of its own.
        // The arm not chosen is walked, not evaluated.
        static int64_t _evaluate_ternary_arms(evaluator_t *evaluator, int64_t condition)
        {
            evaluator->unevaluated += condition ? 0 : 1;
            int64_t when_true = _evaluate_ternary(evaluator);
            evaluator->unevaluated -= condition ? 0 : 1;
            if (!_match(evaluator, ":"))
            {
                evaluator->failed = true;
            }
            evaluator->unevaluated += condition ? 1 : 0;
            int64_t when_false = _evaluate_ternary(evaluator);
            evaluator->unevaluated -= condition ? 1 : 0;
            return condition ? when_true : when_false;
        }

        static int64_t _evaluate_ternary(evaluator_t *evaluator)
        {
            int64_t condition = _evaluate_logical_or(evaluator);
            if (_match(evaluator, "?"))
            {
                if (!_evaluator_enter(evaluator))
                {
                    return 0;
                }
                int64_t value = _evaluate_ternary_arms(evaluator, condition);
                _evaluator_leave(evaluator);
                return value;
            }
            return condition;
        }

        // Replaces "defined X" / "defined(X)" by 0/1, then expands macros, then evaluates.
        static bool _evaluate_condition(preprocessor_t *preprocessor, const char *text, uint32_t length, bool *result)
        {
            list_t<char> replaced = {};
            list_init(&replaced, preprocessor->compiler->allocator, length + 16);
            uint32_t index = 0;
            while (index < length && !_stopped(preprocessor))
            {
                if (_is_identifier_start(text[index]))
                {
                    uint32_t start = index;
                    while (index < length && _is_identifier_character(text[index]))
                    {
                        index++;
                    }
                    string_t identifier = {text + start, index - start};
                    if (string_equals(identifier, string("defined")))
                    {
                        while (index < length && _is_space(text[index]))
                        {
                            index++;
                        }
                        bool parenthesised = index < length && text[index] == '(';
                        if (parenthesised)
                        {
                            index++;
                        }
                        while (index < length && _is_space(text[index]))
                        {
                            index++;
                        }
                        uint32_t name_start = index;
                        while (index < length && _is_identifier_character(text[index]))
                        {
                            index++;
                        }
                        string_t name = {text + name_start, index - name_start};
                        while (index < length && _is_space(text[index]))
                        {
                            index++;
                        }
                        if (parenthesised)
                        {
                            if (index < length && text[index] == ')')
                            {
                                index++;
                            }
                            else
                            {
                                _preprocessor_error(preprocessor, name_start + 1, "expected ')' after defined(");
                                return false;
                            }
                        }
                        if (name.length == 0)
                        {
                            _preprocessor_error(preprocessor, name_start + 1, "expected a macro name after 'defined'");
                            return false;
                        }
                        _push_character(preprocessor, &replaced, _find_macro(preprocessor, name) ? '1' : '0');
                    }
                    else
                    {
                        _append(preprocessor, &replaced, identifier.data, identifier.length);
                    }
                    continue;
                }
                _push_character(preprocessor, &replaced, text[index]);
                index++;
            }

            list_t<char> expanded = {};
            list_init(&expanded, preprocessor->compiler->allocator, replaced.length + 16);
            bool in_comment = false;
            _expand(preprocessor, replaced.data, replaced.length, &expanded, nullptr, &in_comment);
            if (_stopped(preprocessor))
            {
                return false; // the condition's text is not whole: nothing is evaluated on it
            }

            // strip a trailing comment
            uint32_t expanded_length = expanded.length;
            for (uint32_t character_index = 0; character_index + 1 < expanded_length; character_index++)
            {
                if (expanded.data[character_index] == '/' && (expanded.data[character_index + 1] == '/' || expanded.data[character_index + 1] == '*'))
                {
                    expanded_length = character_index;
                    break;
                }
            }

            evaluator_t evaluator = {};
            evaluator.preprocessor = preprocessor;
            evaluator.text = expanded.data;
            evaluator.length = expanded_length;
            int64_t value = _evaluate_ternary(&evaluator);
            _skip_spaces(&evaluator);
            if (evaluator.too_deep)
            {
                _preprocessor_error(preprocessor, 1, "#if nested too deeply");
                return false;
            }
            if (evaluator.refused)
            {
                _preprocessor_error(preprocessor, 1, evaluator.refused);
                return false;
            }
            if (evaluator.failed || evaluator.index != evaluator.length)
            {
                _preprocessor_error(preprocessor, 1, "cannot evaluate #if expression");
                return false;
            }
            *result = value != 0;
            return true;
        }

        // ---- directives ------------------------------------------------------------

        static void _directive(preprocessor_t *preprocessor, const char *text, uint32_t length)
        {
            uint32_t index = 0;
            while (index < length && _is_space(text[index]))
            {
                index++;
            }
            index++; // '#'
            while (index < length && _is_space(text[index]))
            {
                index++;
            }
            uint32_t name_start = index;
            while (index < length && _is_identifier_character(text[index]))
            {
                index++;
            }
            string_t name = {text + name_start, index - name_start};
            while (index < length && _is_space(text[index]))
            {
                index++;
            }
            const char *rest = text + index;
            uint32_t rest_length = length - index;
            // trim trailing spaces and comments off the rest
            for (uint32_t character_index = 0; character_index + 1 < rest_length; character_index++)
            {
                if (rest[character_index] == '/' && (rest[character_index + 1] == '/' || rest[character_index + 1] == '*'))
                {
                    rest_length = character_index;
                    break;
                }
            }
            while (rest_length > 0 && _is_space(rest[rest_length - 1]))
            {
                rest_length--;
            }

            bool active = _is_active(preprocessor);

            if (string_equals(name, string("if")) || string_equals(name, string("ifdef")) || string_equals(name, string("ifndef")))
            {
                condition_t condition = {};
                condition.parent_active = active;
                bool value = false;
                if (active)
                {
                    if (string_equals(name, string("if")))
                    {
                        if (rest_length == 0)
                        {
                            _preprocessor_error(preprocessor, name_start + 1, "#if needs an expression");
                            return;
                        }
                        if (!_evaluate_condition(preprocessor, rest, rest_length, &value))
                        {
                            return;
                        }
                    }
                    else
                    {
                        string_t macro_name = {rest, rest_length};
                        if (macro_name.length == 0)
                        {
                            _preprocessor_error(preprocessor, name_start + 1, "expected a macro name");
                            return;
                        }
                        value = _find_macro(preprocessor, macro_name) != nullptr;
                        if (string_equals(name, string("ifndef")))
                        {
                            value = !value;
                        }
                    }
                }
                condition.active = active && value;
                condition.taken = condition.active;
                if (!list_push(&preprocessor->conditions, condition))
                {
                    _not_held(preprocessor);
                }
                return;
            }
            if (string_equals(name, string("elif")) || string_equals(name, string("else")))
            {
                if (preprocessor->conditions.length == 0)
                {
                    _preprocessor_error(preprocessor, name_start + 1, "#elif / #else without #if");
                    return;
                }
                condition_t *condition = list_last(&preprocessor->conditions);
                if (condition->seen_else)
                {
                    _preprocessor_error(preprocessor, name_start + 1, "#elif / #else after #else");
                    return;
                }
                if (string_equals(name, string("else")))
                {
                    condition->seen_else = true;
                    condition->active = condition->parent_active && !condition->taken;
                    condition->taken = true;
                    return;
                }
                bool value = false;
                if (condition->parent_active && !condition->taken)
                {
                    if (!_evaluate_condition(preprocessor, rest, rest_length, &value))
                    {
                        return;
                    }
                }
                condition->active = condition->parent_active && !condition->taken && value;
                if (condition->active)
                {
                    condition->taken = true;
                }
                return;
            }
            if (string_equals(name, string("endif")))
            {
                if (preprocessor->conditions.length == 0)
                {
                    _preprocessor_error(preprocessor, name_start + 1, "#endif without #if");
                    return;
                }
                list_pop(&preprocessor->conditions);
                return;
            }
            if (!active)
            {
                return;
            }
            if (string_equals(name, string("define")))
            {
                uint32_t macro_index = 0;
                while (macro_index < rest_length && _is_identifier_character(rest[macro_index]))
                {
                    macro_index++;
                }
                string_t macro_name = {rest, macro_index};
                if (macro_name.length == 0 || !_is_identifier_start(macro_name.data[0]))
                {
                    _preprocessor_error(preprocessor, name_start + 1, "#define needs a macro name");
                    return;
                }
                if (macro_index < rest_length && rest[macro_index] == '(')
                {
                    _preprocessor_error(preprocessor, name_start + 1, "function-like macros are not supported");
                    return;
                }
                while (macro_index < rest_length && _is_space(rest[macro_index]))
                {
                    macro_index++;
                }
                string_t value = {rest + macro_index, rest_length - macro_index};
                string_t interned_name = _intern(preprocessor->compiler, macro_name);
                string_t interned_value = _intern(preprocessor->compiler, value);
                if (!interned_name.data || !interned_value.data)
                {
                    _not_held(preprocessor); // said once by the compiler; the preprocess stops
                    return;
                }
                _define_macro(preprocessor, interned_name, interned_value);
                return;
            }
            if (string_equals(name, string("undef")))
            {
                string_t macro_name = {rest, rest_length};
                _undefine_macro(preprocessor, macro_name);
                return;
            }
            if (string_equals(name, string("error")))
            {
                char *message = string_format(preprocessor->compiler->allocator, "#error %.*s", (int)rest_length, rest);
                _preprocessor_error(preprocessor, name_start + 1, message);
                return;
            }
            if (string_equals(name, string("pragma")) || string_equals(name, string("version")))
            {
                return; // ignored, reserved for later
            }
            char *message = string_format(preprocessor->compiler->allocator, "unknown directive '#%.*s'", (int)name.length, name.data);
            _preprocessor_error(preprocessor, name_start + 1, message);
        }

        bool _preprocess(compiler_t *compiler, const char *source, const define_t *defines, uint32_t define_count)
        {
            // **The source is held to MAXIMUM_SHADER_TEXT_BYTES before anything reads it**: every length
            // below - a line's, a name's, the hint here - is then a uint32_t, and an int where a message prints it.
            size_t source_length = strlen(source);
            if (source_length > MAXIMUM_SHADER_TEXT_BYTES)
            {
                location_t location = {1, 1};
                _error(compiler, location, "the shader is larger than %u bytes", MAXIMUM_SHADER_TEXT_BYTES);
                return false;
            }
            preprocessor_t preprocessor = {};
            preprocessor.compiler = compiler;
            preprocessor.line = 1;
            list_init(&preprocessor.macros, compiler->allocator, 16 + define_count);
            list_init(&preprocessor.conditions, compiler->allocator, 8);
            list_init(&preprocessor.output, compiler->allocator, (uint32_t)source_length + 64);

            for (uint32_t define_index = 0; define_index < define_count; define_index++)
            {
                const define_t &define = defines[define_index];
                if (!define.name || !define.name[0])
                {
                    continue;
                }
                // **A define the compile call hands in is held as the source is**: its name and its value
                // are measured in size_t before either is interned - a length past 32 bits was narrowed to a different
                // define, and 2^32 - 1 asked _intern for no bytes and wrote past them. Refused by its words, its name cut.
                const char *value = define.value ? define.value : "1";
                size_t name_length = strlen(define.name);
                size_t value_length = strlen(value);
                if (name_length > MAXIMUM_SHADER_TEXT_BYTES || value_length > MAXIMUM_SHADER_TEXT_BYTES)
                {
                    location_t location = {1, 1};
                    _error(compiler, location, "the define '%.*s' is larger than %u bytes", (int)(name_length < 64 ? name_length : 64), define.name, MAXIMUM_SHADER_TEXT_BYTES);
                    return false;
                }
                string_t interned_name = _intern(compiler, {define.name, (uint32_t)name_length});
                string_t interned_value = _intern(compiler, {value, (uint32_t)value_length});
                if (!interned_name.data || !interned_value.data)
                {
                    return false; // refused, and said once by the compiler
                }
                _define_macro(&preprocessor, interned_name, interned_value);
                if (preprocessor.failed)
                {
                    return false; // past MAXIMUM_MACROS, or not held: said once, at 1:1
                }
            }
            // The target is the one thing predefined. A module is preprocessed once and then serves
            // every entry point in it, before any entry's stage is known, so nothing that varies by
            // stage may enter here: a stage's code is what its entry point reaches.
            _define_macro(&preprocessor, string(compiler->target == target_t::msl ? "PYCO_TARGET_MSL" : "PYCO_TARGET_HLSL"), string("1"));
            if (preprocessor.failed)
            {
                return false;
            }

            const char *cursor = source;
            for (;;)
            {
                const char *line_end = cursor;
                while (*line_end && *line_end != '\n')
                {
                    line_end++;
                }
                uint32_t line_length = (uint32_t)(line_end - cursor);

                bool is_directive = false;
                if (!preprocessor.in_block_comment)
                {
                    uint32_t first = 0;
                    while (first < line_length && _is_space(cursor[first]))
                    {
                        first++;
                    }
                    is_directive = first < line_length && cursor[first] == '#';
                }

                if (is_directive)
                {
                    _directive(&preprocessor, cursor, line_length);
                }
                else if (_is_active(&preprocessor))
                {
                    _expand(&preprocessor, cursor, line_length, &preprocessor.output, nullptr, &preprocessor.in_block_comment);
                }
                else if (preprocessor.in_block_comment)
                {
                    // keep tracking comment ends inside skipped regions
                    for (uint32_t character_index = 0; character_index + 1 < line_length; character_index++)
                    {
                        if (cursor[character_index] == '*' && cursor[character_index + 1] == '/')
                        {
                            preprocessor.in_block_comment = false;
                        }
                    }
                }

                if (preprocessor.failed)
                {
                    break;
                }
                if (*line_end == 0)
                {
                    break;
                }
                _push_character(&preprocessor, &preprocessor.output, '\n');
                cursor = line_end + 1;
                preprocessor.line++;
            }

            if (!preprocessor.failed && preprocessor.conditions.length != 0)
            {
                _preprocessor_error(&preprocessor, 1, "unterminated #if");
            }

            if (_stopped(&preprocessor))
            {
                return false; // too large or not held: what was made is not the shader's whole text, and nothing reads it
            }
            _push_terminator(&preprocessor);
            if (preprocessor.not_held)
            {
                return false;
            }
            compiler->source = preprocessor.output.data;
            compiler->source_length = preprocessor.output.length - 1;
            return !preprocessor.failed;
        }
    } // namespace shaders
} // namespace pyco
