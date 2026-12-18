// open.cpp - a message opened: every byte checked once, the message made or refused whole, and
// the record of the first failure.
//
// The check is a loop over what is expected next, with the levels in a bit stack - never a
// recursion, so a hundred thousand '[' are refused at MAXIMUM_DEPTH, not by the stack running out
// (the Minefield's section 4 has parsers that crash on it). What it proves is what the cursor
// leans on: every string ends, every container closes, every number has a digit where the
// grammar wants one, and nothing but white space follows the value. And on its way it builds the
// index of every container - where it closes, and the first container not inside it - by which a
// cursor passes a container in one step.

#include "internal.h"

namespace pyco
{
    namespace json
    {
        // ---- the failure's record ---------------------------------------------------------

        bool _record_failure_variadic(message_t *message, uint32_t offset, const char *format, va_list arguments)
        {
            if (message->failed)
            {
                return false; // the first one is the one kept
            }
            message->failed = true;
            uint32_t line = 1;
            uint32_t line_start = 0;
            for (uint32_t scan = 0; scan < offset && scan < message->length; scan++)
            {
                if (message->text[scan] == '\n')
                {
                    line++;
                    line_start = scan + 1;
                }
            }
            message->failure.offset = offset;
            message->failure.line = line;
            message->failure.column = offset - line_start + 1;
            vsnprintf(message->failure.message, sizeof(message->failure.message), format, arguments);
            return false;
        }

        bool _record_failure(message_t *message, uint32_t offset, const char *format, ...)
        {
            va_list arguments;
            va_start(arguments, format);
            _record_failure_variadic(message, offset, format, arguments);
            va_end(arguments);
            return false;
        }

        void _describe_byte(const message_t &message, uint32_t offset, char *buffer, size_t size)
        {
            if (offset >= message.length)
            {
                snprintf(buffer, size, "the end of the text");
                return;
            }
            uint8_t byte = (uint8_t)message.text[offset];
            if (byte > 0x20 && byte < 0x7f)
            {
                snprintf(buffer, size, "'%c'", byte);
            }
            else
            {
                snprintf(buffer, size, "byte 0x%02x", byte);
            }
        }

        // ---- numbers ---------------------------------------------------------------------------

        static bool _is_digit(char character)
        {
            return character >= '0' && character <= '9';
        }

        uint32_t _number_end(const char *text, uint32_t offset, uint32_t length, bool *integer)
        {
            *integer = true;
            if (text[offset] == '-')
            {
                offset++;
            }
            while (offset < length && _is_digit(text[offset]))
            {
                offset++;
            }
            if (offset < length && text[offset] == '.')
            {
                *integer = false;
                offset++;
                while (offset < length && _is_digit(text[offset]))
                {
                    offset++;
                }
            }
            if (offset < length && (text[offset] == 'e' || text[offset] == 'E'))
            {
                *integer = false;
                offset++;
                if (offset < length && (text[offset] == '+' || text[offset] == '-'))
                {
                    offset++;
                }
                while (offset < length && _is_digit(text[offset]))
                {
                    offset++;
                }
            }
            return offset;
        }

        // RFC 8259 section 6: -? (0 | [1-9][0-9]*) (. [0-9]+)? ([eE] [+-]? [0-9]+)?
        static bool _check_number(message_t *message, uint32_t *offset_pointer)
        {
            const char *text = message->text;
            uint32_t length = message->length;
            uint32_t offset = *offset_pointer;
            char described[32];
            if (text[offset] == '-')
            {
                offset++;
            }
            if (offset >= length || !_is_digit(text[offset]))
            {
                _describe_byte(*message, offset, described, sizeof(described));
                return _record_failure(message, offset, "expected a digit after '-', got %s", described);
            }
            if (text[offset] == '0')
            {
                offset++;
                if (offset < length && _is_digit(text[offset]))
                {
                    return _record_failure(message, offset - 1, "a number with a leading zero: JSON has none");
                }
            }
            else
            {
                while (offset < length && _is_digit(text[offset]))
                {
                    offset++;
                }
            }
            if (offset < length && text[offset] == '.')
            {
                offset++;
                if (offset >= length || !_is_digit(text[offset]))
                {
                    _describe_byte(*message, offset, described, sizeof(described));
                    return _record_failure(message, offset, "expected a digit after '.', got %s", described);
                }
                while (offset < length && _is_digit(text[offset]))
                {
                    offset++;
                }
            }
            if (offset < length && (text[offset] == 'e' || text[offset] == 'E'))
            {
                offset++;
                if (offset < length && (text[offset] == '+' || text[offset] == '-'))
                {
                    offset++;
                }
                if (offset >= length || !_is_digit(text[offset]))
                {
                    _describe_byte(*message, offset, described, sizeof(described));
                    return _record_failure(message, offset, "expected a digit in the exponent, got %s", described);
                }
                while (offset < length && _is_digit(text[offset]))
                {
                    offset++;
                }
            }
            *offset_pointer = offset;
            return true;
        }

