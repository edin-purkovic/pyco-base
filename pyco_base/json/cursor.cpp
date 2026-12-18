// cursor.cpp - the reads: a position walked over a message the open pass has proved well formed,
// so nothing here looks for a syntax error. What a read can find is a value of another kind than
// the one asked for, a number outside the type, a key that is missing (a lookup miss, recorded
// nowhere) or there twice.
//
// "Ahead" is the cursor's one state: a value lies at `offset` (the root, or the cursor stopped on
// a member's or an element's value by next_key, next_element or find) or none does (inside a
// container between its members, or past the root). A read takes the value ahead; next_key and
// next_element pass one nobody read.
//
// A container is passed in one step: the open pass indexed every container in the order they open
// - where it closes, and the first container not inside it - and a cursor carries the ordinal of
// the next one to open, so passing one is a jump to its end and to its "after". find, skip, leave
// and read_raw cost a container's members, never its bytes; a string or a number is still passed
// by its bytes.

#include "internal.h"

namespace pyco
{
    namespace json
    {
        static bool _fail(cursor_t *cursor, uint32_t offset, const char *format, ...) PYCO_PRINTF_LIKE(3, 4);

        static bool _fail(cursor_t *cursor, uint32_t offset, const char *format, ...)
        {
            if (cursor->failed)
            {
                return false;
            }
            cursor->failed = true;
            if (cursor->message)
            {
                va_list arguments;
                va_start(arguments, format);
                _record_failure_variadic(cursor->message, offset, format, arguments);
                va_end(arguments);
            }
            return false;
        }

        // A value ahead to read as `wanted`, or false: the cursor failed, or none is ahead.
        static bool _ahead(cursor_t *cursor, const char *wanted)
        {
            if (cursor->failed)
            {
                return false;
            }
            if (!cursor->_pending)
            {
                return _fail(cursor, cursor->offset, "no value ahead to read as %s: next_key, next_element or find comes first", wanted);
            }
            return true;
        }

        static kind_t _kind_at(const message_t &message, uint32_t offset)
        {
            switch (message.text[offset])
            {
            case '{':
                return kind_t::object;
            case '[':
                return kind_t::array;
            case '"':
                return kind_t::string;
            case 't':
            case 'f':
                return kind_t::boolean;
            case 'n':
                return kind_t::null;
            default:
                return kind_t::number;
            }
        }

        // Past the scalar at `offset`: a string, a number or a literal.
        static uint32_t _scalar_end(const message_t &message, uint32_t offset)
        {
            bool unused = false;
            switch (message.text[offset])
            {
            case '"':
                return _string_end(message, offset + 1, &unused) + 1;
            case 't':
            case 'n':
                return offset + 4;
            case 'f':
                return offset + 5;
            default:
                return _number_end(message.text, offset, message.length, &unused);
            }
        }

        // Past the value ahead: a container in one step, by the open pass's index - its end, and the
        // first container not inside it - and anything else by its bytes.
        static void _pass_value(cursor_t *cursor)
        {
            const message_t &message = *cursor->message;
            char first = message.text[cursor->offset];
            if (first == '{' || first == '[')
            {
                const _container_t &container = message._containers.data[cursor->_container];
                cursor->offset = container.end + 1;
                cursor->_container = container.after;
            }
            else
            {
                cursor->offset = _scalar_end(message, cursor->offset);
            }
            cursor->_pending = false;
        }

        // What a failure calls the value ahead: an object, the number 1.5, a string "abc".
        static void _describe_value(const message_t &message, uint32_t offset, char *buffer, size_t size)
        {
            kind_t kind = _kind_at(message, offset);
            uint32_t end = kind == kind_t::object || kind == kind_t::array ? offset + 1 : _scalar_end(message, offset);
            uint32_t shown = minimum(end - offset, QUOTED_BYTES);
            const char *more = end - offset > QUOTED_BYTES ? "..." : "";
            switch (kind)
            {
            case kind_t::object:
                snprintf(buffer, size, "an object");
                break;
            case kind_t::array:
                snprintf(buffer, size, "an array");
                break;
            case kind_t::string:
                snprintf(buffer, size, "a string %.*s%s", (int)shown, message.text + offset, more);
                break;
            case kind_t::number:
                snprintf(buffer, size, "the number %.*s%s", (int)shown, message.text + offset, more);
                break;
            case kind_t::boolean:
            case kind_t::null:
            case kind_t::none:
                snprintf(buffer, size, "%.*s", (int)shown, message.text + offset);
                break;
            }
        }

