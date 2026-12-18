// cursor.cpp - the assembler: a header line and its attribute lines into one record, and the
// streaming API over it - open, next, seek, locate, close - plus append, which is the same
// formatter writing one record to the end of a file.

#include "internal.h"

namespace pyco
{
    namespace document
    {
        // ---- assembler ------------------------------------------------------------------

        // type [name] [# comment]; name is an identifier or a string
        static bool _parse_header(cursor_t *cursor, string_t line, uint64_t offset, uint32_t line_number, const char *first, string_t *type, string_t *name, string_t *comment, allocator_t *name_allocator)
        {
            const char *scan = first;
            const char *end = line.data + line.length;
            const char *type_start = scan;
            while (scan < end && _is_identifier_character(*scan))
            {
                scan++;
            }
            *type = _span(type_start, scan);
            if (!_is_identifier(*type) || (scan < end && !_is_space(*scan) && *scan != '#'))
            {
                return _cursor_fail(cursor, line_number, _column(line, type_start), offset, "expected a record type (an identifier)");
            }
            while (scan < end && _is_space(*scan))
            {
                scan++;
            }
            *name = {};
            if (scan < end && *scan != '#')
            {
                if (*scan == '"')
                {
                    const char *name_start = scan + 1;
                    const char *name_end = name_start;
                    while (name_end < end && *name_end != '"')
                    {
                        if (*name_end == '\\' && name_end + 1 < end)
                        {
                            name_end++;
                        }
                        name_end++;
                    }
                    if (name_end >= end)
                    {
                        return _cursor_fail(cursor, line_number, _column(line, scan), offset, "unterminated string in the record name");
                    }
                    const char *error_at = nullptr;
                    if (!_unescape(name_allocator, name_start, name_end, name, &error_at))
                    {
                        return error_at ? _cursor_fail(cursor, line_number, _column(line, error_at), offset, "invalid escape sequence in the record name")
                                        : _cursor_refused(cursor, line_number, _column(line, name_start), offset, "the room for the record name was refused");
                    }
                    scan = name_end + 1;
                }
                else
                {
                    const char *name_start = scan;
                    while (scan < end && _is_identifier_character(*scan))
                    {
                        scan++;
                    }
                    *name = _span(name_start, scan);
                    if (!_is_identifier(*name))
                    {
                        return _cursor_fail(cursor, line_number, _column(line, name_start), offset, "expected a record name (an identifier or a string)");
                    }
                }
                while (scan < end && _is_space(*scan))
                {
                    scan++;
                }
            }
            *comment = {};
            if (scan < end)
            {
                if (*scan != '#')
                {
                    return _cursor_fail(cursor, line_number, _column(line, scan), offset, "unexpected text after the record header");
                }
                *comment = _trim(_span(scan + 1, end));
            }
            return true;
        }

        // - key: value [# comment]
        static bool _parse_attribute(cursor_t *cursor, string_t line, uint64_t offset, uint32_t line_number, const char *first, entry_t *entry)
        {
            const char *scan = first + 1; // past the '-'
            const char *end = line.data + line.length;
            while (scan < end && _is_space(*scan))
            {
                scan++;
            }
            const char *key_start = scan;
            while (scan < end && _is_identifier_character(*scan))
            {
                scan++;
            }
            entry->key = _span(key_start, scan);
            if (!_is_identifier(entry->key))
            {
                return _cursor_fail(cursor, line_number, _column(line, key_start), offset, "expected a key (an identifier) after '-'");
            }
            while (scan < end && _is_space(*scan))
            {
                scan++;
            }
            if (scan == end || *scan != ':')
            {
                return _cursor_fail(cursor, line_number, _column(line, scan), offset, "expected ':' after the key");
            }
            scan++;
            // the comment starts at the first '#' outside a string
            const char *comment = nullptr;
            bool in_string = false;
            for (const char *character = scan; character < end; character++)
            {
                if (in_string)
                {
                    if (*character == '\\')
                    {
                        character++;
                    }
                    else if (*character == '"')
                    {
                        in_string = false;
                    }
                }
                else if (*character == '"')
                {
                    in_string = true;
                }
                else if (*character == '#')
                {
                    comment = character;
                    break;
                }
            }
            entry->value = _trim(_span(scan, comment ? comment : end));
            entry->comment = comment ? _trim(_span(comment + 1, end)) : string_t{};
            // every inline value lexes now, so syntax errors surface at parse time with a position
            const char *cursor_text = entry->value.data;
            const char *value_end = entry->value.data + entry->value.length;
            for (;;)
            {
                _lexed_t lexed;
                const char *error_at = nullptr;
                const char *message = _lex(&cursor_text, value_end, &lexed, &error_at);
                if (message)
                {
                    char text[192];
                    if (strcmp(message, "invalid token") == 0)
                    {
                        // A '|' after the ':' is YAML's block marker, and the one mistake a reader
                        // of that format makes here: the rows are a block only under an attribute
                        // with nothing after its ':', so the message says that rather than only
                        // that the character is not a token.
                        bool block_marker = lexed.start < lexed.end && *lexed.start == '|';
                        snprintf(text, sizeof(text), "invalid token '%.*s'%s", (int)minimum<ptrdiff_t>(lexed.end - lexed.start, 40), lexed.start,
                                 block_marker ? ": a block is the '|' rows under an attribute with nothing after its ':'" : "");
                        message = text;
                    }
                    return _cursor_fail(cursor, line_number, _column(line, error_at), offset, message);
                }
                if (lexed.kind == token_t::end)
                {
                    break;
                }
            }
            return true;
        }

