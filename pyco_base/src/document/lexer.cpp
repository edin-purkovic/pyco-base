// lexer.cpp - the lexical layer every other stage is built on: what a character is, the spans
// over a line, the escapes both ways, one token out of a value, and where a message points.

#include "internal.h"

namespace pyco
{
    namespace document
    {
        // ---- characters and spans ----------------------------------------------------------

        bool _is_space(char character) { return character == ' ' || character == '\t'; }
        bool _is_digit(char character) { return character >= '0' && character <= '9'; }
        static bool _is_hex_digit(char character)
        {
            return _is_digit(character) || (character >= 'a' && character <= 'f') || (character >= 'A' && character <= 'F');
        }
        static bool _is_identifier_start(char character)
        {
            return (character >= 'a' && character <= 'z') || (character >= 'A' && character <= 'Z') || character == '_';
        }
        bool _is_identifier_character(char character) { return _is_identifier_start(character) || _is_digit(character); }

        string_t _span(const char *start, const char *end) { return {start, (uint32_t)(end - start)}; }

        string_t _trim(string_t text)
        {
            const char *start = text.data;
            const char *end = text.data + text.length;
            while (start < end && _is_space(*start))
            {
                start++;
            }
            while (end > start && _is_space(end[-1]))
            {
                end--;
            }
            return _span(start, end);
        }

        bool _is_identifier(string_t text)
        {
            if (text.length == 0 || !_is_identifier_start(text.data[0]))
            {
                return false;
            }
            for (uint32_t character_index = 1; character_index < text.length; character_index++)
            {
                if (!_is_identifier_character(text.data[character_index]))
                {
                    return false;
                }
            }
            return true;
        }

        // [-+]? ( inf | nan | 0x hex+ | digits+ ( . digits+ )? ( [eE] [-+]? digits+ )? )
        static bool _is_number(const char *start, const char *end)
        {
            const char *cursor = start;
            if (cursor < end && (*cursor == '-' || *cursor == '+'))
            {
                cursor++;
            }
            if (cursor == end)
            {
                return false;
            }
            size_t remaining = (size_t)(end - cursor);
            if (remaining == 3 && (memcmp(cursor, "inf", 3) == 0 || memcmp(cursor, "nan", 3) == 0))
            {
                return true;
            }
            if (remaining > 2 && cursor[0] == '0' && (cursor[1] == 'x' || cursor[1] == 'X'))
            {
                for (const char *hex = cursor + 2; hex < end; hex++)
                {
                    if (!_is_hex_digit(*hex))
                    {
                        return false;
                    }
                }
                return true;
            }
            if (!_is_digit(*cursor))
            {
                return false;
            }
            while (cursor < end && _is_digit(*cursor))
            {
                cursor++;
            }
            if (cursor < end && *cursor == '.')
            {
                cursor++;
                if (cursor == end || !_is_digit(*cursor))
                {
                    return false;
                }
                while (cursor < end && _is_digit(*cursor))
                {
                    cursor++;
                }
            }
            if (cursor < end && (*cursor == 'e' || *cursor == 'E'))
            {
                cursor++;
                if (cursor < end && (*cursor == '-' || *cursor == '+'))
                {
                    cursor++;
                }
                if (cursor == end || !_is_digit(*cursor))
                {
                    return false;
                }
                while (cursor < end && _is_digit(*cursor))
                {
                    cursor++;
                }
            }
            return cursor == end;
        }

        bool _copy_string(allocator_t *allocator, string_t text, string_t *out)
        {
            char *copy = (char *)allocate(allocator, (size_t)text.length + 1, 1);
            if (!copy)
            {
                return false; // a refused room writes nothing
            }
            if (text.length)
            {
                memcpy(copy, text.data, text.length);
            }
            copy[text.length] = 0;
            *out = {copy, text.length};
            return true;
        }

        const char *_name_of(const char *path) { return path ? path : "document"; }