        static bool _mismatch(cursor_t *cursor, const char *wanted)
        {
            char described[QUOTED_BYTES + 32];
            _describe_value(*cursor->message, cursor->offset, described, sizeof(described));
            return _fail(cursor, cursor->offset, "expected %s, got %s", wanted, described);
        }

        // A string's bytes as a reader hands them on: a view, or decoded into the message's arena. **The room is asked**:
        // its size is the message's, `length + 1` in size_t, where a uint32_t length cannot wrap; refused,
        // the cursor fails, said, and `value` is as it was.
        static bool _string_value(cursor_t *cursor, uint32_t start, uint32_t end, bool decoded, string_t *value)
        {
            message_t *message = cursor->message;
            if (!decoded)
            {
                *value = {message->text + start, end - start};
                return true;
            }
            uint32_t length = _decoded_length(*message, start, end);
            char *out = (char *)allocate(&message->_arena_allocator, (size_t)length + 1, 1);
            if (!out)
            {
                return _fail(cursor, start, "the room for a string of %u byte(s) was refused", length);
            }
            _decode(*message, start, end, out);
            out[length] = 0;
            *value = {out, length};
            return true;
        }

        // The next member of the object the cursor is in: its key's bytes, the cursor on its value.
        // False at '}', which it passes, stepping out of the object.
        static bool _next_member(cursor_t *cursor, uint32_t *key_start, uint32_t *key_end, bool *decoded)
        {
            const message_t &message = *cursor->message;
            if (cursor->_pending)
            {
                _pass_value(cursor);
            }
            uint32_t offset = _skip_space(message.text, cursor->offset, message.length);
            if (message.text[offset] == ',')
            {
                offset = _skip_space(message.text, offset + 1, message.length);
            }
            if (message.text[offset] == '}')
            {
                cursor->offset = offset + 1;
                cursor->depth--;
                return false;
            }
            *key_start = offset + 1;
            *key_end = _string_end(message, offset + 1, decoded);
            offset = _skip_space(message.text, *key_end + 1, message.length); // the ':'
            cursor->offset = _skip_space(message.text, offset + 1, message.length);
            cursor->_pending = true;
            return true;
        }

        static bool _in_object(cursor_t *cursor, const char *what)
        {
            if (cursor->failed)
            {
                return false;
            }
            if (cursor->depth == 0 || !_level_is_object(cursor->_objects, cursor->depth))
            {
                return _fail(cursor, cursor->offset, "%s outside an object", what);
            }
            return true;
        }

        // ---- containers ----------------------------------------------------------------------

        kind_t peek(const cursor_t *cursor)
        {
            if (cursor->failed || !cursor->_pending)
            {
                return kind_t::none;
            }
            return _kind_at(*cursor->message, cursor->offset);
        }

        static bool _enter(cursor_t *cursor, char opening, const char *wanted)
        {
            if (!_ahead(cursor, wanted))
            {
                return false;
            }
            if (cursor->message->text[cursor->offset] != opening)
            {
                return _mismatch(cursor, wanted);
            }
            _push_level(cursor->_objects, cursor->depth, opening == '{');
            cursor->depth++;
            cursor->offset++;
            cursor->_container++; // the next to open is the first inside this one
            cursor->_pending = false;
            return true;
        }

        bool read_object(cursor_t *cursor)
        {
            return _enter(cursor, '{', "an object");
        }

        bool read_array(cursor_t *cursor)
        {
            return _enter(cursor, '[', "an array");
        }

        bool next_key(cursor_t *cursor, string_t *key)
        {
            if (!_in_object(cursor, "next_key"))
            {
                return false;
            }
            uint32_t start = 0;
            uint32_t end = 0;
            bool decoded = false;
            if (!_next_member(cursor, &start, &end, &decoded))
            {
                return false;
            }
            return !key || _string_value(cursor, start, end, decoded, key);
        }

        // The next element of the array the cursor is in, the cursor on it. False at ']', which it
        // passes, stepping out of the array.
        static bool _next_in_array(cursor_t *cursor)
        {
            const message_t &message = *cursor->message;
            if (cursor->_pending)
            {
                _pass_value(cursor);
            }
            uint32_t offset = _skip_space(message.text, cursor->offset, message.length);
            if (message.text[offset] == ',')
            {
                offset = _skip_space(message.text, offset + 1, message.length);
            }
            if (message.text[offset] == ']')
            {
                cursor->offset = offset + 1;
                cursor->depth--;
                return false;
            }
            cursor->offset = offset;
            cursor->_pending = true;
            return true;
        }

