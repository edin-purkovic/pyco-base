// readers.cpp - reading values back out: a reader over one attribute or one block row, the
// typed reads on it, the byte and block-text attributes whole, and the record-level shorthands.

#include "internal.h"

namespace pyco
{
    namespace document
    {
        // ---- readers ---------------------------------------------------------------------

        static void _reader_failure(reader_t *reader, const char *at, const char *message, failure_cause_t cause)
        {
            reader->failed = true;
            uint32_t column = (reader->line_start && at) ? (uint32_t)(at - reader->line_start) + 1 : 0;
            if (reader->_failure)
            {
                // validate's own reads: told to the problem it makes, and not to the log (failure_t)
                reader->_failure->line = reader->line;
                reader->_failure->column = column;
                reader->_failure->offset = 0;
                snprintf(reader->_failure->message, sizeof(reader->_failure->message), "'%.*s' %s", (int)reader->key.length, reader->key.data, message);
                reader->_failure->cause = cause;
                return;
            }
            char position[filesystem::MAXIMUM_PATH + 32];
            _position(position, sizeof(position), reader->path, reader->line, column);
            set_error("%s: '%.*s' %s", position, (int)reader->key.length, reader->key.data, message);
        }

        // A read failed: by its value (`_reader_fail`), or by a room refused (`_reader_refused`).
        static void _reader_fail(reader_t *reader, const char *at, const char *message) { _reader_failure(reader, at, message, failure_cause_t::text); }

        static void _reader_refused(reader_t *reader, const char *at, const char *message) { _reader_failure(reader, at, message, failure_cause_t::refused); }

        static void _reader_fail_expected(reader_t *reader, const _lexed_t &lexed, const char *expected)
        {
            char got[96];
            _describe(lexed, got, sizeof(got));
            char message[384];
            snprintf(message, sizeof(message), "expects %s, got %s", expected, got);
            _reader_fail(reader, lexed.kind == token_t::string ? lexed.start - 1 : lexed.start, message); // a string's column is its opening quote
        }

        static void _reader_load_row(reader_t *reader, uint32_t row_index)
        {
            const row_t &row = reader->entry->rows.data[row_index];
            reader->cursor = row.text.data;
            reader->end = row.text.data + row.text.length;
            reader->line = reader->entry->line ? reader->entry->line + 1 + row_index : 0;
            reader->line_start = row.source.data;
        }

        // The next token, hopping to the next row when the current text is exhausted. false
        // when the reader has failed (before or now).
        static bool _next_token(reader_t *reader, _lexed_t *lexed)
        {
            if (reader->failed)
            {
                return false;
            }
            for (;;)
            {
                const char *error_at = nullptr;
                const char *message = _lex(&reader->cursor, reader->end, lexed, &error_at);
                if (message)
                {
                    char text[96];
                    if (strcmp(message, "invalid token") == 0)
                    {
                        snprintf(text, sizeof(text), "has an invalid token '%.*s'", (int)minimum<ptrdiff_t>(lexed->end - lexed->start, 40), lexed->start);
                    }
                    else
                    {
                        snprintf(text, sizeof(text), "has %s", message);
                    }
                    _reader_fail(reader, error_at, text);
                    return false;
                }
                if (lexed->kind != token_t::end || reader->row_next >= reader->row_last)
                {
                    return true;
                }
                _reader_load_row(reader, reader->row_next++);
            }
        }

        static reader_t _missing_reader(const record_t &record, string_t key)
        {
            reader_t reader = {};
            reader.path = record.path;
            reader.line = record.line;
            reader.key = key;
            reader.failed = true;
            reader.missing = true;
            return reader;
        }

        reader_t read(const entry_t &attribute)
        {
            reader_t reader = {};
            reader.entry = &attribute;
            reader.key = attribute.key;
            reader.line = attribute.line;
            reader.row_last = attribute.rows.length;
            if (attribute.rows.length)
            {
                reader.row_next = 0;
                _reader_load_row(&reader, reader.row_next++);
            }
            else
            {
                reader.cursor = attribute.value.data;
                reader.end = attribute.value.data + attribute.value.length;
                reader.line_start = attribute.source.data;
            }
            return reader;
        }