        // Null when its room was refused: the preamble as it was.
        static entry_t *_preamble_entry(cursor_t *cursor, _line_kind_t kind, string_t line, uint32_t line_number)
        {
            size_t size = sizeof(entry_t) + line.length + 1;
            entry_t *entry = list_reserve_more(&cursor->preamble, 1) ? (entry_t *)allocate_zeroed(cursor->allocator, size, alignof(entry_t) > DEFAULT_ALIGNMENT ? alignof(entry_t) : DEFAULT_ALIGNMENT) : nullptr;
            if (!entry)
            {
                return nullptr;
            }
            char *copy = (char *)(entry + 1);
            if (line.length)
            {
                memcpy(copy, line.data, line.length);
            }
            copy[line.length] = 0;
            entry->kind = kind == _line_kind_t::comment ? entry_kind_t::comment : entry_kind_t::blank;
            entry->source = {copy, line.length};
            entry->line = line_number;
            if (kind == _line_kind_t::comment)
            {
                const char *first = nullptr;
                _classify(entry->source, &first);
                entry->comment = _trim(_span(first + 1, copy + line.length));
            }
            entry->_index = cursor->preamble.length;
            list_push_reserved(&cursor->preamble) = entry;
            return entry;
        }

        static void _free_preamble(cursor_t *cursor)
        {
            for (uint32_t entry_index = 0; entry_index < cursor->preamble.length; entry_index++)
            {
                entry_t *entry = cursor->preamble.data[entry_index];
                free(cursor->allocator, entry, sizeof(entry_t) + entry->source.length + 1);
            }
            list_free(&cursor->preamble);
        }

        bool next(cursor_t *cursor, record_t **record)
        {
            if (cursor->failed || cursor->_end)
            {
                return false;
            }
            arena_reset(&cursor->_arena);
            record_t *out = &cursor->_record;
            out->type = {};
            out->name = {};
            out->comment = {};
            out->source = {};
            out->line = 0;
            out->offset = 0;
            list_clear(&out->entries);

            string_t line;
            uint64_t offset;
            uint32_t line_number;
            const char *first;
            // preamble (comments and blanks before the first record), or the skip after a seek
            for (;;)
            {
                if (!_next_line(cursor, &line, &offset, &line_number))
                {
                    cursor->_end = true;
                    cursor->_started = true;
                    return false;
                }
                _line_kind_t kind = _classify(line, &first);
                if (kind == _line_kind_t::header)
                {
                    _unread_line(cursor, line, offset, line_number);
                    break;
                }
                if (cursor->_resync)
                {
                    continue;
                }
                if (kind == _line_kind_t::blank || kind == _line_kind_t::comment)
                {
                    if (!cursor->_started && !_preamble_entry(cursor, kind, line, line_number))
                    {
                        return _cursor_refused(cursor, line_number, 1, offset, "the room for a line before the first record was refused");
                    }
                    continue;
                }
                return _cursor_fail(cursor, line_number, _column(line, first), offset, kind == _line_kind_t::attribute ? "an attribute before the first record" : "a row before the first record");
            }
            cursor->_started = true;
            cursor->_resync = false;

            _next_line(cursor, &line, &offset, &line_number); // the header just pushed back
            if (!_stable(cursor, line, &line))
            {
                return _cursor_refused(cursor, line_number, 1, offset, "the room for a record's header was refused");
            }
            _classify(line, &first);
            if (!_parse_header(cursor, line, offset, line_number, first, &out->type, &out->name, &out->comment, &cursor->_arena_allocator))
            {
                return false;
            }
            out->source = line;
            out->line = line_number;
            out->offset = offset;

            entry_t *block = nullptr; // the attribute whose rows may follow
            bool after_inline = false;
            for (;;)
            {
                if (!_next_line(cursor, &line, &offset, &line_number))
                {
                    if (cursor->failed)
                    {
                        return false;
                    }
                    break;
                }
                _line_kind_t kind = _classify(line, &first);
                if (kind == _line_kind_t::header)
                {
                    _unread_line(cursor, line, offset, line_number);
                    break;
                }
                if (!_stable(cursor, line, &line))
                {
                    return _cursor_refused(cursor, line_number, 1, offset, "the room for a line was refused");
                }
                _classify(line, &first);
                if (kind == _line_kind_t::row)
                {
                    if (!block)
                    {
                        return _cursor_fail(cursor, line_number, _column(line, first), offset, after_inline ? "rows cannot follow an inline value" : "a row must directly follow an attribute or another row");
                    }
                    const char *text = first + 1;
                    if (text < line.data + line.length && *text == ' ')
                    {
                        text++;
                    }
                    row_t row;
                    row.text = _span(text, line.data + line.length);
                    row.source = line;
                    if (!list_push(&block->rows, row))
                    {
                        return _cursor_refused(cursor, line_number, 1, offset, "the room for a row was refused"); // never a block short of a row
                    }
                    continue;
                }
                entry_t *entry = _new_entry(out, entry_kind_t::attribute);
                if (!entry)
                {
                    return _cursor_refused(cursor, line_number, 1, offset, "the room for an attribute was refused");
                }
                entry->source = line;
                entry->line = line_number;
                block = nullptr;
                after_inline = false;
                switch (kind)
                {
                case _line_kind_t::blank:
                    entry->kind = entry_kind_t::blank;
                    break;
                case _line_kind_t::comment:
                    entry->kind = entry_kind_t::comment;
                    entry->comment = _trim(_span(first + 1, line.data + line.length));
                    break;
                case _line_kind_t::attribute:
                default:
                    if (!_parse_attribute(cursor, line, offset, line_number, first, entry))
                    {
                        return false;
                    }
                    block = entry->value.length == 0 ? entry : nullptr;
                    after_inline = entry->value.length != 0;
                    break;
                }
            }
            *record = out;
            return true;
        }