        bool next_element(cursor_t *cursor)
        {
            if (cursor->failed)
            {
                return false;
            }
            if (cursor->depth == 0 || _level_is_object(cursor->_objects, cursor->depth))
            {
                return _fail(cursor, cursor->offset, "next_element outside an array");
            }
            return _next_in_array(cursor);
        }

        // Every member from here to the object's end is looked at, not only those up to the first
        // match: a key there twice is the one place where parsers disagree - the first, the last,
        // both - and that disagreement between two programs reading one message is how a check in
        // one is passed by the other. So a second copy fails the find rather than choosing.
        bool find(cursor_t *cursor, string_t key)
        {
            if (!_in_object(cursor, "find"))
            {
                return false;
            }
            const message_t &message = *cursor->message;
            cursor_t scan = *cursor;
            cursor_t found = {};
            bool any = false;
            uint32_t start = 0;
            uint32_t end = 0;
            bool decoded = false;
            while (_next_member(&scan, &start, &end, &decoded))
            {
                bool equal = decoded ? _decoded_equals(message, start, end, key) : (end - start == key.length && memcmp(message.text + start, key.data, key.length) == 0);
                if (!equal)
                {
                    continue;
                }
                if (any)
                {
                    uint32_t shown = minimum(key.length, QUOTED_BYTES);
                    return _fail(cursor, start - 1, "the key \"%.*s\"%s is in the object twice: find chooses neither", (int)shown, key.data, key.length > shown ? "..." : "");
                }
                any = true;
                found = scan;
            }
            if (!any)
            {
                cursor->failed = true; // a lookup miss: latched, so the reads after it keep their defaults, and recorded nowhere
                cursor->missing = true;
                return false;
            }
            *cursor = found;
            return true;
        }

        bool leave(cursor_t *cursor)
        {
            if (cursor->failed)
            {
                return false;
            }
            if (cursor->depth == 0)
            {
                return _fail(cursor, cursor->offset, "leave outside a container");
            }
            // The rest member by member, each container among them passed in one step.
            if (_level_is_object(cursor->_objects, cursor->depth))
            {
                uint32_t start = 0;
                uint32_t end = 0;
                bool decoded = false;
                while (_next_member(cursor, &start, &end, &decoded))
                {
                }
            }
            else
            {
                while (_next_in_array(cursor))
                {
                }
            }
            return true;
        }

        bool skip(cursor_t *cursor)
        {
            if (!_ahead(cursor, "a value"))
            {
                return false;
            }
            _pass_value(cursor);
            return true;
        }

        bool read_raw(cursor_t *cursor, string_t *raw)
        {
            if (!_ahead(cursor, "a value"))
            {
                return false;
            }
            uint32_t start = cursor->offset;
            _pass_value(cursor);
            *raw = {cursor->message->text + start, cursor->offset - start};
            return true;
        }

        // ---- strings ---------------------------------------------------------------------------

        // The value ahead as a string's bytes, from after its opening quote to its closing one.
        static bool _string_ahead(cursor_t *cursor, const char *wanted, uint32_t *start, uint32_t *end, bool *decoded)
        {
            if (!_ahead(cursor, wanted))
            {
                return false;
            }
            if (cursor->message->text[cursor->offset] != '"')
            {
                return _mismatch(cursor, wanted);
            }
            *start = cursor->offset + 1;
            *end = _string_end(*cursor->message, *start, decoded);
            return true;
        }

        bool read_string(cursor_t *cursor, string_t *value)
        {
            uint32_t start = 0;
            uint32_t end = 0;
            bool decoded = false;
            if (!_string_ahead(cursor, "a string", &start, &end, &decoded))
            {
                return false;
            }
            if (!_string_value(cursor, start, end, decoded, value))
            {
                return false;
            }
            cursor->offset = end + 1;
            cursor->_pending = false;
            return true;
        }

        bool read_text(cursor_t *cursor, allocator_t *allocator, string_t *value)
        {
            uint32_t start = 0;
            uint32_t end = 0;
            bool decoded = false;
            if (!_string_ahead(cursor, "a string", &start, &end, &decoded))
            {
                return false;
            }
            const message_t &message = *cursor->message;
            uint32_t length = decoded ? _decoded_length(message, start, end) : end - start;
            // the room asked: `length + 1` in size_t; refused, the cursor fails, said, `value` as it was
            char *out = (char *)allocate(allocator ? allocator : allocator_default(), (size_t)length + 1, 1);
            if (!out)
            {
                return _fail(cursor, start, "the room for a copy of %u byte(s) was refused", length);
            }
            if (decoded)
            {
                _decode(message, start, end, out);
            }
            else
            {
                memcpy(out, message.text + start, length);
            }
            out[length] = 0;
            *value = {out, length};
            cursor->offset = end + 1;
            cursor->_pending = false;
            return true;
        }