        // ---- the pass ----------------------------------------------------------------------------

        enum class _expect_t : uint32_t
        {
            value = 0,
            value_or_close, // just inside '['
            key_or_close,   // just inside '{'
            key,            // after a ',' in an object
            after_value,
        };

        // A container closed at `offset`: its end, and the first ordinal not inside it - the count so far.
        static void _close_container(message_t *message, uint32_t ordinal, uint32_t offset)
        {
            _container_t *container = &message->_containers.data[ordinal];
            container->end = offset;
            container->after = message->_containers.length;
        }

        static bool _check(message_t *message)
        {
            const char *text = message->text;
            uint32_t length = message->length;
            uint64_t objects[MAXIMUM_DEPTH / 64] = {};
            uint32_t open_ordinals[MAXIMUM_DEPTH]; // each open level's container, in the index
            uint32_t depth = 0;
            char described[32];
            uint32_t offset = _skip_space(text, 0, length);
            if (offset >= length)
            {
                return _record_failure(message, offset, length ? "no value: the text is only white space" : "no value: the text is empty");
            }
            _expect_t expect = _expect_t::value;
            for (;;)
            {
                offset = _skip_space(text, offset, length);
                switch (expect)
                {
                case _expect_t::value_or_close:
                    if (offset < length && text[offset] == ']')
                    {
                        _close_container(message, open_ordinals[depth - 1], offset);
                        depth--;
                        offset++;
                        expect = _expect_t::after_value;
                        break;
                    }
                    [[fallthrough]];
                case _expect_t::value:
                {
                    if (offset >= length)
                    {
                        return _record_failure(message, offset, "expected a value, got the end of the text");
                    }
                    char character = text[offset];
                    if (character == '{' || character == '[')
                    {
                        if (depth >= message->maximum_depth)
                        {
                            return _record_failure(message, offset, "nesting deeper than %u levels", message->maximum_depth);
                        }
                        _push_level(objects, depth, character == '{');
                        open_ordinals[depth] = message->_containers.length;
                        list_push(&message->_containers, _container_t{});
                        depth++;
                        offset++;
                        expect = character == '{' ? _expect_t::key_or_close : _expect_t::value_or_close;
                        break;
                    }
                    if (character == '"')
                    {
                        uint32_t end = 0;
                        if (!_check_string(message, offset + 1, &end, &message->replaced))
                        {
                            return false;
                        }
                        offset = end + 1;
                    }
                    else if (character == '-' || _is_digit(character))
                    {
                        if (!_check_number(message, &offset))
                        {
                            return false;
                        }
                    }
                    else if (length - offset >= 4 && memcmp(text + offset, "true", 4) == 0)
                    {
                        offset += 4;
                    }
                    else if (length - offset >= 5 && memcmp(text + offset, "false", 5) == 0)
                    {
                        offset += 5;
                    }
                    else if (length - offset >= 4 && memcmp(text + offset, "null", 4) == 0)
                    {
                        offset += 4;
                    }
                    else
                    {
                        _describe_byte(*message, offset, described, sizeof(described));
                        return _record_failure(message, offset, "expected a value, got %s", described);
                    }
                    expect = _expect_t::after_value;
                    break;
                }
                case _expect_t::key_or_close:
                    if (offset < length && text[offset] == '}')
                    {
                        _close_container(message, open_ordinals[depth - 1], offset);
                        depth--;
                        offset++;
                        expect = _expect_t::after_value;
                        break;
                    }
                    [[fallthrough]];
                case _expect_t::key:
                {
                    if (offset >= length || text[offset] != '"')
                    {
                        _describe_byte(*message, offset, described, sizeof(described));
                        return _record_failure(message, offset, expect == _expect_t::key ? "expected a key (a string) after ',', got %s" : "expected a key (a string) or '}', got %s", described);
                    }
                    uint32_t end = 0;
                    if (!_check_string(message, offset + 1, &end, &message->replaced))
                    {
                        return false;
                    }
                    offset = _skip_space(text, end + 1, length);
                    if (offset >= length || text[offset] != ':')
                    {
                        _describe_byte(*message, offset, described, sizeof(described));
                        return _record_failure(message, offset, "expected ':' after the key, got %s", described);
                    }
                    offset++;
                    expect = _expect_t::value;
                    break;
                }
                case _expect_t::after_value:
                {
                    if (depth == 0)
                    {
                        if (offset < length)
                        {
                            _describe_byte(*message, offset, described, sizeof(described));
                            return _record_failure(message, offset, "text after the value: %s", described);
                        }
                        return true;
                    }
                    bool object = _level_is_object(objects, depth);
                    char close = object ? '}' : ']';
                    if (offset < length && text[offset] == ',')
                    {
                        offset++;
                        expect = object ? _expect_t::key : _expect_t::value;
                        break;
                    }
                    if (offset < length && text[offset] == close)
                    {
                        _close_container(message, open_ordinals[depth - 1], offset);
                        depth--;
                        offset++;
                        break;
                    }
                    _describe_byte(*message, offset, described, sizeof(described));
                    return _record_failure(message, offset, "expected ',' or '%c' after %s, got %s", close, object ? "a member" : "an element", described);
                }
                }
            }
        }

