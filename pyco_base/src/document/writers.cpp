// writers.cpp - building a record in memory: its entries (find, add, remove) and the writer
// that appends tokens to one attribute, plus the record-level shorthands over it.

#include "internal.h"

namespace pyco
{
    namespace document
    {
        // ---- records and entries ----------------------------------------------------------

        entry_t *_new_entry(record_t *record, entry_kind_t kind)
        {
            PYCO_ASSERT(record->_allocator != nullptr);
            entry_t *entry = allocate_struct<entry_t>(record->_allocator);
            if (!entry || !list_reserve_more(&record->entries, 1))
            {
                return nullptr; // the record as it was; a record's allocator is its arena, which keeps what was had
            }
            entry->kind = kind;
            list_init(&entry->rows, record->_allocator);
            entry->_index = record->entries.length;
            list_push_reserved(&record->entries) = entry;
            return entry;
        }

        static void _reindex_entries(record_t *record, uint32_t from)
        {
            for (uint32_t entry_index = from; entry_index < record->entries.length; entry_index++)
            {
                record->entries.data[entry_index]->_index = entry_index;
            }
        }

        const entry_t *find_next(const record_t &record, string_t key, const entry_t *after)
        {
            uint32_t start = 0;
            if (after)
            {
                PYCO_ASSERT(after->_index < record.entries.length && record.entries.data[after->_index] == after);
                start = after->_index + 1;
            }
            for (uint32_t entry_index = start; entry_index < record.entries.length; entry_index++)
            {
                const entry_t *entry = record.entries.data[entry_index];
                if (entry->kind == entry_kind_t::attribute && string_equals(entry->key, key))
                {
                    return entry;
                }
            }
            return nullptr;
        }

        const entry_t *find(const record_t &record, string_t key) { return find_next(record, key, nullptr); }
        entry_t *find(record_t *record, string_t key) { return (entry_t *)find_next(*record, key, nullptr); }
        bool has(const record_t &record, string_t key) { return find_next(record, key, nullptr) != nullptr; }

        void remove(record_t *record, string_t key)
        {
            entry_t *entry = find(record, key);
            if (!entry)
            {
                return;
            }
            uint32_t index = entry->_index;
            list_remove_ordered(&record->entries, index);
            _reindex_entries(record, index);
        }

        entry_t *add_comment(record_t *record, string_t text)
        {
            string_t comment = {};
            entry_t *entry = _copy_string(record->_allocator, _trim(text), &comment) ? _new_entry(record, entry_kind_t::comment) : nullptr;
            if (!entry)
            {
                set_error("document: the room for a comment was refused: the record is as it was");
                return nullptr;
            }
            entry->comment = comment;
            return entry;
        }

        entry_t *add_blank(record_t *record)
        {
            entry_t *entry = _new_entry(record, entry_kind_t::blank);
            if (!entry)
            {
                set_error("document: the room for a blank line was refused: the record is as it was");
            }
            return entry;
        }

        // ---- writers ---------------------------------------------------------------------

        // A writer's room refused: said once, nothing more written, and write_end commits nothing.
        static void _writer_refuse(writer_t *writer)
        {
            if (!writer->_refused)
            {
                writer->_refused = true;
                set_error("document: the room to write the attribute '%.*s' was refused: the record is left as it was", (int)writer->_key.length, writer->_key.data ? writer->_key.data : "");
            }
        }

        // Nothing of the record is touched here: the attribute is found or added by write_end, once what it holds is had.
        static writer_t _writer_for(record_t *record, string_t key, bool append, uint32_t at)
        {
            writer_t writer = {};
            writer.record = record;
            writer._append = append;
            writer._at = at;
            allocator_t *scratch = allocator_temporary();
            list_init(&writer._text, scratch, 64);
            list_init(&writer._rows, scratch);
            list_init(&writer._row_ends, scratch);
            if (!_copy_string(scratch, key, &writer._key))
            {
                writer._key = {};
                _writer_refuse(&writer);
            }
            return writer;
        }

        writer_t write(record_t *record, string_t key) { return _writer_for(record, key, false, UINT32_MAX); }

        writer_t append(record_t *record, string_t key) { return _writer_for(record, key, true, UINT32_MAX); }

        writer_t insert(record_t *record, uint32_t index, string_t key) { return _writer_for(record, key, true, index); }

        static void _writer_raw(writer_t *writer, const char *text, size_t length)
        {
            PYCO_ASSERT(!writer->_ended);
            if (writer->_refused)
            {
                return;
            }
            if (!list_reserve_more(&writer->_text, (uint32_t)length))
            {
                _writer_refuse(writer);
                return;
            }
            memcpy(writer->_text.data + writer->_text.length, text, length);
            writer->_text.length += (uint32_t)length;
        }

        static void _writer_token(writer_t *writer, const char *text, size_t length)
        {
            if (writer->_tokens)
            {
                _writer_raw(writer, ", ", 2);
            }
            _writer_raw(writer, text, length);
            writer->_tokens++;
        }