        reader_t read(const record_t &record, string_t key)
        {
            const entry_t *entry = find(record, key);
            if (!entry)
            {
                return _missing_reader(record, key);
            }
            reader_t reader = read(*entry);
            reader.path = record.path;
            return reader;
        }

        uint32_t line_count(const entry_t &attribute) { return attribute.rows.length; }

        reader_t read_line(const entry_t &attribute, uint32_t row)
        {
            PYCO_ASSERT(row < attribute.rows.length);
            reader_t reader = {};
            reader.entry = &attribute;
            reader.key = attribute.key;
            reader.row_next = row + 1;
            reader.row_last = row + 1; // no hop
            _reader_load_row(&reader, row);
            return reader;
        }

        token_t peek(const reader_t *reader)
        {
            if (reader->failed)
            {
                return token_t::end;
            }
            reader_t copy = *reader;
            for (;;)
            {
                _lexed_t lexed;
                const char *error_at = nullptr;
                if (_lex(&copy.cursor, copy.end, &lexed, &error_at))
                {
                    return token_t::end;
                }
                if (lexed.kind != token_t::end || copy.row_next >= copy.row_last)
                {
                    return lexed.kind;
                }
                _reader_load_row(&copy, copy.row_next++);
            }
        }

        bool at_end(const reader_t *reader) { return peek(reader) == token_t::end; }

        static bool _read_number(reader_t *reader, _lexed_t *lexed)
        {
            if (!_next_token(reader, lexed))
            {
                return false;
            }
            if (lexed->kind != token_t::number)
            {
                _reader_fail_expected(reader, *lexed, "a number");
                return false;
            }
            return true;
        }

        bool read_float64(reader_t *reader, float64_t *value)
        {
            _lexed_t lexed;
            if (!_read_number(reader, &lexed))
            {
                return false;
            }
            float64_t result;
            if (!_number_to_float64(lexed.start, lexed.end, &result))
            {
                _reader_fail_expected(reader, lexed, "a number it can convert");
                return false;
            }
            *value = result;
            return true;
        }

        bool read_float32(reader_t *reader, float32_t *value)
        {
            _lexed_t lexed;
            if (!_read_number(reader, &lexed))
            {
                return false;
            }
            float32_t result;
            if (!_number_to_float32(lexed.start, lexed.end, &result))
            {
                _reader_fail_expected(reader, lexed, "a number it can convert");
                return false;
            }
            float64_t wide;
            if (isinf(result) && _number_to_float64(lexed.start, lexed.end, &wide) && !isinf(wide)) // `inf` is a number the format writes; 1e39 is not a float32
            {
                _reader_fail_expected(reader, lexed, "a number in float32 range");
                return false;
            }
            *value = result;
            return true;
        }

        static bool _read_integer(reader_t *reader, const char *expected, bool *negative, uint64_t *magnitude)
        {
            _lexed_t lexed;
            if (!_read_number(reader, &lexed))
            {
                return false;
            }
            bool overflow;
            if (!_number_to_integer(lexed.start, lexed.end, negative, magnitude, &overflow))
            {
                _reader_fail_expected(reader, lexed, "an integer");
                return false;
            }
            if (overflow)
            {
                char message[64];
                snprintf(message, sizeof(message), "%s in range", expected);
                _reader_fail_expected(reader, lexed, message);
                return false;
            }
            return true;
        }

        static bool _range_fail(reader_t *reader, const char *expected)
        {
            char message[64];
            snprintf(message, sizeof(message), "expects %s in range", expected);
            _reader_fail(reader, nullptr, message);
            return false;
        }

        bool read_int64(reader_t *reader, int64_t *value)
        {
            bool negative;
            uint64_t magnitude;
            if (!_read_integer(reader, "an int64", &negative, &magnitude))
            {
                return false;
            }
            if (negative)
            {
                if (magnitude > (uint64_t)INT64_MAX + 1)
                {
                    return _range_fail(reader, "an int64");
                }
                *value = magnitude == (uint64_t)INT64_MAX + 1 ? INT64_MIN : -(int64_t)magnitude;
                return true;
            }
            if (magnitude > (uint64_t)INT64_MAX)
            {
                return _range_fail(reader, "an int64");
            }
            *value = (int64_t)magnitude;
            return true;
        }