        // ---- strings: escapes -----------------------------------------------------------------

        // The escaped form's length, always >= the text's.
        size_t _escaped_length(string_t text)
        {
            size_t length = 0;
            for (uint32_t character_index = 0; character_index < text.length; character_index++)
            {
                char character = text.data[character_index];
                length += (character == '"' || character == '\\' || character == '\n' || character == '\r' || character == '\t') ? 2 : 1;
            }
            return length;
        }

        size_t _escape_into(char *out, string_t text) // out has room for _escaped_length(text)
        {
            size_t written = 0;
            for (uint32_t character_index = 0; character_index < text.length; character_index++)
            {
                char character = text.data[character_index];
                switch (character)
                {
                case '"':
                    out[written++] = '\\';
                    out[written++] = '"';
                    break;
                case '\\':
                    out[written++] = '\\';
                    out[written++] = '\\';
                    break;
                case '\n':
                    out[written++] = '\\';
                    out[written++] = 'n';
                    break;
                case '\r':
                    out[written++] = '\\';
                    out[written++] = 'r';
                    break;
                case '\t':
                    out[written++] = '\\';
                    out[written++] = 't';
                    break;
                default:
                    out[written++] = character;
                    break;
                }
            }
            return written;
        }

        // Unescapes the inside of a string token into `out` (room for end - start + 1 bytes).
        // Returns the length, or false with *error_at on an invalid escape.
        static bool _unescape_into(char *out, const char *start, const char *end, uint32_t *length, const char **error_at)
        {
            uint32_t written = 0;
            for (const char *cursor = start; cursor < end; cursor++)
            {
                if (*cursor != '\\')
                {
                    out[written++] = *cursor;
                    continue;
                }
                cursor++;
                if (cursor == end)
                {
                    *error_at = cursor - 1;
                    return false;
                }
                switch (*cursor)
                {
                case '"':
                    out[written++] = '"';
                    break;
                case '\\':
                    out[written++] = '\\';
                    break;
                case 'n':
                    out[written++] = '\n';
                    break;
                case 'r':
                    out[written++] = '\r';
                    break;
                case 't':
                    out[written++] = '\t';
                    break;
                default:
                    *error_at = cursor - 1;
                    return false;
                }
            }
            out[written] = 0;
            *length = written;
            return true;
        }

        // False with `*error_at` null when the room was refused: a caller tells it from a bad escape by that.
        bool _unescape(allocator_t *allocator, const char *start, const char *end, string_t *out, const char **error_at) // exact size: free(data, length + 1)
        {
            size_t room = (size_t)(end - start) + 1;
            char *copy = (char *)allocate(allocator, room, 1);
            if (!copy)
            {
                *error_at = nullptr;
                return false;
            }
            uint32_t length;
            if (!_unescape_into(copy, start, end, &length, error_at))
            {
                free(allocator, copy, room);
                return false;
            }
            if ((size_t)length + 1 < room)
            {
                char *exact = (char *)reallocate(allocator, copy, room, (size_t)length + 1, 1);
                if (!exact)
                {
                    free(allocator, copy, room); // a refused shrink leaves the block as it was: given back at its own size
                    *error_at = nullptr;
                    return false;
                }
                copy = exact;
            }
            *out = {copy, length};
            return true;
        }

        // Does the inside of a string token, unescaped, equal `text`? No allocation.
        bool _unescaped_equals(const char *start, const char *end, string_t text)
        {
            uint32_t matched = 0;
            for (const char *cursor = start; cursor < end; cursor++)
            {
                char character = *cursor;
                if (character == '\\')
                {
                    cursor++;
                    if (cursor == end)
                    {
                        return false;
                    }
                    switch (*cursor)
                    {
                    case '"':
                        character = '"';
                        break;
                    case '\\':
                        character = '\\';
                        break;
                    case 'n':
                        character = '\n';
                        break;
                    case 'r':
                        character = '\r';
                        break;
                    case 't':
                        character = '\t';
                        break;
                    default:
                        return false;
                    }
                }
                if (matched >= text.length || text.data[matched] != character)
                {
                    return false;
                }
                matched++;
            }
            return matched == text.length;
        }

