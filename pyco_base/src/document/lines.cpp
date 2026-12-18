// lines.cpp - the line source under the assembler: memory, or a file read in CHUNK_SIZE chunks,
// handed out one line at a time with its offset and number, pushed back when the assembler has
// read one too far, and classified into the five kinds of line the format has.

#include "internal.h"

namespace pyco
{
    namespace document
    {
        // ---- line source: memory, or a file in chunks -------------------------------------

        static bool _cursor_failure(cursor_t *cursor, uint32_t line, uint32_t column, uint64_t offset, const char *message, failure_cause_t cause)
        {
            cursor->failed = true;
            if (cursor->_failure)
            {
                // A caller that asked for the failure is told it, and the log is not: error() is
                // left as it was (failure_t, pyco_base.h).
                cursor->_failure->line = line;
                cursor->_failure->column = column;
                cursor->_failure->offset = offset;
                snprintf(cursor->_failure->message, sizeof(cursor->_failure->message), "%s", message);
                cursor->_failure->cause = cause;
                return false;
            }
            if (line)
            {
                set_error("%s:%u:%u: %s", _name_of(cursor->path), line, column, message);
            }
            else
            {
                set_error("%s (offset %llu): %s", _name_of(cursor->path), (unsigned long long)offset, message);
            }
            return false;
        }

        bool _cursor_fail(cursor_t *cursor, uint32_t line, uint32_t column, uint64_t offset, const char *message) { return _cursor_failure(cursor, line, column, offset, message, failure_cause_t::text); }

        bool _cursor_refused(cursor_t *cursor, uint32_t line, uint32_t column, uint64_t offset, const char *message) { return _cursor_failure(cursor, line, column, offset, message, failure_cause_t::refused); }

        bool _read_chunk(cursor_t *cursor, bool skip_bom) // the default is on the declaration
        {
            if (cursor->_file_size >= 0 && cursor->_file_read >= (uint64_t)cursor->_file_size)
            {
                return false;
            }
            size_t got = filesystem::read(cursor->_file, cursor->_chunk, CHUNK_SIZE);
            if (got == 0)
            {
                if (cursor->_file_size >= 0)
                {
                    cursor->failed = true; // short of the size we were told: filesystem::read set error()
                }
                return false;
            }
            bool first = cursor->_file_read == 0;
            cursor->_file_read += got;
            cursor->_chunk_length = got;
            cursor->_chunk_position = 0;
            if (skip_bom && first && got >= 3 && (uint8_t)cursor->_chunk[0] == 0xef && (uint8_t)cursor->_chunk[1] == 0xbb && (uint8_t)cursor->_chunk[2] == 0xbf)
            {
                cursor->_chunk_position = 3;
                cursor->_offset = 3;
            }
            return true;
        }

        static void _line_ending(cursor_t *cursor, const char **line_end, const char *line_start, bool had_newline)
        {
            if (*line_end > line_start && (*line_end)[-1] == '\r' && had_newline)
            {
                (*line_end)--;
                if (!cursor->_started && !cursor->crlf && cursor->_offset <= (uint64_t)((*line_end - line_start) + 2) + 3)
                {
                    cursor->crlf = true; // decided on the first line
                }
            }
            if (!had_newline)
            {
                cursor->no_final_newline = true;
            }
        }

        // A line is held as a string_t - 32 bits, with a terminator after a copy of it - so a line
        // past that is a failure of the file, never a length that wraps: the carry below summed it
        // in 32 bits and reserved too little for what it copied. Any number of lines.
        constexpr uint64_t LINE_MAXIMUM_BYTES = UINT32_MAX - 1;
        bool _line_fits(uint64_t bytes) { return bytes <= LINE_MAXIMUM_BYTES; }

