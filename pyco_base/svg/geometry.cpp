// geometry.cpp - the number-shaped halves of SVG: path data, transform lists, lengths.
//
// SVG's number syntax is not C's. "10.5.5" is two numbers, "1-2" is two numbers, and an arc
// command's two flags are single characters that need no separator at all ("a1 1 0 011 1").
// So the extent of every number is scanned against SVG's own grammar and only the exact
// slice handed to string_to_float64 - which is C-locale, because a file always writes '.'
// however the machine running the compiler is configured.

#include "internal.h"
#include <math.h>

namespace pyco
{
    namespace svg
    {
        scanner_t _scanner(const attribute_t &attribute)
        {
            return {attribute.value.data, attribute.value.length, 0};
        }

        bool _at_end(const scanner_t &scanner)
        {
            return scanner.offset >= scanner.length;
        }

        static bool _is_space(char character)
        {
            return character == ' ' || character == '\t' || character == '\r' || character == '\n' || character == '\f';
        }

        static bool _is_digit(char character)
        {
            return character >= '0' && character <= '9';
        }

        void _skip_separators(scanner_t *scanner)
        {
            while (scanner->offset < scanner->length &&
                   (_is_space(scanner->text[scanner->offset]) || scanner->text[scanner->offset] == ','))
            {
                scanner->offset++;
            }
        }

        // A diagnostic points at the character inside the attribute's value, not just at the
        // attribute: a `d` with one bad number in eighty is otherwise a needle in a haystack.
        static uint32_t _column_in(const attribute_t &attribute, const scanner_t &scanner)
        {
            return attribute.column + scanner.offset;
        }

        bool _read_number(scanner_t *scanner, float32_t *value)
        {
            _skip_separators(scanner);
            uint32_t start = scanner->offset;
            if (scanner->offset < scanner->length && (scanner->text[scanner->offset] == '+' || scanner->text[scanner->offset] == '-'))
            {
                scanner->offset++;
            }
            bool digits = false;
            while (scanner->offset < scanner->length && _is_digit(scanner->text[scanner->offset]))
            {
                scanner->offset++;
                digits = true;
            }
            if (scanner->offset < scanner->length && scanner->text[scanner->offset] == '.')
            {
                scanner->offset++;
                while (scanner->offset < scanner->length && _is_digit(scanner->text[scanner->offset]))
                {
                    scanner->offset++;
                    digits = true;
                }
            }
            if (!digits)
            {
                scanner->offset = start;
                return false;
            }
            if (scanner->offset < scanner->length && (scanner->text[scanner->offset] == 'e' || scanner->text[scanner->offset] == 'E'))
            {
                // An 'e' that is not followed by an exponent belongs to whatever comes next
                // (a unit, say), so the scan backs out of it rather than failing the number.
                uint32_t before_exponent = scanner->offset;
                scanner->offset++;
                if (scanner->offset < scanner->length && (scanner->text[scanner->offset] == '+' || scanner->text[scanner->offset] == '-'))
                {
                    scanner->offset++;
                }
                bool exponent_digits = false;
                while (scanner->offset < scanner->length && _is_digit(scanner->text[scanner->offset]))
                {
                    scanner->offset++;
                    exponent_digits = true;
                }
                if (!exponent_digits)
                {
                    scanner->offset = before_exponent;
                }
            }

            uint32_t length = scanner->offset - start;
            if (length >= MAXIMUM_NUMBER)
            {
                scanner->offset = start;
                return false;
            }
            char buffer[MAXIMUM_NUMBER];
            memcpy(buffer, scanner->text + start, length);
            buffer[length] = 0;
            float32_t parsed = 0.0f;
            if (!string_to_float32(buffer, &parsed))
            {
                scanner->offset = start;
                return false;
            }
            if (value)
            {
                *value = parsed;
            }
            return true;
        }

        bool _read_flag(scanner_t *scanner, bool *value)
        {
            _skip_separators(scanner);
            if (scanner->offset >= scanner->length)
            {
                return false;
            }
            char character = scanner->text[scanner->offset];
            if (character != '0' && character != '1')
            {
                return false;
            }
            scanner->offset++;
            if (value)
            {
                *value = character == '1';
            }
            return true;
        }

        bool _parse_number_list(parser_t *parser, const attribute_t &attribute, float32_t *values, uint32_t capacity, uint32_t *count)
        {
            scanner_t scanner = _scanner(attribute);
            uint32_t found = 0;
            for (;;)
            {
                _skip_separators(&scanner);
                if (_at_end(scanner))
                {
                    break;
                }
                float32_t value = 0.0f;
                if (!_read_number(&scanner, &value))
                {
                    _error(parser, attribute.line, _column_in(attribute, scanner), "'%.*s': expected a number",
                           (int)attribute.name.length, attribute.name.data);
                    return false;
                }
                if (found >= capacity)
                {
                    _error(parser, attribute.line, _column_in(attribute, scanner), "'%.*s': more than %u numbers",
                           (int)attribute.name.length, attribute.name.data, capacity);
                    return false;
                }
                values[found++] = value;
            }
            *count = found;
            return true;
        }

