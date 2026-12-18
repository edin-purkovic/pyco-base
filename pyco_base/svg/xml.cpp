// xml.cpp - the XML subset an SVG file is written in.
//
// A pull reader, not a DOM: the walk in svg.cpp is depth-first and carries inherited
// presentation state down with it, so nothing is gained by materialising a tree first, and
// a compiler run over thousands of files keeps its allocations to the arena.
//
// What is understood: elements, attributes in either quote, self-closing tags, comments,
// the XML declaration, DOCTYPE, CDATA and the five predefined entities plus numeric
// references. Text content is skipped - no element in the supported subset draws any.

#include "internal.h"
#include <stdio.h>

namespace pyco
{
    namespace svg
    {
        uint32_t _column_at(const parser_t &parser, size_t offset)
        {
            return (uint32_t)(offset - parser.line_offset) + 1;
        }

        // The line is made at its length in the messages: the name in front of the words is the file's path,
        // of any length, and a fixed buffer cut the words after a long one.
        static void _error_variadic(parser_t *parser, uint32_t line, uint32_t column, const char *format, va_list arguments)
        {
            parser->error_count++;
            va_list measure;
            va_copy(measure, arguments);
            int words = vsnprintf(nullptr, 0, format, measure);
            va_end(measure);
            int place = snprintf(nullptr, 0, "%s:%u:%u: error: ", parser->name, line, column);
            if (words < 0 || place < 0)
            {
                return;
            }
            // **The line, its '\n' and a terminator, their room asked together**: the sum in 64 bits,
            // so a line's length never wraps it. The messages are 0-terminated at every append - the terminator in the
            // room past their length - so they are whole however a later room goes.
            uint32_t at = parser->messages.length;
            uint64_t room = (uint64_t)place + (uint64_t)words + 2;
            if (room > UINT32_MAX || !list_reserve_more(&parser->messages, (uint32_t)room) || !list_resize(&parser->messages, at + (uint32_t)room - 1))
            {
                return; // refused: the count says an error was had, the messages as they were
            }
            char *out = parser->messages.data + at;
            snprintf(out, (size_t)place + 1, "%s:%u:%u: error: ", parser->name, line, column);
            vsnprintf(out + place, (size_t)words + 1, format, arguments); // its terminator lands where the '\n' goes
            out[place + words] = '\n';
            out[place + words + 1] = 0;
        }

        void _error(parser_t *parser, uint32_t line, uint32_t column, const char *format, ...)
        {
            va_list arguments;
            va_start(arguments, format);
            _error_variadic(parser, line, column, format, arguments);
            va_end(arguments);
        }

        void _error_at(parser_t *parser, const attribute_t &attribute, const char *format, ...)
        {
            va_list arguments;
            va_start(arguments, format);
            _error_variadic(parser, attribute.line, attribute.column, format, arguments);
            va_end(arguments);
        }

        const attribute_t *_find_attribute(const element_t &element, const char *name)
        {
            string_t wanted = string(name);
            for (uint32_t index = 0; index < element.attribute_count; ++index)
            {
                if (string_equals(element.attributes[index].name, wanted))
                {
                    return &element.attributes[index];
                }
            }
            return nullptr;
        }

        // ---- character classes -----------------------------------------------------------

        static bool _is_space(char character)
        {
            return character == ' ' || character == '\t' || character == '\r' || character == '\n' || character == '\f';
        }

        // XML's Name is far wider than this, but every name in the SVG subset is ASCII. A
        // name with anything else in it reaches the "unknown element" error, which says
        // something useful, rather than being mis-split here.
        static bool _is_name_start(char character)
        {
            return (character >= 'a' && character <= 'z') || (character >= 'A' && character <= 'Z') || character == '_' || character == ':';
        }

        static bool _is_name(char character)
        {
            return _is_name_start(character) || (character >= '0' && character <= '9') || character == '-' || character == '.';
        }

        static void _advance(parser_t *parser)
        {
            if (parser->text[parser->offset] == '\n')
            {
                parser->line++;
                parser->line_offset = parser->offset + 1;
            }
            parser->offset++;
        }