        void write_float32(writer_t *writer, float32_t value)
        {
            char buffer[NUMBER_BUFFER];
            uint32_t length = float32_to_round_trip_string(buffer, sizeof(buffer), value);
            _writer_token(writer, buffer, (size_t)length);
        }

        void write_float64(writer_t *writer, float64_t value)
        {
            char buffer[NUMBER_BUFFER];
            uint32_t length = float64_to_round_trip_string(buffer, sizeof(buffer), value);
            _writer_token(writer, buffer, (size_t)length);
        }

        void write_int32(writer_t *writer, int32_t value)
        {
            char buffer[NUMBER_BUFFER];
            uint32_t length = int64_to_string(buffer, sizeof(buffer), value);
            _writer_token(writer, buffer, length);
        }

        void write_uint32(writer_t *writer, uint32_t value)
        {
            char buffer[NUMBER_BUFFER];
            uint32_t length = uint64_to_string(buffer, sizeof(buffer), value);
            _writer_token(writer, buffer, length);
        }

        void write_int64(writer_t *writer, int64_t value)
        {
            char buffer[NUMBER_BUFFER];
            uint32_t length = int64_to_string(buffer, sizeof(buffer), value);
            _writer_token(writer, buffer, length);
        }

        void write_uint64(writer_t *writer, uint64_t value)
        {
            char buffer[NUMBER_BUFFER];
            uint32_t length = uint64_to_string(buffer, sizeof(buffer), value);
            _writer_token(writer, buffer, length);
        }

        void write_bool(writer_t *writer, bool value)
        {
            if (value)
            {
                _writer_token(writer, "true", 4);
            }
            else
            {
                _writer_token(writer, "false", 5);
            }
        }

        void write_identifier(writer_t *writer, string_t value)
        {
            PYCO_ASSERT(_is_identifier(value));
            _writer_token(writer, value.data, value.length);
        }

        void write_text(writer_t *writer, string_t value)
        {
            if (writer->_tokens)
            {
                _writer_raw(writer, ", ", 2);
            }
            size_t escaped = _escaped_length(value);
            if (writer->_refused)
            {
                return;
            }
            if (!list_reserve_more(&writer->_text, (uint32_t)escaped + 2))
            {
                _writer_refuse(writer);
                return;
            }
            char *out = writer->_text.data + writer->_text.length;
            out[0] = '"';
            size_t written = _escape_into(out + 1, value);
            out[1 + written] = '"';
            writer->_text.length += (uint32_t)written + 2;
            writer->_tokens++;
        }

        void write_enum(writer_t *writer, const char *const *names, uint32_t count, uint32_t value)
        {
            PYCO_ASSERT(value < count);
            PYCO_UNUSED(count);
            write_identifier(writer, string(names[value]));
        }

        // The line built, kept as the writer's next row until write_end.
        static void _writer_commit_row(writer_t *writer)
        {
            if (!writer->_refused)
            {
                if (list_reserve_more(&writer->_rows, writer->_text.length) && list_reserve_more(&writer->_row_ends, 1))
                {
                    if (writer->_text.length)
                    {
                        memcpy(writer->_rows.data + writer->_rows.length, writer->_text.data, writer->_text.length);
                    }
                    writer->_rows.length += writer->_text.length;
                    list_push_reserved(&writer->_row_ends) = writer->_rows.length;
                }
                else
                {
                    _writer_refuse(writer);
                }
            }
            list_clear(&writer->_text);
            writer->_tokens = 0;
        }

        void write_line(writer_t *writer)
        {
            PYCO_ASSERT(!writer->_ended);
            _writer_commit_row(writer);
            writer->_block = true;
        }

        // Every room in the record's allocator had - the rows, their texts, the value, and for a new attribute its
        // struct, its key and its place in the record - before the attribute is replaced or added. A record's
        // allocator is its document's arena, so what a refusal leaves behind is the arena's, as a replaced value is.
        static bool _writer_commit(writer_t *writer)
        {
            record_t *record = writer->record;
            allocator_t *allocator = record->_allocator;
            list_t<row_t> rows = {};
            list_init(&rows, allocator);
            string_t value = {};
            uint32_t row_count = writer->_block ? writer->_row_ends.length : 0;
            bool had = list_reserve(&rows, row_count);
            uint32_t begin = 0;
            for (uint32_t row_index = 0; had && row_index < row_count; row_index++)
            {
                uint32_t end = writer->_row_ends.data[row_index];
                row_t &row = list_push_reserved(&rows);
                had = _copy_string(allocator, _span(writer->_rows.data + begin, writer->_rows.data + end), &row.text);
                begin = end;
            }
            if (had && !writer->_block)
            {
                had = _copy_string(allocator, _span(writer->_text.data, writer->_text.data + writer->_text.length), &value);
            }
            entry_t *entry = writer->_append ? nullptr : find(record, writer->_key);
            entry_t *made = nullptr;
            string_t key = {};
            if (had && !entry)
            {
                made = allocate_struct<entry_t>(allocator);
                had = made && _copy_string(allocator, writer->_key, &key) && list_reserve_more(&record->entries, 1);
            }
            if (!had)
            {
                list_free(&rows);
                _writer_refuse(writer);
                return false;
            }
            if (made)
            {
                // at its place - the end, or insert()'s, where an index past the count is list_insert_reserved's to stop
                uint32_t at = writer->_at == UINT32_MAX ? record->entries.length : writer->_at;
                made->kind = entry_kind_t::attribute;
                made->key = key;
                list_insert_reserved(&record->entries, at, made);
                _reindex_entries(record, at);
                entry = made;
            }
            list_free(&entry->rows);
            entry->rows = rows;
            entry->value = value;
            entry->source = {};
            writer->entry = entry;
            return true;
        }