        // The next line of the source without its newline; false at the end. The span is valid
        // until the next call.
        static bool _raw_line(cursor_t *cursor, string_t *line, uint64_t *offset, uint32_t *line_number)
        {
            if (cursor->_text)
            {
                if (cursor->_text_position >= cursor->_text_length)
                {
                    return false;
                }
                const char *start = cursor->_text + cursor->_text_position;
                const char *end = cursor->_text + cursor->_text_length;
                const char *newline = (const char *)memchr(start, '\n', (size_t)(end - start));
                const char *line_end = newline ? newline : end;
                if (!_line_fits((uint64_t)(line_end - start)))
                {
                    return _cursor_fail(cursor, cursor->_line, 1, cursor->_offset, "a line longer than a text value can hold");
                }
                *offset = cursor->_offset;
                *line_number = cursor->_line;
                size_t consumed = (size_t)(line_end - start) + (newline ? 1 : 0);
                cursor->_text_position += consumed;
                cursor->_offset += consumed;
                if (cursor->_line)
                {
                    cursor->_line++;
                }
                _line_ending(cursor, &line_end, start, newline != nullptr);
                *line = _span(start, line_end);
                return true;
            }
            list_clear(&cursor->_carry);
            for (;;)
            {
                if (cursor->_chunk_position >= cursor->_chunk_length)
                {
                    if (!_read_chunk(cursor))
                    {
                        if (cursor->failed || cursor->_carry.length == 0)
                        {
                            return false;
                        }
                        // the last line has no newline
                        *offset = cursor->_offset;
                        *line_number = cursor->_line;
                        cursor->_offset += cursor->_carry.length;
                        if (cursor->_line)
                        {
                            cursor->_line++;
                        }
                        const char *start = cursor->_carry.data;
                        const char *line_end = start + cursor->_carry.length;
                        _line_ending(cursor, &line_end, start, false);
                        *line = _span(start, line_end);
                        list_clear(&cursor->_carry); // consumed: the span stays valid until the next call reallocates
                        cursor->_carry.length = (uint32_t)(line_end - start);
                        return true;
                    }
                }
                const char *start = cursor->_chunk + cursor->_chunk_position;
                size_t available = cursor->_chunk_length - cursor->_chunk_position;
                const char *newline = (const char *)memchr(start, '\n', available);
                size_t carried = (size_t)cursor->_carry.length + (newline ? (size_t)(newline - start) : available);
                if (!_line_fits(carried))
                {
                    return _cursor_fail(cursor, cursor->_line, 1, cursor->_offset, "a line longer than a text value can hold");
                }
                if (!newline)
                {
                    if (!list_reserve_more(&cursor->_carry, (uint32_t)available))
                    {
                        return _cursor_refused(cursor, cursor->_line, 1, cursor->_offset, "the room for a line's bytes was refused");
                    }
                    memcpy(cursor->_carry.data + cursor->_carry.length, start, available);
                    cursor->_carry.length += (uint32_t)available;
                    cursor->_chunk_position = cursor->_chunk_length;
                    continue;
                }
                size_t segment = (size_t)(newline - start);
                const char *line_start;
                const char *line_end;
                if (cursor->_carry.length)
                {
                    if (!list_reserve_more(&cursor->_carry, (uint32_t)segment))
                    {
                        return _cursor_refused(cursor, cursor->_line, 1, cursor->_offset, "the room for a line's bytes was refused");
                    }
                    memcpy(cursor->_carry.data + cursor->_carry.length, start, segment);
                    cursor->_carry.length += (uint32_t)segment;
                    line_start = cursor->_carry.data;
                    line_end = line_start + cursor->_carry.length;
                }
                else
                {
                    line_start = start;
                    line_end = newline;
                }
                *offset = cursor->_offset;
                *line_number = cursor->_line;
                cursor->_chunk_position += segment + 1;
                cursor->_offset += cursor->_carry.length ? cursor->_carry.length + 1 : segment + 1;
                if (cursor->_line)
                {
                    cursor->_line++;
                }
                _line_ending(cursor, &line_end, line_start, true);
                *line = _span(line_start, line_end);
                return true;
            }
        }

        bool _next_line(cursor_t *cursor, string_t *line, uint64_t *offset, uint32_t *line_number)
        {
            if (cursor->_has_pending)
            {
                *line = cursor->_pending;
                *offset = cursor->_pending_offset;
                *line_number = cursor->_pending_line;
                cursor->_has_pending = false;
                return true;
            }
            for (;;)
            {
                if (!_raw_line(cursor, line, offset, line_number))
                {
                    return false;
                }
                if (cursor->_discard_partial)
                {
                    cursor->_discard_partial = false;
                    continue;
                }
                return true;
            }
        }

        void _unread_line(cursor_t *cursor, string_t line, uint64_t offset, uint32_t line_number)
        {
            PYCO_ASSERT(!cursor->_has_pending);
            cursor->_pending = line;
            cursor->_pending_offset = offset;
            cursor->_pending_line = line_number;
            cursor->_has_pending = true;
        }

        // A file-fed line lives in the chunk or the carry; the record needs it in its arena.
        bool _stable(cursor_t *cursor, string_t line, string_t *out)
        {
            if (cursor->_text)
            {
                *out = line;
                return true;
            }
            char *copy = (char *)allocate(&cursor->_arena_allocator, (size_t)line.length + 1, 1);
            if (!copy)
            {
                return false; // the caller fails the cursor: a refused room
            }
            if (line.length)
            {
                memcpy(copy, line.data, line.length);
            }
            copy[line.length] = 0;
            *out = {copy, line.length};
            return true;
        }

        _line_kind_t _classify(string_t line, const char **first)
        {
            const char *cursor = line.data;
            const char *end = line.data + line.length;
            while (cursor < end && _is_space(*cursor))
            {
                cursor++;
            }
            *first = cursor;
            if (cursor == end)
            {
                return _line_kind_t::blank;
            }
            switch (*cursor)
            {
            case '#':
                return _line_kind_t::comment;
            case '-':
                return _line_kind_t::attribute;
            case '|':
                return _line_kind_t::row;
            default:
                return _line_kind_t::header;
            }
        }

        uint32_t _column(string_t line, const char *at) { return (uint32_t)(at - line.data) + 1; }
    } // namespace document
} // namespace pyco
