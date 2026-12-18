// writer.cpp - the mirror of the cursor: tokens into a growing buffer, with the punctuation, the
// escapes and the numbers' spelling the writer's own, so what it finishes is JSON and one
// spelling of it.
//
// Two bit stacks walk beside the depth: what each level is (an object, an array) and whether it
// has a member yet, which is what puts a comma before every member but the first. A key written
// and its value due is the one state an object adds. Nothing is checked twice: what the writer
// lets through is what a reader opens, and its own reader is the test of that.

#include "internal.h"

namespace pyco
{
    namespace json
    {
        static void _latch(writer_t *writer, const char *failure)
        {
            if (!writer->failed)
            {
                writer->failed = true;
                writer->failure = failure;
            }
        }

        // The caller's bug: an assert with the failure's words, and the latch where an app's assert
        // handler returns.
        static void _misused(writer_t *writer, const char *failure)
        {
            if (writer->failed)
            {
                return;
            }
            if (ASSERTS_ENABLED)
            {
                assert_fail(failure, __FILE__, __LINE__);
            }
            _latch(writer, failure);
        }

        // The latch lives here and nowhere else: a latched writer appends nothing, so every path
        // past it - a separator, a token, a close - writes nothing either, whatever state it moves.
        // Only what is not an append asks `failed` itself: _misused (a second misuse asserts no
        // more), _latch (the first words are kept) and finish (a latched message is never handed out).
        static void _append(writer_t *writer, const char *bytes, uint32_t length)
        {
            if (writer->failed || length == 0)
            {
                return;
            }
            if ((uint64_t)writer->bytes.length + length > (uint64_t)UINT32_MAX - 1)
            {
                _latch(writer, "the message is longer than a string holds");
                return;
            }
            if (!list_reserve_more(&writer->bytes, length))
            {
                _latch(writer, "the room for the message was refused"); // the writer's latch, the app's to log
                return;
            }
            memcpy(writer->bytes.data + writer->bytes.length, bytes, length);
            writer->bytes.length += length;
        }

        static void _append_byte(writer_t *writer, char byte)
        {
            _append(writer, &byte, 1);
        }

        // With an indent: a line break, and `depth` levels of it.
        static void _newline(writer_t *writer, uint32_t depth)
        {
            if (writer->indent == 0)
            {
                return;
            }
            _append_byte(writer, '\n');
            static const char SPACES[] = "                                ";
            uint64_t remaining = (uint64_t)depth * writer->indent;
            while (remaining > 0)
            {
                uint32_t run = (uint32_t)minimum<uint64_t>(remaining, sizeof(SPACES) - 1);
                _append(writer, SPACES, run);
                remaining -= run;
            }
        }

        // The slot a value is about to fill: the root, once; an array's next element, after its
        // comma; an object's member, after its key. False when there is none.
        static bool _value_slot(writer_t *writer)
        {
            if (writer->depth == 0)
            {
                if (writer->_root_written)
                {
                    _misused(writer, "a second value at the root: a message is one value");
                    return false;
                }
                return true;
            }
            uint32_t level = writer->depth - 1;
            if (_bit(writer->_objects, level))
            {
                if (!writer->_key_written)
                {
                    _misused(writer, "a value where a key is due: write_key comes first");
                    return false;
                }
                writer->_key_written = false;
                return true;
            }
            if (_bit(writer->_populated, level))
            {
                _append_byte(writer, ',');
            }
            _set_bit(writer->_populated, level, true);
            _newline(writer, writer->depth);
            return true;
        }

        static void _value_done(writer_t *writer)
        {
            if (writer->depth == 0)
            {
                writer->_root_written = true;
            }
        }

        // A string's bytes from `start` to `end` as they are, but for bytes that are not UTF-8, which
        // become U+FFFD - what write_raw copies of a string whose escapes it keeps.
        static void _append_repaired(writer_t *writer, const char *text, uint32_t start, uint32_t end)
        {
            while (start < end)
            {
                uint32_t run = start;
                while (run < end && (uint8_t)text[run] < 0x80)
                {
                    run++;
                }
                _append(writer, text + start, run - start);
                start = run;
                if (start >= end)
                {
                    break;
                }
                uint32_t next = 0;
                if (_not_utf8(text, start, end, &next))
                {
                    _append(writer, "\xef\xbf\xbd", 3);
                    writer->replaced = true;
                }
                else
                {
                    _append(writer, text + start, next - start);
                }
                start = next;
            }
        }