        bool _parse_length(parser_t *parser, const attribute_t &attribute, float32_t *value)
        {
            scanner_t scanner = _scanner(attribute);
            float32_t number = 0.0f;
            if (!_read_number(&scanner, &number))
            {
                _error(parser, attribute.line, attribute.column, "'%.*s': expected a length",
                       (int)attribute.name.length, attribute.name.data);
                return false;
            }
            string_t unit = {scanner.text + scanner.offset, scanner.length - scanner.offset};
            while (unit.length > 0 && _is_space(unit.data[unit.length - 1]))
            {
                unit.length--;
            }
            // CSS absolute units against the reference 96 dpi pixel. Relative ones (em, ex,
            // rem, %) are refused rather than guessed: they measure against a font or a
            // viewport that a figure, which is resolution-independent by design, has none of.
            float32_t scale = 1.0f;
            if (unit.length == 0 || string_equals(unit, string("px")))
            {
                scale = 1.0f;
            }
            else if (string_equals(unit, string("pt")))
            {
                scale = 96.0f / 72.0f;
            }
            else if (string_equals(unit, string("pc")))
            {
                scale = 16.0f;
            }
            else if (string_equals(unit, string("in")))
            {
                scale = 96.0f;
            }
            else if (string_equals(unit, string("cm")))
            {
                scale = 96.0f / 2.54f;
            }
            else if (string_equals(unit, string("mm")))
            {
                scale = 96.0f / 25.4f;
            }
            else
            {
                _error(parser, attribute.line, _column_in(attribute, scanner), "'%.*s': unit '%.*s' is not absolute; use px, pt, pc, in, cm, mm or no unit",
                       (int)attribute.name.length, attribute.name.data, (int)unit.length, unit.data);
                return false;
            }
            *value = number * scale;
            return true;
        }

        // ---- transform lists ----------------------------------------------------------------

        bool _parse_transform(parser_t *parser, const attribute_t &attribute, shapes::transform_t *transform)
        {
            shapes::transform_t result = shapes::transform_identity();
            scanner_t scanner = _scanner(attribute);
            for (;;)
            {
                _skip_separators(&scanner);
                if (_at_end(scanner))
                {
                    break;
                }
                uint32_t name_start = scanner.offset;
                while (scanner.offset < scanner.length &&
                       ((scanner.text[scanner.offset] >= 'a' && scanner.text[scanner.offset] <= 'z') ||
                        (scanner.text[scanner.offset] >= 'A' && scanner.text[scanner.offset] <= 'Z')))
                {
                    scanner.offset++;
                }
                string_t name = {scanner.text + name_start, scanner.offset - name_start};
                _skip_separators(&scanner);
                if (name.length == 0 || scanner.offset >= scanner.length || scanner.text[scanner.offset] != '(')
                {
                    _error(parser, attribute.line, _column_in(attribute, scanner), "transform: expected a function like translate(...)");
                    return false;
                }
                scanner.offset++;

                float32_t arguments[6] = {};
                uint32_t argument_count = 0;
                for (;;)
                {
                    _skip_separators(&scanner);
                    if (scanner.offset < scanner.length && scanner.text[scanner.offset] == ')')
                    {
                        scanner.offset++;
                        break;
                    }
                    if (argument_count >= PYCO_COUNT_OF(arguments))
                    {
                        _error(parser, attribute.line, _column_in(attribute, scanner), "transform: '%.*s' takes at most %u numbers",
                               (int)name.length, name.data, (uint32_t)PYCO_COUNT_OF(arguments));
                        return false;
                    }
                    if (!_read_number(&scanner, &arguments[argument_count]))
                    {
                        _error(parser, attribute.line, _column_in(attribute, scanner), "transform: expected a number or ')' in '%.*s'",
                               (int)name.length, name.data);
                        return false;
                    }
                    argument_count++;
                }

                shapes::transform_t step = shapes::transform_identity();
                if (string_equals(name, string("matrix")) && argument_count == 6)
                {
                    step = {arguments[0], arguments[1], arguments[2], arguments[3], arguments[4], arguments[5]};
                }
                else if (string_equals(name, string("translate")) && (argument_count == 1 || argument_count == 2))
                {
                    step = shapes::transform_translate({arguments[0], argument_count == 2 ? arguments[1] : 0.0f});
                }
                else if (string_equals(name, string("scale")) && (argument_count == 1 || argument_count == 2))
                {
                    step = shapes::transform_scale({arguments[0], argument_count == 2 ? arguments[1] : arguments[0]});
                }
                else if (string_equals(name, string("rotate")) && (argument_count == 1 || argument_count == 3))
                {
                    shapes::transform_t rotation = shapes::transform_rotate(radians(arguments[0]));
                    if (argument_count == 3)
                    {
                        // Around a point: to the origin, turn, and back.
                        vector2_t center = {arguments[1], arguments[2]};
                        step = shapes::transform_multiply(shapes::transform_translate({-center.x, -center.y}),
                                                          shapes::transform_multiply(rotation, shapes::transform_translate(center)));
                    }
                    else
                    {
                        step = rotation;
                    }
                }
                else if (string_equals(name, string("skewX")) && argument_count == 1)
                {
                    step = {1, 0, tanf(radians(arguments[0])), 1, 0, 0};
                }
                else if (string_equals(name, string("skewY")) && argument_count == 1)
                {
                    step = {1, tanf(radians(arguments[0])), 0, 1, 0, 0};
                }
                else
                {
                    _error(parser, attribute.line, _column_in(attribute, scanner),
                           "transform: '%.*s' with %u number(s) is not one of matrix(6), translate(1-2), scale(1-2), rotate(1 or 3), skewX(1), skewY(1)",
                           (int)name.length, name.data, argument_count);
                    return false;
                }
                // Leftmost is outermost in SVG, so each new function applies before what has
                // been accumulated so far.
                result = shapes::transform_multiply(step, result);
            }
            *transform = result;
            return true;
        }