        // ---- lexer ----------------------------------------------------------------------------

        // One token from *cursor, then the separator after it. Null on success (kind end when
        // nothing is left: the cursor stops at the end or at a '#'), else a message with
        // *error_at where it happened; lexed->start / end hold the offending text.
        const char *_lex(const char **cursor_pointer, const char *end, _lexed_t *lexed, const char **error_at)
        {
            const char *cursor = *cursor_pointer;
            while (cursor < end && _is_space(*cursor))
            {
                cursor++;
            }
            if (cursor == end || *cursor == '#')
            {
                lexed->kind = token_t::end;
                lexed->start = cursor;
                lexed->end = cursor;
                *cursor_pointer = cursor;
                return nullptr;
            }
            if (*cursor == ',')
            {
                lexed->start = cursor;
                lexed->end = cursor + 1;
                *error_at = cursor;
                return "empty element";
            }
            if (*cursor == '"')
            {
                const char *start = cursor + 1;
                const char *scan = start;
                while (scan < end && *scan != '"')
                {
                    if (*scan == '\\' && scan + 1 < end)
                    {
                        scan++;
                    }
                    scan++;
                }
                if (scan >= end)
                {
                    lexed->start = cursor;
                    lexed->end = end;
                    *error_at = cursor;
                    return "unterminated string";
                }
                lexed->kind = token_t::string;
                lexed->start = start;
                lexed->end = scan;
                cursor = scan + 1;
            }
            else
            {
                const char *start = cursor;
                while (cursor < end && !_is_space(*cursor) && *cursor != ',' && *cursor != '#' && *cursor != '"')
                {
                    cursor++;
                }
                lexed->start = start;
                lexed->end = cursor;
                if (_is_number(start, cursor))
                {
                    lexed->kind = token_t::number;
                }
                else if (_is_identifier(_span(start, cursor)))
                {
                    lexed->kind = token_t::identifier;
                }
                else
                {
                    *error_at = start;
                    return "invalid token";
                }
            }
            while (cursor < end && _is_space(*cursor))
            {
                cursor++;
            }
            if (cursor < end && *cursor == ',')
            {
                cursor++;
                while (cursor < end && _is_space(*cursor))
                {
                    cursor++;
                }
            }
            else if (cursor < end && *cursor != '#')
            {
                lexed->start = cursor;
                lexed->end = cursor + 1;
                *error_at = cursor;
                return "expected ',' between values";
            }
            *cursor_pointer = cursor;
            return nullptr;
        }

        void _describe(const _lexed_t &lexed, char *buffer, size_t size)
        {
            int length = (int)(lexed.end - lexed.start);
            if (length > 40)
            {
                length = 40;
            }
            switch (lexed.kind)
            {
            case token_t::number:
                snprintf(buffer, size, "number %.*s", length, lexed.start);
                break;
            case token_t::identifier:
                snprintf(buffer, size, "identifier %.*s", length, lexed.start);
                break;
            case token_t::string:
                snprintf(buffer, size, "string \"%.*s\"", length, lexed.start);
                break;
            case token_t::end:
            default:
                snprintf(buffer, size, "the end of the value");
                break;
            }
        }

        // ---- positions in messages ----------------------------------------------------------

        int _position(char *buffer, size_t size, const char *path, uint32_t line, uint32_t column)
        {
            if (line && column)
            {
                return snprintf(buffer, size, "%s:%u:%u", _name_of(path), line, column);
            }
            if (line)
            {
                return snprintf(buffer, size, "%s:%u", _name_of(path), line);
            }
            return snprintf(buffer, size, "%s", _name_of(path));
        }
    } // namespace document
} // namespace pyco