        // False on a refused copy of its path: said into `failure` where one was asked for - a parse's quiet door -
        // else error(); the cursor `= {}`, holding nothing. Never a cursor with its path lost.
        static bool _init_cursor(cursor_t *cursor, allocator_t *allocator, const char *path, failure_t *failure)
        {
            *cursor = {};
            allocator = allocator ? allocator : allocator_default();
            char *copy = path ? string_duplicate(allocator, path) : nullptr;
            if (path && !copy)
            {
                if (failure)
                {
                    snprintf(failure->message, sizeof(failure->message), "the room for its path was refused");
                    failure->cause = failure_cause_t::refused;
                }
                else
                {
                    set_error("%s: the room for its path was refused", path);
                }
                return false;
            }
            cursor->allocator = allocator;
            cursor->path = copy;
            cursor->_file_size = -1;
            arena_init(&cursor->_arena, cursor->allocator, ARENA_BLOCK_SIZE);
            cursor->_arena_allocator = arena_allocator(&cursor->_arena);
            list_init(&cursor->_record.entries, cursor->allocator, 16);
            cursor->_record._allocator = &cursor->_arena_allocator;
            cursor->_record.path = cursor->path;
            list_init(&cursor->preamble, cursor->allocator);
            list_init(&cursor->_carry, cursor->allocator);
            cursor->_line = 1;
            return true;
        }

        bool open(allocator_t *allocator, const char *path, cursor_t *cursor)
        {
            filesystem::file_t file = filesystem::open(path, filesystem::file_mode_t::read);
            if (!filesystem::is_open(file))
            {
                *cursor = {};
                return false;
            }
            if (!_init_cursor(cursor, allocator, path, nullptr))
            {
                filesystem::close(file);
                return false;
            }
            cursor->_file = file;
            cursor->_file_size = filesystem::size(file);
            cursor->_chunk = (char *)allocate(cursor->allocator, CHUNK_SIZE, 1);
            if (!cursor->_chunk)
            {
                set_error("document::open(%s): the room to read it was refused", path);
                close(cursor);
                *cursor = {};
                return false;
            }
            return true;
        }

        bool open_text(allocator_t *allocator, const char *text, size_t length, cursor_t *cursor, const char *path) { return _open_text(allocator, text, length, cursor, path, nullptr); }

        bool _open_text(allocator_t *allocator, const char *text, size_t length, cursor_t *cursor, const char *path, failure_t *failure)
        {
            if (!_init_cursor(cursor, allocator, path, failure))
            {
                return false;
            }
            cursor->_text = text ? text : "";
            cursor->_text_length = text ? length : 0;
            if (length >= 3 && (uint8_t)text[0] == 0xef && (uint8_t)text[1] == 0xbb && (uint8_t)text[2] == 0xbf)
            {
                cursor->_text_position = 3;
                cursor->_offset = 3;
            }
            return true;
        }