        // ---- opening and closing -------------------------------------------------------------

        static void _init(allocator_t *allocator, message_t *message, const options_t &options)
        {
            if (message->allocator)
            {
                close(message);
            }
            *message = {};
            message->allocator = allocator ? allocator : allocator_default();
            message->text = "";
            message->maximum_depth = options.maximum_depth == 0 || options.maximum_depth > MAXIMUM_DEPTH ? MAXIMUM_DEPTH : options.maximum_depth;
            message->strict = options.strict;
            arena_init(&message->_arena, message->allocator, ARENA_BLOCK_BYTES);
            message->_arena_allocator = arena_allocator(&message->_arena);
            list_init(&message->_containers, message->allocator);
        }

        // The message's checks on `text`, once _init has made it.
        static bool _open(message_t *message, const char *text, size_t length)
        {
            if (length > (size_t)UINT32_MAX - 1)
            {
                return _record_failure(message, 0, "%llu bytes: longer than a message holds (%u)", (unsigned long long)length, UINT32_MAX - 1);
            }
            message->text = text ? text : "";
            message->length = text ? (uint32_t)length : 0;
            const uint8_t *bytes = (const uint8_t *)message->text;
            if (message->length >= 3 && bytes[0] == 0xef && bytes[1] == 0xbb && bytes[2] == 0xbf)
            {
                return _record_failure(message, 0, "a byte order mark: a JSON message never starts with one (RFC 8259 section 8.1)");
            }
            if (message->length >= 2 && ((bytes[0] == 0xfe && bytes[1] == 0xff) || (bytes[0] == 0xff && bytes[1] == 0xfe)))
            {
                return _record_failure(message, 0, "a UTF-16 or UTF-32 byte order mark: JSON is UTF-8 (RFC 8259 section 8.1)");
            }
            if (!_check(message))
            {
                return false;
            }
            message->_opened = true;
            return true;
        }

        bool open_text(allocator_t *allocator, const char *text, size_t length, message_t *message, const options_t &options)
        {
            _init(allocator, message, options);
            return _open(message, text, length);
        }

        bool open(allocator_t *allocator, const char *path, message_t *message, const options_t &options)
        {
            _init(allocator, message, options);
            void *data = nullptr;
            size_t size = 0;
            if (!filesystem::read(message->allocator, path, &data, &size, (uint64_t)UINT32_MAX - 1 + 3)) // the most a message holds, and a byte order mark
            {
                return _record_failure(message, 0, "%s", error());
            }
            message->_owned = (char *)data;
            message->_owned_size = size + 1;
            const char *text = (const char *)data;
            const uint8_t *bytes = (const uint8_t *)data;
            if (size >= 3 && bytes[0] == 0xef && bytes[1] == 0xbb && bytes[2] == 0xbf)
            {
                text += 3; // an editor on Windows may write one; a protocol message never has one
                size -= 3;
            }
            return _open(message, text, size);
        }

        void close(message_t *message)
        {
            if (message->allocator)
            {
                list_free(&message->_containers);
                arena_free(&message->_arena);
                if (message->_owned)
                {
                    free(message->allocator, message->_owned, message->_owned_size);
                }
            }
            *message = {};
        }

        cursor_t root(message_t *message)
        {
            cursor_t cursor = {};
            cursor.message = message;
            if (!message || !message->_opened)
            {
                cursor.failed = true;
                return cursor;
            }
            cursor.offset = _skip_space(message->text, 0, message->length);
            cursor._pending = true;
            return cursor;
        }
    } // namespace json
} // namespace pyco
