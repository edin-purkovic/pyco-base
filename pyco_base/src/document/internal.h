#pragma once
// pyco_base/src/document/internal.h - what the files under pyco_base/src/document/ share. The
// module is a pipeline and the files are its stages: lexer.cpp (characters, spans, escapes and
// one token), numbers.cpp (a number token to a value, through core's conversions), base64.cpp (the codec the
// byte attributes are carried in), readers.cpp (the reader API over a token stream),
// writers.cpp (records and entries, and the writer API that builds them), format.cpp (a record
// emitted to a sink - a growing buffer or a staged file), lines.cpp (the line source: memory or
// a file in chunks, and what kind of line each one is), cursor.cpp (the assembler: lines into
// records, and the streaming API over it) and document.cpp (the DOM: parse, load, write, save,
// and the records in it). schema.cpp is a consumer of the DOM and lives here for the two
// helpers it shares - nothing in the format changes for it.
//
// One lexer serves the parse-time validation of inline values and every reader. One line source
// feeds one assembler, whose consumers are the cursor (hands the record out) and the DOM (copies
// it into the arena). One record formatter writes to a sink that is either a growing buffer
// (write) or a file (save, append).

#include "../internal.h"
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <math.h>

namespace pyco
{
    namespace document
    {
        constexpr uint32_t NUMBER_BUFFER = 64;

        struct _lexed_t
        {
            token_t kind;
            const char *start; // the token's text; for a string, the inside of the quotes
            const char *end;
        };

        struct _base64_decoder_t
        {
            uint8_t *out;
            size_t written;
            uint32_t accumulator;
            uint32_t bits;
            bool padded;
            bool invalid;
        };

        struct _sink_t
        {
            list_t<char> *buffer;    // write(): grows
            filesystem::file_t file; // save() / append(): staged
            char staging[8192];
            size_t staged;
            const char *newline;
            size_t newline_length;
            uint32_t lines;
            bool failed;
        };

        enum class _line_kind_t : uint32_t
        {
            blank = 0,
            comment,
            attribute,
            row,
            header,
        };

        // ---- lexer.cpp ------------------------------------------------------------------

        string_t _span(const char *start, const char *end);
        string_t _trim(string_t text);
        bool _is_space(char character);
        bool _is_digit(char character);
        bool _is_identifier_character(char character);
        // `text` copied into `allocator`, 0-terminated: false on a refused room, `*out` untouched. The document's,
        // the schema's and the writer's one copy (_is_identifier is in ../internal.h, since ui asks for that one).
        [[nodiscard]] bool _copy_string(allocator_t *allocator, string_t text, string_t *out);
        const char *_name_of(const char *path); // the path, or "document" for text with none
        size_t _escaped_length(string_t text);
        size_t _escape_into(char *out, string_t text);                                                                    // out has room for _escaped_length(text)
        bool _unescape(allocator_t *allocator, const char *start, const char *end, string_t *out, const char **error_at); // exact size: free(data, length + 1); false with *error_at null: the room refused
        bool _unescaped_equals(const char *start, const char *end, string_t text);
        const char *_lex(const char **cursor_pointer, const char *end, _lexed_t *lexed, const char **error_at); // null on success, else the message
        void _describe(const _lexed_t &lexed, char *buffer, size_t size);
        int _position(char *buffer, size_t size, const char *path, uint32_t line, uint32_t column);

        // ---- numbers.cpp ----------------------------------------------------------------

        bool _number_to_float64(const char *start, const char *end, float64_t *value);
        bool _number_to_float32(const char *start, const char *end, float32_t *value);
        bool _number_to_integer(const char *start, const char *end, bool *negative, uint64_t *magnitude, bool *overflow);

        // ---- base64.cpp -----------------------------------------------------------------

        size_t _base64_encoded_length(size_t size);
        void _base64_encode(const uint8_t *data, size_t size, char *out);
        void _base64_decode_chunk(_base64_decoder_t *decoder, const char *text, size_t length);

        // ---- writers.cpp and format.cpp --------------------------------------------------

        entry_t *_new_entry(record_t *record, entry_kind_t kind); // null when its room was refused: the record as it was
        void _emit_record(_sink_t *sink, const record_t &record);
        void _emit_document(_sink_t *sink, const document_t &document);
        void _sink_flush(_sink_t *sink);
        void _sink_write(_sink_t *sink, const char *text, size_t length);

        // ---- lines.cpp, the line source the assembler reads ------------------------------

        // A cursor failed: by its text (`_cursor_fail`), or by a room refused (`_cursor_refused`) - told
        // apart in a failure that was asked for (`failure_t::refused`), and both said to error() otherwise.
        bool _cursor_fail(cursor_t *cursor, uint32_t line, uint32_t column, uint64_t offset, const char *message);
        bool _cursor_refused(cursor_t *cursor, uint32_t line, uint32_t column, uint64_t offset, const char *message);
        // `open_text`, its refused path said into `failure` where one was asked for (a parse's quiet door), else error()
        bool _open_text(allocator_t *allocator, const char *text, size_t length, cursor_t *cursor, const char *path, failure_t *failure);
        bool _read_bytes(const entry_t &attribute, const char *path, allocator_t *allocator, uint8_t **data, size_t *size, failure_t *failure); // read_bytes, with validate's door: `failure` written in place of set_error
        bool _read_chunk(cursor_t *cursor, bool skip_bom = true);                                                                               // false at the end of the file, or on an error (cursor->failed)
        bool _next_line(cursor_t *cursor, string_t *line, uint64_t *offset, uint32_t *line_number);
        // A line's length is a string_t's, with a terminator after a copy of it: one rule for the
        // text a cursor was handed and for the carry it builds across a file's chunks.
        bool _line_fits(uint64_t bytes);
        void _unread_line(cursor_t *cursor, string_t line, uint64_t offset, uint32_t line_number);
        bool _stable(cursor_t *cursor, string_t line, string_t *out); // a line that outlives the chunk it came from; false when its room was refused
        _line_kind_t _classify(string_t line, const char **first);
        uint32_t _column(string_t line, const char *at);

    } // namespace document
} // namespace pyco