        bool read_uint64(reader_t *reader, uint64_t *value)
        {
            bool negative;
            uint64_t magnitude;
            if (!_read_integer(reader, "a uint64", &negative, &magnitude))
            {
                return false;
            }
            if (negative && magnitude != 0)
            {
                return _range_fail(reader, "a uint64");
            }
            *value = magnitude;
            return true;
        }

        bool read_int32(reader_t *reader, int32_t *value)
        {
            bool negative;
            uint64_t magnitude;
            if (!_read_integer(reader, "an int32", &negative, &magnitude))
            {
                return false;
            }
            if (negative ? magnitude > (uint64_t)INT32_MAX + 1 : magnitude > (uint64_t)INT32_MAX)
            {
                return _range_fail(reader, "an int32");
            }
            *value = negative ? (int32_t)(-(int64_t)magnitude) : (int32_t)magnitude;
            return true;
        }

        bool read_uint32(reader_t *reader, uint32_t *value)
        {
            bool negative;
            uint64_t magnitude;
            if (!_read_integer(reader, "a uint32", &negative, &magnitude))
            {
                return false;
            }
            if ((negative && magnitude != 0) || magnitude > UINT32_MAX)
            {
                return _range_fail(reader, "a uint32");
            }
            *value = (uint32_t)magnitude;
            return true;
        }

        bool read_bool(reader_t *reader, bool *value)
        {
            _lexed_t lexed;
            if (!_next_token(reader, &lexed))
            {
                return false;
            }
            string_t text = _span(lexed.start, lexed.end);
            if (lexed.kind == token_t::identifier && string_equals(text, string("true")))
            {
                *value = true;
                return true;
            }
            if (lexed.kind == token_t::identifier && string_equals(text, string("false")))
            {
                *value = false;
                return true;
            }
            _reader_fail_expected(reader, lexed, "true or false");
            return false;
        }

        bool read_identifier(reader_t *reader, string_t *value)
        {
            _lexed_t lexed;
            if (!_next_token(reader, &lexed))
            {
                return false;
            }
            if (lexed.kind != token_t::identifier)
            {
                _reader_fail_expected(reader, lexed, "an identifier");
                return false;
            }
            *value = _span(lexed.start, lexed.end);
            return true;
        }

        bool read_text(reader_t *reader, allocator_t *allocator, string_t *value)
        {
            _lexed_t lexed;
            if (!_next_token(reader, &lexed))
            {
                return false;
            }
            if (lexed.kind != token_t::string)
            {
                _reader_fail_expected(reader, lexed, "a string");
                return false;
            }
            const char *error_at = nullptr;
            string_t result;
            if (!_unescape(allocator, lexed.start, lexed.end, &result, &error_at))
            {
                if (error_at)
                {
                    _reader_fail(reader, error_at, "has an invalid escape sequence");
                }
                else
                {
                    _reader_refused(reader, lexed.start, "could not be read: the room for it was refused");
                }
                return false;
            }
            *value = result;
            return true;
        }

        bool read_enum(reader_t *reader, const char *const *names, uint32_t count, uint32_t *value)
        {
            _lexed_t lexed;
            if (!_next_token(reader, &lexed))
            {
                return false;
            }
            string_t text = _span(lexed.start, lexed.end);
            if (lexed.kind == token_t::identifier)
            {
                for (uint32_t name_index = 0; name_index < count; name_index++)
                {
                    if (string_equals(text, string(names[name_index])))
                    {
                        *value = name_index;
                        return true;
                    }
                }
            }
            char expected[288];
            int written = snprintf(expected, sizeof(expected), "one of");
            for (uint32_t name_index = 0; name_index < count && written < (int)sizeof(expected) - 8; name_index++)
            {
                written += snprintf(expected + written, sizeof(expected) - (size_t)written, "%s %s", name_index ? "," : "", names[name_index]);
            }
            _reader_fail_expected(reader, lexed, expected);
            return false;
        }