        bool read_enum(cursor_t *cursor, const char *const *names, uint32_t count, uint32_t *value)
        {
            uint32_t start = 0;
            uint32_t end = 0;
            bool decoded = false;
            if (!_string_ahead(cursor, "a string", &start, &end, &decoded))
            {
                return false;
            }
            const message_t &message = *cursor->message;
            for (uint32_t name_index = 0; name_index < count; name_index++)
            {
                string_t name = string(names[name_index]);
                bool equal = decoded ? _decoded_equals(message, start, end, name) : (end - start == name.length && memcmp(message.text + start, name.data, name.length) == 0);
                if (equal)
                {
                    *value = name_index;
                    cursor->offset = end + 1;
                    cursor->_pending = false;
                    return true;
                }
            }
            char wanted[256];
            size_t written = (size_t)snprintf(wanted, sizeof(wanted), "one of ");
            for (uint32_t name_index = 0; name_index < count && written < sizeof(wanted); name_index++)
            {
                written += (size_t)snprintf(wanted + written, sizeof(wanted) - written, "%s\"%s\"", name_index ? ", " : "", names[name_index]);
            }
            return _mismatch(cursor, wanted);
        }

        // ---- numbers ---------------------------------------------------------------------------

        // The number ahead's text, or false: the cursor failed, nothing is ahead, or it is no number.
        static bool _number_ahead(cursor_t *cursor, const char *wanted, uint32_t *end, bool *integer)
        {
            if (!_ahead(cursor, wanted))
            {
                return false;
            }
            if (_kind_at(*cursor->message, cursor->offset) != kind_t::number)
            {
                return _mismatch(cursor, wanted);
            }
            *end = _number_end(cursor->message->text, cursor->offset, cursor->message->length, integer);
            return true;
        }

        static bool _out_of_range(cursor_t *cursor, const char *wanted, uint32_t end)
        {
            uint32_t length = end - cursor->offset;
            uint32_t shown = minimum(length, QUOTED_BYTES);
            return _fail(cursor, cursor->offset, "expected %s, got %.*s%s, which is out of its range", wanted, (int)shown, cursor->message->text + cursor->offset, length > shown ? "..." : "");
        }

        // The integer ahead as a sign and a magnitude, exact to 64 bits: integer syntax only, so
        // 1.5 and 1e3 are refused, as the .pdoc reader refuses them.
        static bool _read_integer(cursor_t *cursor, const char *wanted, bool *negative, uint64_t *magnitude, uint32_t *end)
        {
            bool integer = false;
            if (!_number_ahead(cursor, wanted, end, &integer))
            {
                return false;
            }
            if (!integer)
            {
                return _mismatch(cursor, wanted);
            }
            const char *text = cursor->message->text;
            uint32_t offset = cursor->offset;
            *negative = text[offset] == '-';
            if (*negative)
            {
                offset++;
            }
            uint64_t value = 0;
            for (; offset < *end; offset++)
            {
                uint64_t digit = (uint64_t)(text[offset] - '0');
                if (value > (UINT64_MAX - digit) / 10)
                {
                    return _out_of_range(cursor, wanted, *end);
                }
                value = value * 10 + digit;
            }
            *magnitude = value;
            return true;
        }

        static void _consumed(cursor_t *cursor, uint32_t end)
        {
            cursor->offset = end;
            cursor->_pending = false;
        }

        bool read_int64(cursor_t *cursor, int64_t *value)
        {
            bool negative = false;
            uint64_t magnitude = 0;
            uint32_t end = 0;
            if (!_read_integer(cursor, "an int64", &negative, &magnitude, &end))
            {
                return false;
            }
            if (magnitude > (negative ? (uint64_t)INT64_MAX + 1 : (uint64_t)INT64_MAX))
            {
                return _out_of_range(cursor, "an int64", end);
            }
            // negated with no wrap: the magnitude is at most 2^63 here, and 2^63 itself is INT64_MIN
            *value = !negative ? (int64_t)magnitude : magnitude > (uint64_t)INT64_MAX ? INT64_MIN
                                                                                      : -(int64_t)magnitude;
            _consumed(cursor, end);
            return true;
        }