        static void _skip_space(parser_t *parser)
        {
            while (parser->offset < parser->length && _is_space(parser->text[parser->offset]))
            {
                _advance(parser);
            }
        }

        // Consumes to just past `terminator`. False means the document ended inside the
        // construct, which is worth its own message: an unterminated comment swallows the
        // rest of the file and every later error would be a lie.
        static bool _skip_until(parser_t *parser, const char *terminator)
        {
            size_t terminator_length = strlen(terminator);
            while (parser->offset + terminator_length <= parser->length)
            {
                if (memcmp(parser->text + parser->offset, terminator, terminator_length) == 0)
                {
                    for (size_t index = 0; index < terminator_length; ++index)
                    {
                        _advance(parser);
                    }
                    return true;
                }
                _advance(parser);
            }
            while (parser->offset < parser->length)
            {
                _advance(parser);
            }
            return false;
        }

        static string_t _read_name(parser_t *parser)
        {
            size_t start = parser->offset;
            if (parser->offset < parser->length && _is_name_start(parser->text[parser->offset]))
            {
                _advance(parser);
                while (parser->offset < parser->length && _is_name(parser->text[parser->offset]))
                {
                    _advance(parser);
                }
            }
            return {parser->text + start, (uint32_t)(parser->offset - start)};
        }

        // ---- entities ---------------------------------------------------------------------

        // A decoded value's character, its answer asked: a refused push is the value's room refused.
        static void _push_decoded(list_t<char> *decoded, char character, bool *held)
        {
            if (*held && !list_push(decoded, character))
            {
                *held = false;
            }
        }

        // Only decodes when there is something to decode, so the common case keeps pointing
        // straight into the source text and costs nothing.
        static string_t _decode_value(parser_t *parser, const char *start, uint32_t length, uint32_t line, uint32_t column)
        {
            bool has_entity = false;
            for (uint32_t index = 0; index < length; ++index)
            {
                if (start[index] == '&')
                {
                    has_entity = true;
                    break;
                }
            }
            if (!has_entity)
            {
                return {start, length};
            }

            // On the result's arena, which svg::free releases in one go: a decoded value has
            // to outlive the element that carried it but not the result, and threading a
            // free through every early exit of the walk would be the alternative.
            // **Every character goes in by a push whose answer is asked**: the room is asked up front for
            // the source's length - a uint32_t, no `+ 1` to wrap - and a push past it grows the list, never writes past
            // it. A refused room fails the parse by its words, and the value is empty.
            list_t<char> decoded = {};
            list_init(&decoded, parser->arena);
            bool held = list_reserve(&decoded, length);
            for (uint32_t index = 0; index < length;)
            {
                if (start[index] != '&')
                {
                    _push_decoded(&decoded, start[index++], &held);
                    continue;
                }
                uint32_t semicolon = index + 1;
                while (semicolon < length && start[semicolon] != ';' && semicolon - index < 12)
                {
                    semicolon++;
                }
                if (semicolon >= length || start[semicolon] != ';')
                {
                    _error(parser, line, column, "unterminated entity reference");
                    _push_decoded(&decoded, start[index++], &held);
                    continue;
                }
                string_t name = {start + index + 1, semicolon - index - 1};
                if (string_equals(name, string("amp")))
                {
                    _push_decoded(&decoded, '&', &held);
                }
                else if (string_equals(name, string("lt")))
                {
                    _push_decoded(&decoded, '<', &held);
                }
                else if (string_equals(name, string("gt")))
                {
                    _push_decoded(&decoded, '>', &held);
                }
                else if (string_equals(name, string("quot")))
                {
                    _push_decoded(&decoded, '"', &held);
                }
                else if (string_equals(name, string("apos")))
                {
                    _push_decoded(&decoded, '\'', &held);
                }
                else if (name.length >= 2 && name.data[0] == '#')
                {
                    uint32_t code_point = 0;
                    bool hexadecimal = name.data[1] == 'x' || name.data[1] == 'X';
                    bool valid = name.length > (hexadecimal ? 2u : 1u);
                    for (uint32_t digit = hexadecimal ? 2 : 1; digit < name.length && valid; ++digit)
                    {
                        char character = name.data[digit];
                        uint32_t value = 0;
                        if (character >= '0' && character <= '9')
                        {
                            value = (uint32_t)(character - '0');
                        }
                        else if (hexadecimal && character >= 'a' && character <= 'f')
                        {
                            value = (uint32_t)(character - 'a') + 10;
                        }
                        else if (hexadecimal && character >= 'A' && character <= 'F')
                        {
                            value = (uint32_t)(character - 'A') + 10;
                        }
                        else
                        {
                            valid = false;
                            break;
                        }
                        code_point = code_point * (hexadecimal ? 16u : 10u) + value;
                    }
                    if (!valid || code_point > 0x10FFFF)
                    {
                        _error(parser, line, column, "malformed character reference");
                    }
                    else if (code_point < 0x80) // everything the subset cares about is ASCII
                    {
                        _push_decoded(&decoded, (char)code_point, &held);
                    }
                    else
                    {
                        _error(parser, line, column, "character reference &#%u; is outside ASCII; pyco base's SVG subset has no text", code_point);
                    }
                }
                else
                {
                    _error(parser, line, column, "unknown entity '&%.*s;'", (int)name.length, name.data);
                }
                index = semicolon + 1;
            }
            _push_decoded(&decoded, (char)0, &held);
            if (!held)
            {
                _error(parser, line, column, "the room for an attribute's decoded text of %u byte(s) was refused", length);
                return {};
            }
            return {decoded.data, decoded.length - 1};
        }