        // A string as JSON: quoted, with `"`, `\` and the control characters escaped - the short
        // forms where JSON has one, \u00xx in lower case otherwise (RFC 8785's choice) - and nothing
        // else: '/', DEL and every character past ASCII are written as they are, the one spelling.
        static void _append_string(writer_t *writer, string_t value)
        {
            _append_byte(writer, '"');
            uint32_t offset = 0;
            while (offset < value.length)
            {
                uint32_t run = _plain_run(value.data, offset, value.length);
                _append(writer, value.data + offset, run - offset);
                offset = run;
                if (offset >= value.length)
                {
                    break;
                }
                uint8_t byte = (uint8_t)value.data[offset];
                if (byte >= 0x80)
                {
                    uint32_t next = 0;
                    if (_not_utf8(value.data, offset, value.length, &next))
                    {
                        _append(writer, "\xef\xbf\xbd", 3); // a peer refuses a whole message over one such byte
                        writer->replaced = true;
                    }
                    else
                    {
                        _append(writer, value.data + offset, next - offset);
                    }
                    offset = next;
                    continue;
                }
                char escape[8];
                uint32_t length = 2;
                escape[0] = '\\';
                switch (byte)
                {
                case '"':
                    escape[1] = '"';
                    break;
                case '\\':
                    escape[1] = '\\';
                    break;
                case '\b':
                    escape[1] = 'b';
                    break;
                case '\f':
                    escape[1] = 'f';
                    break;
                case '\n':
                    escape[1] = 'n';
                    break;
                case '\r':
                    escape[1] = 'r';
                    break;
                case '\t':
                    escape[1] = 't';
                    break;
                default:
                    length = (uint32_t)snprintf(escape, sizeof(escape), "\\u%04x", byte);
                    break;
                }
                _append(writer, escape, length);
                offset++;
            }
            _append_byte(writer, '"');
        }

        // ---- the writer's life -----------------------------------------------------------------

        void init(allocator_t *allocator, writer_t *writer, const writer_options_t &options)
        {
            destroy(writer);
            list_init(&writer->bytes, allocator ? allocator : allocator_default());
            writer->indent = options.indent;
        }

        void destroy(writer_t *writer)
        {
            list_free(&writer->bytes);
            *writer = {};
        }

        void reset(writer_t *writer)
        {
            list_t<char> bytes = writer->bytes;
            uint32_t indent = writer->indent;
            *writer = {};
            list_clear(&bytes);
            writer->bytes = bytes;
            writer->indent = indent;
        }

        // ---- containers --------------------------------------------------------------------------

        static void _begin(writer_t *writer, char opening, bool object)
        {
            if (!_value_slot(writer))
            {
                return;
            }
            if (writer->depth >= MAXIMUM_DEPTH)
            {
                _latch(writer, "nesting deeper than MAXIMUM_DEPTH levels: no reader here would open it");
                return;
            }
            _append_byte(writer, opening);
            _set_bit(writer->_objects, writer->depth, object);
            _set_bit(writer->_populated, writer->depth, false);
            writer->depth++;
        }

        static void _end(writer_t *writer, char closing, bool object)
        {
            if (writer->depth == 0 || _bit(writer->_objects, writer->depth - 1) != object)
            {
                _misused(writer, object ? "end_object where no object is open" : "end_array where no array is open");
                return;
            }
            if (writer->_key_written)
            {
                _misused(writer, "end_object after a key whose value was never written");
                return;
            }
            if (_bit(writer->_populated, writer->depth - 1))
            {
                _newline(writer, writer->depth - 1);
            }
            _append_byte(writer, closing);
            writer->depth--;
            _value_done(writer);
        }

        void begin_object(writer_t *writer)
        {
            _begin(writer, '{', true);
        }

        void end_object(writer_t *writer)
        {
            _end(writer, '}', true);
        }

        void begin_array(writer_t *writer)
        {
            _begin(writer, '[', false);
        }

        void end_array(writer_t *writer)
        {
            _end(writer, ']', false);
        }

        void write_key(writer_t *writer, string_t key)
        {
            if (writer->depth == 0 || !_bit(writer->_objects, writer->depth - 1))
            {
                _misused(writer, "write_key outside an object");
                return;
            }
            if (writer->_key_written)
            {
                _misused(writer, "a key where the last key's value is due");
                return;
            }
            uint32_t level = writer->depth - 1;
            if (_bit(writer->_populated, level))
            {
                _append_byte(writer, ',');
            }
            _set_bit(writer->_populated, level, true);
            _newline(writer, writer->depth);
            _append_string(writer, key);
            _append(writer, writer->indent ? ": " : ":", writer->indent ? 2 : 1);
            writer->_key_written = true;
        }

        // ---- values --------------------------------------------------------------------------------

        static void _write_token(writer_t *writer, const char *text, uint32_t length)
        {
            if (!_value_slot(writer))
            {
                return;
            }
            _append(writer, text, length);
            _value_done(writer);
        }