        bool read_end(reader_t *reader)
        {
            _lexed_t lexed;
            if (!_next_token(reader, &lexed))
            {
                return false;
            }
            if (lexed.kind != token_t::end)
            {
                _reader_fail_expected(reader, lexed, "nothing more");
                return false;
            }
            return true;
        }

        // `cause`: a room refused, or the value's own failure
        static bool _entry_fail(const entry_t &attribute, const char *path, const char *message, failure_cause_t cause, failure_t *failure)
        {
            if (failure)
            {
                failure->line = attribute.line;
                failure->column = 0;
                failure->offset = 0;
                snprintf(failure->message, sizeof(failure->message), "'%.*s' %s", (int)attribute.key.length, attribute.key.data, message);
                failure->cause = cause;
                return false;
            }
            char position[filesystem::MAXIMUM_PATH + 32];
            _position(position, sizeof(position), path, attribute.line, 0);
            set_error("%s: '%.*s' %s", position, (int)attribute.key.length, attribute.key.data, message);
            return false;
        }

        bool _read_bytes(const entry_t &attribute, const char *path, allocator_t *allocator, uint8_t **data, size_t *size, failure_t *failure)
        {
            const char *inline_start = nullptr;
            const char *inline_end = nullptr;
            if (attribute.rows.length == 0 && attribute.value.length)
            {
                reader_t reader = read(attribute);
                reader.path = path;
                reader._failure = failure;
                _lexed_t lexed;
                if (!_next_token(&reader, &lexed))
                {
                    return false;
                }
                if (lexed.kind != token_t::string)
                {
                    _reader_fail_expected(&reader, lexed, "a base64 string or rows");
                    return false;
                }
                inline_start = lexed.start;
                inline_end = lexed.end;
                if (!read_end(&reader))
                {
                    return false;
                }
            }
            // two passes: measure, then decode into an exact allocation
            _base64_decoder_t decoder = {};
            for (uint32_t pass = 0; pass < 2; pass++)
            {
                if (inline_start)
                {
                    _base64_decode_chunk(&decoder, inline_start, (size_t)(inline_end - inline_start));
                }
                for (uint32_t row_index = 0; row_index < attribute.rows.length && !decoder.invalid; row_index++)
                {
                    _base64_decode_chunk(&decoder, attribute.rows.data[row_index].text.data, attribute.rows.data[row_index].text.length);
                }
                if (decoder.invalid)
                {
                    return _entry_fail(attribute, path, "is not valid base64", failure_cause_t::text, failure);
                }
                if (pass == 0)
                {
                    if (decoder.written == 0)
                    {
                        *data = nullptr;
                        *size = 0;
                        return true;
                    }
                    size_t total = decoder.written;
                    decoder = {};
                    decoder.out = (uint8_t *)allocate(allocator, total + 1, 1);
                    if (!decoder.out)
                    {
                        return _entry_fail(attribute, path, "could not be read: the room for its bytes was refused", failure_cause_t::refused, failure); // *data untouched
                    }
                }
            }
            decoder.out[decoder.written] = 0;
            *data = decoder.out;
            *size = decoder.written;
            return true;
        }

        bool read_bytes(const entry_t &attribute, allocator_t *allocator, uint8_t **data, size_t *size)
        {
            return _read_bytes(attribute, nullptr, allocator, data, size, nullptr);
        }