        // ---- nodes --------------------------------------------------------------------------

        bool _read_node(parser_t *parser, node_t *node, element_t *element)
        {
            *node = node_t::end;
            *element = {};

            for (;;)
            {
                // Text between tags. No element in the subset draws any, so it is skipped
                // rather than reported: whitespace and indentation are text too.
                while (parser->offset < parser->length && parser->text[parser->offset] != '<')
                {
                    _advance(parser);
                }
                if (parser->offset >= parser->length)
                {
                    return true; // node stays `end`
                }

                size_t tag_offset = parser->offset;
                uint32_t tag_line = parser->line;
                uint32_t tag_column = _column_at(*parser, tag_offset);
                _advance(parser); // '<'

                if (parser->offset < parser->length && parser->text[parser->offset] == '!')
                {
                    if (parser->offset + 3 <= parser->length && memcmp(parser->text + parser->offset, "!--", 3) == 0)
                    {
                        if (!_skip_until(parser, "-->"))
                        {
                            _error(parser, tag_line, tag_column, "unterminated comment");
                            return false;
                        }
                        continue;
                    }
                    if (parser->offset + 8 <= parser->length && memcmp(parser->text + parser->offset, "![CDATA[", 8) == 0)
                    {
                        if (!_skip_until(parser, "]]>"))
                        {
                            _error(parser, tag_line, tag_column, "unterminated CDATA section");
                            return false;
                        }
                        continue;
                    }
                    // DOCTYPE and anything else declaration-shaped. Internal subsets carry
                    // nested brackets, so those are tracked rather than stopping at the
                    // first '>'.
                    uint32_t depth = 0;
                    bool closed = false;
                    while (parser->offset < parser->length)
                    {
                        char character = parser->text[parser->offset];
                        if (character == '[')
                        {
                            depth++;
                        }
                        else if (character == ']' && depth > 0)
                        {
                            depth--;
                        }
                        else if (character == '>' && depth == 0)
                        {
                            _advance(parser);
                            closed = true;
                            break;
                        }
                        _advance(parser);
                    }
                    if (!closed)
                    {
                        _error(parser, tag_line, tag_column, "unterminated declaration");
                        return false;
                    }
                    continue;
                }

                if (parser->offset < parser->length && parser->text[parser->offset] == '?')
                {
                    if (!_skip_until(parser, "?>"))
                    {
                        _error(parser, tag_line, tag_column, "unterminated processing instruction");
                        return false;
                    }
                    continue;
                }

                bool closing = parser->offset < parser->length && parser->text[parser->offset] == '/';
                if (closing)
                {
                    _advance(parser);
                }

                element->line = tag_line;
                element->column = tag_column;
                element->name = _read_name(parser);
                if (element->name.length == 0)
                {
                    _error(parser, tag_line, tag_column, "expected an element name after '<'");
                    return false;
                }

                if (closing)
                {
                    _skip_space(parser);
                    if (parser->offset >= parser->length || parser->text[parser->offset] != '>')
                    {
                        _error(parser, parser->line, _column_at(*parser, parser->offset), "expected '>' to end </%.*s>",
                               (int)element->name.length, element->name.data);
                        return false;
                    }
                    _advance(parser);
                    *node = node_t::close;
                    return true;
                }

                for (;;)
                {
                    _skip_space(parser);
                    if (parser->offset >= parser->length)
                    {
                        _error(parser, tag_line, tag_column, "unterminated <%.*s>", (int)element->name.length, element->name.data);
                        return false;
                    }
                    char character = parser->text[parser->offset];
                    if (character == '>')
                    {
                        _advance(parser);
                        break;
                    }
                    if (character == '/')
                    {
                        _advance(parser);
                        if (parser->offset >= parser->length || parser->text[parser->offset] != '>')
                        {
                            _error(parser, parser->line, _column_at(*parser, parser->offset), "expected '>' after '/'");
                            return false;
                        }
                        _advance(parser);
                        element->self_closing = true;
                        break;
                    }
                    if (!_is_name_start(character))
                    {
                        _error(parser, parser->line, _column_at(*parser, parser->offset),
                               "expected an attribute name in <%.*s>, found '%c'", (int)element->name.length, element->name.data, character);
                        return false;
                    }

                    uint32_t name_line = parser->line;
                    uint32_t name_column = _column_at(*parser, parser->offset);
                    string_t name = _read_name(parser);
                    _skip_space(parser);
                    if (parser->offset >= parser->length || parser->text[parser->offset] != '=')
                    {
                        _error(parser, name_line, name_column, "attribute '%.*s' has no value", (int)name.length, name.data);
                        return false;
                    }
                    _advance(parser);
                    _skip_space(parser);
                    if (parser->offset >= parser->length || (parser->text[parser->offset] != '"' && parser->text[parser->offset] != '\''))
                    {
                        _error(parser, parser->line, _column_at(*parser, parser->offset),
                               "attribute '%.*s' must be quoted", (int)name.length, name.data);
                        return false;
                    }
                    char quote = parser->text[parser->offset];
                    _advance(parser);
                    size_t value_offset = parser->offset;
                    uint32_t value_line = parser->line;
                    uint32_t value_column = _column_at(*parser, value_offset);
                    while (parser->offset < parser->length && parser->text[parser->offset] != quote)
                    {
                        _advance(parser);
                    }
                    if (parser->offset >= parser->length)
                    {
                        _error(parser, value_line, value_column, "unterminated value for attribute '%.*s'", (int)name.length, name.data);
                        return false;
                    }
                    uint32_t value_length = (uint32_t)(parser->offset - value_offset);
                    _advance(parser); // the closing quote

                    if (element->attribute_count >= MAXIMUM_ATTRIBUTES)
                    {
                        _error(parser, tag_line, tag_column, "<%.*s> has more than %u attributes",
                               (int)element->name.length, element->name.data, MAXIMUM_ATTRIBUTES);
                        return false;
                    }
                    attribute_t *attribute = &element->attributes[element->attribute_count++];
                    attribute->name = name;
                    attribute->value = _decode_value(parser, parser->text + value_offset, value_length, value_line, value_column);
                    attribute->line = value_line;
                    attribute->column = value_column;
                }

                *node = node_t::open;
                return true;
            }
        }

        bool _skip_children(parser_t *parser, const element_t &element)
        {
            if (element.self_closing)
            {
                return true;
            }
            uint32_t depth = 1;
            while (depth > 0)
            {
                node_t node = node_t::end;
                element_t child = {};
                if (!_read_node(parser, &node, &child))
                {
                    return false;
                }
                if (node == node_t::end)
                {
                    _error(parser, element.line, element.column, "<%.*s> is never closed",
                           (int)element.name.length, element.name.data);
                    return false;
                }
                if (node == node_t::open && !child.self_closing)
                {
                    depth++;
                }
                else if (node == node_t::close)
                {
                    depth--;
                }
            }
            return true;
        }
    } // namespace svg
} // namespace pyco