        // Lands on the first record header at or after `offset`. A line cut by the offset is
        // discarded, a line that starts exactly there is kept (the byte before it decides), so a
        // split into byte ranges visits every record exactly once.
        bool seek(cursor_t *cursor, uint64_t offset)
        {
            list_clear(&cursor->_carry);
            cursor->_has_pending = false;
            cursor->_end = false;
            cursor->failed = false;
            bool partial = false;
            if (cursor->_text)
            {
                cursor->_text_position = (size_t)minimum<uint64_t>(offset, cursor->_text_length);
                offset = cursor->_text_position;
                partial = offset > 0 && cursor->_text[offset - 1] != '\n';
            }
            else
            {
                uint64_t from = offset > 0 ? offset - 1 : 0;
                if (!filesystem::seek(cursor->_file, (int64_t)from))
                {
                    return false;
                }
                cursor->_chunk_length = 0;
                cursor->_chunk_position = 0;
                cursor->_file_read = from;
                if (offset > 0)
                {
                    if (_read_chunk(cursor, false))
                    {
                        partial = cursor->_chunk[0] != '\n';
                        cursor->_chunk_position = 1;
                    }
                    else if (cursor->failed)
                    {
                        return false;
                    }
                    else
                    {
                        cursor->_end = true; // past the end of the file
                    }
                }
            }
            cursor->_offset = offset;
            cursor->_line = offset == 0 ? 1 : 0;
            cursor->_discard_partial = partial;
            cursor->_resync = true;
            cursor->_started = true;
            return true;
        }

        bool locate(cursor_t *cursor, string_t type, string_t name, uint64_t *offset)
        {
            if (cursor->failed)
            {
                return false;
            }
            cursor->_started = true;
            string_t line;
            uint64_t line_offset;
            uint32_t line_number;
            for (;;)
            {
                if (!_next_line(cursor, &line, &line_offset, &line_number))
                {
                    cursor->_end = !cursor->failed; // not found is a lookup miss, not an error: error() untouched
                    return false;
                }
                const char *first;
                if (_classify(line, &first) != _line_kind_t::header)
                {
                    continue;
                }
                const char *end = line.data + line.length;
                if ((size_t)(end - first) < type.length || memcmp(first, type.data, type.length) != 0)
                {
                    continue;
                }
                const char *scan = first + type.length;
                if (scan < end && !_is_space(*scan) && *scan != '#')
                {
                    continue;
                }
                while (scan < end && _is_space(*scan))
                {
                    scan++;
                }
                bool matches;
                if (scan == end || *scan == '#')
                {
                    matches = name.length == 0;
                }
                else if (*scan == '"')
                {
                    const char *name_end = scan + 1;
                    while (name_end < end && *name_end != '"')
                    {
                        if (*name_end == '\\' && name_end + 1 < end)
                        {
                            name_end++;
                        }
                        name_end++;
                    }
                    matches = name_end < end && _unescaped_equals(scan + 1, name_end, name);
                }
                else
                {
                    const char *name_end = scan;
                    while (name_end < end && _is_identifier_character(*name_end))
                    {
                        name_end++;
                    }
                    matches = string_equals(_span(scan, name_end), name);
                }
                if (matches)
                {
                    _unread_line(cursor, line, line_offset, line_number);
                    cursor->_resync = false;
                    cursor->_end = false;
                    *offset = line_offset;
                    return true;
                }
            }
        }

        void close(cursor_t *cursor)
        {
            if (filesystem::is_open(cursor->_file))
            {
                filesystem::close(cursor->_file);
            }
            if (cursor->_chunk)
            {
                free(cursor->allocator, cursor->_chunk, CHUNK_SIZE);
            }
            list_free(&cursor->_carry);
            list_free(&cursor->_record.entries);
            _free_preamble(cursor);
            arena_free(&cursor->_arena);
            if (cursor->path)
            {
                free(cursor->allocator, cursor->path, strlen(cursor->path) + 1);
            }
            *cursor = {};
        }

        bool append(filesystem::file_t file, const record_t &record)
        {
            if (!filesystem::is_open(file))
            {
                set_error("document::append: the file is not open");
                return false;
            }
            _sink_t sink = {};
            sink.file = file;
            sink.newline = "\n";
            sink.newline_length = 1;
            _emit_record(&sink, record);
            _sink_write(&sink, "\n", 1);
            _sink_flush(&sink);
            return !sink.failed;
        }
    } // namespace document
} // namespace pyco