        bool read_block_text(const entry_t &attribute, allocator_t *allocator, string_t *text)
        {
            size_t total = 0;
            for (uint32_t row_index = 0; row_index < attribute.rows.length; row_index++)
            {
                total += attribute.rows.data[row_index].text.length + (row_index ? 1 : 0);
            }
            char *joined = (char *)allocate(allocator, total + 1, 1);
            if (!joined)
            {
                return _entry_fail(attribute, nullptr, "could not be read: the room for its text was refused", failure_cause_t::refused, nullptr); // *text untouched
            }
            size_t written = 0;
            for (uint32_t row_index = 0; row_index < attribute.rows.length; row_index++)
            {
                if (row_index)
                {
                    joined[written++] = '\n';
                }
                const row_t &row = attribute.rows.data[row_index];
                if (row.text.length)
                {
                    memcpy(joined + written, row.text.data, row.text.length);
                }
                written += row.text.length;
            }
            joined[written] = 0;
            *text = {joined, (uint32_t)written};
            return true;
        }

        // ---- record-level readers ---------------------------------------------------------

        bool read_float32(const record_t &record, string_t key, float32_t *value)
        {
            reader_t reader = read(record, key);
            float32_t result;
            if (!read_float32(&reader, &result) || !read_end(&reader))
            {
                return false;
            }
            *value = result;
            return true;
        }

        bool read_float64(const record_t &record, string_t key, float64_t *value)
        {
            reader_t reader = read(record, key);
            float64_t result;
            if (!read_float64(&reader, &result) || !read_end(&reader))
            {
                return false;
            }
            *value = result;
            return true;
        }

        bool read_int32(const record_t &record, string_t key, int32_t *value)
        {
            reader_t reader = read(record, key);
            int32_t result;
            if (!read_int32(&reader, &result) || !read_end(&reader))
            {
                return false;
            }
            *value = result;
            return true;
        }

        bool read_uint32(const record_t &record, string_t key, uint32_t *value)
        {
            reader_t reader = read(record, key);
            uint32_t result;
            if (!read_uint32(&reader, &result) || !read_end(&reader))
            {
                return false;
            }
            *value = result;
            return true;
        }

        bool read_int64(const record_t &record, string_t key, int64_t *value)
        {
            reader_t reader = read(record, key);
            int64_t result;
            if (!read_int64(&reader, &result) || !read_end(&reader))
            {
                return false;
            }
            *value = result;
            return true;
        }

        bool read_uint64(const record_t &record, string_t key, uint64_t *value)
        {
            reader_t reader = read(record, key);
            uint64_t result;
            if (!read_uint64(&reader, &result) || !read_end(&reader))
            {
                return false;
            }
            *value = result;
            return true;
        }

        bool read_bool(const record_t &record, string_t key, bool *value)
        {
            reader_t reader = read(record, key);
            bool result;
            if (!read_bool(&reader, &result) || !read_end(&reader))
            {
                return false;
            }
            *value = result;
            return true;
        }

        bool read_identifier(const record_t &record, string_t key, string_t *value)
        {
            reader_t reader = read(record, key);
            string_t result;
            if (!read_identifier(&reader, &result) || !read_end(&reader))
            {
                return false;
            }
            *value = result;
            return true;
        }

        bool read_text(const record_t &record, string_t key, allocator_t *allocator, string_t *value)
        {
            reader_t reader = read(record, key);
            string_t result;
            if (!read_text(&reader, allocator, &result))
            {
                return false;
            }
            if (!read_end(&reader))
            {
                free(allocator, (void *)result.data, (size_t)result.length + 1);
                return false;
            }
            *value = result;
            return true;
        }

        bool read_enum(const record_t &record, string_t key, const char *const *names, uint32_t count, uint32_t *value)
        {
            reader_t reader = read(record, key);
            uint32_t result;
            if (!read_enum(&reader, names, count, &result) || !read_end(&reader))
            {
                return false;
            }
            *value = result;
            return true;
        }

        bool read_bytes(const record_t &record, string_t key, allocator_t *allocator, uint8_t **data, size_t *size)
        {
            const entry_t *entry = find(record, key);
            if (!entry)
            {
                return false;
            }
            return _read_bytes(*entry, record.path, allocator, data, size, nullptr);
        }

        bool read_block_text(const record_t &record, string_t key, allocator_t *allocator, string_t *text)
        {
            const entry_t *entry = find(record, key);
            if (!entry)
            {
                return false;
            }
            return read_block_text(*entry, allocator, text);
        }
    } // namespace document
} // namespace pyco