        bool read_uint64(cursor_t *cursor, uint64_t *value)
        {
            bool negative = false;
            uint64_t magnitude = 0;
            uint32_t end = 0;
            if (!_read_integer(cursor, "a uint64", &negative, &magnitude, &end))
            {
                return false;
            }
            if (negative && magnitude != 0)
            {
                return _out_of_range(cursor, "a uint64", end);
            }
            *value = magnitude;
            _consumed(cursor, end);
            return true;
        }

        bool read_int32(cursor_t *cursor, int32_t *value)
        {
            bool negative = false;
            uint64_t magnitude = 0;
            uint32_t end = 0;
            if (!_read_integer(cursor, "an int32", &negative, &magnitude, &end))
            {
                return false;
            }
            if (magnitude > (negative ? (uint64_t)INT32_MAX + 1 : (uint64_t)INT32_MAX))
            {
                return _out_of_range(cursor, "an int32", end);
            }
            *value = negative ? (int32_t)(0 - (int64_t)magnitude) : (int32_t)magnitude;
            _consumed(cursor, end);
            return true;
        }

        bool read_uint32(cursor_t *cursor, uint32_t *value)
        {
            bool negative = false;
            uint64_t magnitude = 0;
            uint32_t end = 0;
            if (!_read_integer(cursor, "a uint32", &negative, &magnitude, &end))
            {
                return false;
            }
            if ((negative && magnitude != 0) || magnitude > UINT32_MAX)
            {
                return _out_of_range(cursor, "a uint32", end);
            }
            *value = (uint32_t)magnitude;
            _consumed(cursor, end);
            return true;
        }

        // The number ahead's text, 0-terminated for core's conversion: on the stack when it is short,
        // in the message's arena when it is not - JSON numbers have no length bound. **That room is asked**:
        // `length + 1` in size_t; refused, the cursor fails, said, and the answer is null.
        static const char *_terminated_number(cursor_t *cursor, uint32_t end, char *buffer)
        {
            uint32_t length = end - cursor->offset;
            char *copy = length < NUMBER_BUFFER ? buffer : (char *)allocate(&cursor->message->_arena_allocator, (size_t)length + 1, 1);
            if (!copy)
            {
                _fail(cursor, cursor->offset, "the room for a number of %u byte(s) was refused", length);
                return nullptr;
            }
            memcpy(copy, cursor->message->text + cursor->offset, length);
            copy[length] = 0;
            return copy;
        }

        // Correctly rounded by core's conversions - a float32 through its own strtof, never a double
        // rounded again - and refused past the type's finite range: I-JSON numbers are finite, and
        // JSON has no text for infinity, so one could never be written back.
        bool read_float64(cursor_t *cursor, float64_t *value)
        {
            uint32_t end = 0;
            bool integer = false;
            if (!_number_ahead(cursor, "a float64", &end, &integer))
            {
                return false;
            }
            char buffer[NUMBER_BUFFER];
            const char *text = _terminated_number(cursor, end, buffer);
            if (!text)
            {
                return false;
            }
            float64_t result = 0.0;
            string_to_float64(text, &result);
            if (isinf(result))
            {
                return _out_of_range(cursor, "a float64", end);
            }
            *value = result;
            _consumed(cursor, end);
            return true;
        }

        bool read_float32(cursor_t *cursor, float32_t *value)
        {
            uint32_t end = 0;
            bool integer = false;
            if (!_number_ahead(cursor, "a float32", &end, &integer))
            {
                return false;
            }
            char buffer[NUMBER_BUFFER];
            const char *text = _terminated_number(cursor, end, buffer);
            if (!text)
            {
                return false;
            }
            float32_t result = 0.0f;
            string_to_float32(text, &result);
            if (isinf(result))
            {
                return _out_of_range(cursor, "a float32", end);
            }
            *value = result;
            _consumed(cursor, end);
            return true;
        }

        // ---- literals --------------------------------------------------------------------------

        bool read_bool(cursor_t *cursor, bool *value)
        {
            if (!_ahead(cursor, "true or false"))
            {
                return false;
            }
            char first = cursor->message->text[cursor->offset];
            if (first != 't' && first != 'f')
            {
                return _mismatch(cursor, "true or false");
            }
            *value = first == 't';
            cursor->offset += first == 't' ? 4 : 5;
            cursor->_pending = false;
            return true;
        }

        bool read_null(cursor_t *cursor)
        {
            if (!_ahead(cursor, "null"))
            {
                return false;
            }
            if (cursor->message->text[cursor->offset] != 'n')
            {
                return _mismatch(cursor, "null");
            }
            cursor->offset += 4;
            cursor->_pending = false;
            return true;
        }
    } // namespace json
} // namespace pyco