        void write_string(writer_t *writer, string_t value)
        {
            if (!_value_slot(writer))
            {
                return;
            }
            _append_string(writer, value);
            _value_done(writer);
        }

        void write_int64(writer_t *writer, int64_t value)
        {
            char buffer[32];
            uint32_t length = int64_to_string(buffer, sizeof(buffer), value);
            _write_token(writer, buffer, length);
        }

        void write_uint64(writer_t *writer, uint64_t value)
        {
            char buffer[32];
            uint32_t length = uint64_to_string(buffer, sizeof(buffer), value);
            _write_token(writer, buffer, length);
        }

        // JSON has no text for an infinity or a NaN, and `null` in its place would change the data
        // without a word, so a value that is not finite latches the writer.
        void write_float64(writer_t *writer, float64_t value)
        {
            if (!isfinite(value))
            {
                _latch(writer, "a float64 that is not finite: JSON has no text for it");
                return;
            }
            char buffer[64];
            uint32_t length = float64_to_round_trip_string(buffer, sizeof(buffer), value);
            _write_token(writer, buffer, length);
        }

        void write_float32(writer_t *writer, float32_t value)
        {
            if (!isfinite(value))
            {
                _latch(writer, "a float32 that is not finite: JSON has no text for it");
                return;
            }
            char buffer[64];
            uint32_t length = float32_to_round_trip_string(buffer, sizeof(buffer), value);
            _write_token(writer, buffer, length);
        }

        void write_bool(writer_t *writer, bool value)
        {
            _write_token(writer, value ? "true" : "false", value ? 4 : 5);
        }

        void write_null(writer_t *writer)
        {
            _write_token(writer, "null", 4);
        }

        void write_raw(writer_t *writer, string_t raw)
        {
            // Opened first, with the levels the writer has left: raw text is only written when a
            // reader here would open the message it ends up in.
            uint32_t left = MAXIMUM_DEPTH - writer->depth;
            options_t options = {};
            options.maximum_depth = left ? left : 1;
            message_t message = {};
            allocator_t *allocator = writer->bytes.allocator ? writer->bytes.allocator : allocator_default();
            bool opened = open_text(allocator, raw.data, raw.length, &message, options);
            cursor_t root_cursor = root(&message);
            kind_t kind = peek(&root_cursor);
            if (!opened)
            {
                // Which refusal: JSON that is too deep for the levels left, or not JSON at all.
                message_t unbounded = {};
                bool too_deep = open_text(allocator, raw.data, raw.length, &unbounded);
                close(&unbounded);
                _latch(writer, too_deep ? "nesting deeper than MAXIMUM_DEPTH levels: no reader here would open it" : "write_raw was handed text that is not one JSON value");
            }
            else if (left == 0 && (kind == kind_t::object || kind == kind_t::array))
            {
                _latch(writer, "nesting deeper than MAXIMUM_DEPTH levels: no reader here would open it");
            }
            else if (_value_slot(writer))
            {
                // Its tokens as they are, escapes and all; the white space between them dropped,
                // so a message written compact stays one line whatever the raw text's layout.
                const char *text = message.text;
                uint32_t offset = 0;
                while (offset < message.length)
                {
                    char byte = text[offset];
                    if (_is_space(byte))
                    {
                        offset++;
                        continue;
                    }
                    if (byte == '"')
                    {
                        bool decoded = false;
                        uint32_t end = _string_end(message, offset + 1, &decoded) + 1;
                        if (message.replaced)
                        {
                            _append_repaired(writer, text, offset, end);
                        }
                        else
                        {
                            _append(writer, text + offset, end - offset);
                        }
                        offset = end;
                        continue;
                    }
                    uint32_t run = offset;
                    while (run < message.length && !_is_space(text[run]) && text[run] != '"')
                    {
                        run++;
                    }
                    _append(writer, text + offset, run - offset);
                    offset = run;
                }
                _value_done(writer);
            }
            close(&message);
        }

        bool finish(writer_t *writer, string_t *text)
        {
            if (writer->failed)
            {
                return false;
            }
            if (!writer->_root_written) // a value at the root, and every container it opened closed
            {
                _misused(writer, "finish before the message's value is whole");
                return false;
            }
            if (!list_reserve_more(&writer->bytes, 1))
            {
                _latch(writer, "the room to end the message was refused"); // latched, so it is never handed out
                return false;
            }
            writer->bytes.data[writer->bytes.length] = 0;
            *text = {writer->bytes.data, writer->bytes.length};
            return true;
        }

        bool save(writer_t *writer, const char *path)
        {
            string_t text = {};
            if (!finish(writer, &text))
            {
                return false;
            }
            return filesystem::write(path, text.data, text.length);
        }
    } // namespace json
} // namespace pyco