        // ---- path data -------------------------------------------------------------------

        struct _path_state_t
        {
            vector2_t position;      // current point, absolute
            vector2_t subpath_start; // where the current subpath began
            vector2_t last_control;  // the second control of the last cubic / the control of the last quadratic
            bool after_cubic;        // for S: reflect only if the previous command was a cubic
            bool after_quadratic;    // for T
        };

        // The reflection a smooth command uses: the previous control mirrored through the
        // current point, or the current point itself when there is nothing to mirror.
        static vector2_t _reflect(const _path_state_t &state, bool eligible)
        {
            if (!eligible)
            {
                return state.position;
            }
            return {2.0f * state.position.x - state.last_control.x, 2.0f * state.position.y - state.last_control.y};
        }

        bool _parse_path_data(parser_t *parser, const attribute_t &attribute, shapes::path_t *path)
        {
            scanner_t scanner = _scanner(attribute);
            _path_state_t state = {};
            char command = 0;
            bool started = false;
            bool after_close = false;

            for (;;)
            {
                _skip_separators(&scanner);
                if (_at_end(scanner))
                {
                    break;
                }
                char character = scanner.text[scanner.offset];
                bool is_command = (character >= 'A' && character <= 'Z') || (character >= 'a' && character <= 'z');
                if (is_command)
                {
                    command = character;
                    scanner.offset++;
                }
                else if (command == 0)
                {
                    _error(parser, attribute.line, _column_in(attribute, scanner), "d: expected a command letter, found '%c'", character);
                    return false;
                }
                else if (command == 'M')
                {
                    command = 'L'; // repeated coordinates after a moveto are implicit linetos
                }
                else if (command == 'm')
                {
                    command = 'l';
                }
                else if (command == 'Z' || command == 'z')
                {
                    _error(parser, attribute.line, _column_in(attribute, scanner), "d: closepath takes no numbers");
                    return false;
                }

                bool relative = command >= 'a' && command <= 'z';
                char upper = relative ? (char)(command - 'a' + 'A') : command;
                if (upper != 'M' && upper != 'Z' && !started)
                {
                    _error(parser, attribute.line, _column_in(attribute, scanner), "d: '%c' before any moveto", command);
                    return false;
                }
                vector2_t origin = relative ? state.position : vector2_t{0, 0};

                // "If a closepath is followed immediately by any other command, then the next
                // subpath starts at the same initial point as the current subpath." Written
                // out as a real moveto so every subpath in the result begins with one.
                if (after_close && upper != 'M' && upper != 'Z')
                {
                    shapes::move_to(path, state.subpath_start);
                    state.position = state.subpath_start;
                    origin = relative ? state.position : vector2_t{0, 0};
                }
                after_close = false;

                float32_t numbers[7] = {};
                uint32_t needed = 0;
                switch (upper)
                {
                case 'M':
                case 'L':
                case 'T':
                    needed = 2;
                    break;
                case 'H':
                case 'V':
                    needed = 1;
                    break;
                case 'C':
                    needed = 6;
                    break;
                case 'S':
                case 'Q':
                    needed = 4;
                    break;
                case 'A':
                    needed = 7;
                    break;
                case 'Z':
                    needed = 0;
                    break;
                default:
                {
                    _error(parser, attribute.line, _column_in(attribute, scanner) - 1, "d: unknown command '%c'", command);
                    return false;
                }
                }

                if (upper == 'A')
                {
                    // The flags are single characters and may run into their neighbours, so
                    // they cannot go through the number scanner.
                    bool large_arc = false;
                    bool sweep = false;
                    if (!_read_number(&scanner, &numbers[0]) || !_read_number(&scanner, &numbers[1]) || !_read_number(&scanner, &numbers[2]) ||
                        !_read_flag(&scanner, &large_arc) || !_read_flag(&scanner, &sweep) ||
                        !_read_number(&scanner, &numbers[5]) || !_read_number(&scanner, &numbers[6]))
                    {
                        _error(parser, attribute.line, _column_in(attribute, scanner),
                               "d: arc takes rx ry rotation large-arc-flag sweep-flag x y, and the two flags must be 0 or 1");
                        return false;
                    }
                    vector2_t end = {origin.x + numbers[5], origin.y + numbers[6]};
                    shapes::arc_to(path, {numbers[0], numbers[1]}, radians(numbers[2]), large_arc, sweep, end);
                    state.position = end;
                    state.after_cubic = false;
                    state.after_quadratic = false;
                    continue;
                }

                for (uint32_t index = 0; index < needed; ++index)
                {
                    if (!_read_number(&scanner, &numbers[index]))
                    {
                        _error(parser, attribute.line, _column_in(attribute, scanner), "d: '%c' takes %u number(s)", command, needed);
                        return false;
                    }
                }

                switch (upper)
                {
                case 'M':
                {
                    vector2_t point = {origin.x + numbers[0], origin.y + numbers[1]};
                    shapes::move_to(path, point);
                    state.position = point;
                    state.subpath_start = point;
                    started = true;
                    state.after_cubic = false;
                    state.after_quadratic = false;
                    break;
                }
                case 'L':
                {
                    vector2_t point = {origin.x + numbers[0], origin.y + numbers[1]};
                    shapes::line_to(path, point);
                    state.position = point;
                    state.after_cubic = false;
                    state.after_quadratic = false;
                    break;
                }
                case 'H':
                {
                    vector2_t point = {origin.x + numbers[0], state.position.y};
                    shapes::line_to(path, point);
                    state.position = point;
                    state.after_cubic = false;
                    state.after_quadratic = false;
                    break;
                }
                case 'V':
                {
                    vector2_t point = {state.position.x, origin.y + numbers[0]};
                    shapes::line_to(path, point);
                    state.position = point;
                    state.after_cubic = false;
                    state.after_quadratic = false;
                    break;
                }
                case 'C':
                {
                    vector2_t first = {origin.x + numbers[0], origin.y + numbers[1]};
                    vector2_t second = {origin.x + numbers[2], origin.y + numbers[3]};
                    vector2_t end = {origin.x + numbers[4], origin.y + numbers[5]};
                    shapes::cubic_to(path, first, second, end);
                    state.position = end;
                    state.last_control = second;
                    state.after_cubic = true;
                    state.after_quadratic = false;
                    break;
                }
                case 'S':
                {
                    vector2_t first = _reflect(state, state.after_cubic);
                    vector2_t second = {origin.x + numbers[0], origin.y + numbers[1]};
                    vector2_t end = {origin.x + numbers[2], origin.y + numbers[3]};
                    shapes::cubic_to(path, first, second, end);
                    state.position = end;
                    state.last_control = second;
                    state.after_cubic = true;
                    state.after_quadratic = false;
                    break;
                }
                case 'Q':
                {
                    vector2_t control = {origin.x + numbers[0], origin.y + numbers[1]};
                    vector2_t end = {origin.x + numbers[2], origin.y + numbers[3]};
                    shapes::quadratic_to(path, control, end);
                    state.position = end;
                    state.last_control = control;
                    state.after_cubic = false;
                    state.after_quadratic = true;
                    break;
                }
                case 'T':
                {
                    vector2_t control = _reflect(state, state.after_quadratic);
                    vector2_t end = {origin.x + numbers[0], origin.y + numbers[1]};
                    shapes::quadratic_to(path, control, end);
                    state.position = end;
                    state.last_control = control;
                    state.after_cubic = false;
                    state.after_quadratic = true;
                    break;
                }
                case 'Z':
                {
                    shapes::close(path);
                    after_close = true;
                    state.position = state.subpath_start;
                    state.after_cubic = false;
                    state.after_quadratic = false;
                    break;
                }
                default:
                {
                    break;
                }
                }
            }
            return true;
        }
    } // namespace svg
} // namespace pyco