        bool write_end(writer_t *writer)
        {
            PYCO_ASSERT(!writer->_ended);
            writer->_ended = true;
            if (writer->_block && writer->_text.length)
            {
                _writer_commit_row(writer);
            }
            bool committed = !writer->_refused && _writer_commit(writer);
            list_free(&writer->_text);
            list_free(&writer->_rows);
            list_free(&writer->_row_ends);
            if (writer->_key.data)
            {
                free(allocator_temporary(), (void *)writer->_key.data, writer->_key.length + 1);
            }
            return committed;
        }

        bool write_bytes(record_t *record, string_t key, const void *data, size_t size)
        {
            size_t encoded_length = _base64_encoded_length(size);
            char *encoded = (char *)allocate(allocator_temporary(), encoded_length + 1, 1);
            writer_t writer = write(record, key);
            if (!encoded)
            {
                _writer_refuse(&writer); // its encoding's room: the record left as it was, said
                return write_end(&writer);
            }
            _base64_encode((const uint8_t *)data, size, encoded);
            if (encoded_length <= BYTES_ROW_COLUMNS)
            {
                write_text(&writer, {encoded, (uint32_t)encoded_length});
            }
            else
            {
                for (size_t offset = 0; offset < encoded_length; offset += BYTES_ROW_COLUMNS)
                {
                    size_t length = minimum<size_t>(BYTES_ROW_COLUMNS, encoded_length - offset);
                    _writer_raw(&writer, encoded + offset, length);
                    write_line(&writer);
                }
            }
            return write_end(&writer);
        }

        bool write_block_text(record_t *record, string_t key, string_t text)
        {
            writer_t writer = write(record, key);
            const char *cursor = text.data;
            const char *end = text.data + text.length;
            for (;;)
            {
                const char *newline = cursor < end ? (const char *)memchr(cursor, '\n', (size_t)(end - cursor)) : nullptr;
                const char *segment_end = newline ? newline : end;
                _writer_raw(&writer, cursor, (size_t)(segment_end - cursor));
                write_line(&writer);
                if (!newline)
                {
                    break;
                }
                cursor = newline + 1;
            }
            return write_end(&writer);
        }

        bool write_float32(record_t *record, string_t key, float32_t value)
        {
            writer_t writer = write(record, key);
            write_float32(&writer, value);
            return write_end(&writer);
        }

        bool write_float64(record_t *record, string_t key, float64_t value)
        {
            writer_t writer = write(record, key);
            write_float64(&writer, value);
            return write_end(&writer);
        }

        bool write_int32(record_t *record, string_t key, int32_t value)
        {
            writer_t writer = write(record, key);
            write_int32(&writer, value);
            return write_end(&writer);
        }

        bool write_uint32(record_t *record, string_t key, uint32_t value)
        {
            writer_t writer = write(record, key);
            write_uint32(&writer, value);
            return write_end(&writer);
        }

        bool write_int64(record_t *record, string_t key, int64_t value)
        {
            writer_t writer = write(record, key);
            write_int64(&writer, value);
            return write_end(&writer);
        }

        bool write_uint64(record_t *record, string_t key, uint64_t value)
        {
            writer_t writer = write(record, key);
            write_uint64(&writer, value);
            return write_end(&writer);
        }

        bool write_bool(record_t *record, string_t key, bool value)
        {
            writer_t writer = write(record, key);
            write_bool(&writer, value);
            return write_end(&writer);
        }

        bool write_identifier(record_t *record, string_t key, string_t value)
        {
            writer_t writer = write(record, key);
            write_identifier(&writer, value);
            return write_end(&writer);
        }

        bool write_text(record_t *record, string_t key, string_t value)
        {
            writer_t writer = write(record, key);
            write_text(&writer, value);
            return write_end(&writer);
        }

        bool write_enum(record_t *record, string_t key, const char *const *names, uint32_t count, uint32_t value)
        {
            writer_t writer = write(record, key);
            write_enum(&writer, names, count, value);
            return write_end(&writer);
        }
    } // namespace document
} // namespace pyco
