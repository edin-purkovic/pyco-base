// format.cpp - a record written out: one formatter over a sink that is either a growing buffer
// (write) or a staged file (save, append), so the two paths cannot disagree about the text.

#include "internal.h"

namespace pyco
{
    namespace document
    {
        // ---- formatter: records to a sink -------------------------------------------------

        void _sink_flush(_sink_t *sink)
        {
            if (sink->staged && !sink->failed)
            {
                if (filesystem::write(sink->file, sink->staging, sink->staged) != sink->staged)
                {
                    sink->failed = true;
                }
            }
            sink->staged = 0;
        }

        void _sink_write(_sink_t *sink, const char *text, size_t length)
        {
            if (sink->buffer)
            {
                if (sink->failed)
                {
                    return;
                }
                if (!list_reserve_more(sink->buffer, (uint32_t)length))
                {
                    // A refused room is the sink failing, as a file's write is: said once, nothing more written.
                    sink->failed = true;
                    set_error("document: the room to write %u more byte(s) of a document was refused", (uint32_t)length);
                    return;
                }
                memcpy(sink->buffer->data + sink->buffer->length, text, length);
                sink->buffer->length += (uint32_t)length;
                return;
            }
            while (length)
            {
                if (sink->staged == sizeof(sink->staging))
                {
                    _sink_flush(sink);
                }
                size_t room = sizeof(sink->staging) - sink->staged;
                size_t piece = minimum(room, length);
                memcpy(sink->staging + sink->staged, text, piece);
                sink->staged += piece;
                text += piece;
                length -= piece;
            }
        }

        static void _sink_string(_sink_t *sink, string_t text) { _sink_write(sink, text.data, text.length); }

        static void _sink_begin_line(_sink_t *sink)
        {
            if (sink->lines)
            {
                _sink_write(sink, sink->newline, sink->newline_length);
            }
            sink->lines++;
        }

        static void _sink_quoted(_sink_t *sink, string_t text)
        {
            char buffer[256];
            size_t escaped = _escaped_length(text);
            char *out = escaped + 2 <= sizeof(buffer) ? buffer : (char *)allocate(allocator_temporary(), escaped + 2, 1);
            if (!out)
            {
                // the sink failing, as a refused room in `_sink_write` is: said once, and a save cancelled
                if (!sink->failed)
                {
                    sink->failed = true;
                    set_error("document: the room to quote a value of %u byte(s) was refused", text.length);
                }
                return;
            }
            out[0] = '"';
            size_t written = _escape_into(out + 1, text);
            out[1 + written] = '"';
            _sink_write(sink, out, written + 2);
        }

        void _emit_record(_sink_t *sink, const record_t &record)
        {
            _sink_begin_line(sink);
            if (record.source.data)
            {
                _sink_string(sink, record.source);
            }
            else
            {
                _sink_string(sink, record.type);
                if (record.name.length)
                {
                    _sink_write(sink, " ", 1);
                    if (_is_identifier(record.name))
                    {
                        _sink_string(sink, record.name);
                    }
                    else
                    {
                        _sink_quoted(sink, record.name);
                    }
                }
                if (record.comment.length)
                {
                    _sink_write(sink, " # ", 3);
                    _sink_string(sink, record.comment);
                }
            }
            for (uint32_t entry_index = 0; entry_index < record.entries.length; entry_index++)
            {
                const entry_t &entry = *record.entries.data[entry_index];
                _sink_begin_line(sink);
                if (entry.source.data)
                {
                    _sink_string(sink, entry.source);
                }
                else
                {
                    switch (entry.kind)
                    {
                    case entry_kind_t::attribute:
                        _sink_write(sink, "- ", 2);
                        _sink_string(sink, entry.key);
                        _sink_write(sink, ":", 1);
                        if (entry.value.length)
                        {
                            _sink_write(sink, " ", 1);
                            _sink_string(sink, entry.value);
                        }
                        if (entry.comment.length)
                        {
                            _sink_write(sink, " # ", 3);
                            _sink_string(sink, entry.comment);
                        }
                        break;
                    case entry_kind_t::comment:
                        _sink_write(sink, "#", 1);
                        if (entry.comment.length)
                        {
                            _sink_write(sink, " ", 1);
                            _sink_string(sink, entry.comment);
                        }
                        break;
                    case entry_kind_t::blank:
                    default:
                        break;
                    }
                }
                for (uint32_t row_index = 0; row_index < entry.rows.length; row_index++)
                {
                    const row_t &row = entry.rows.data[row_index];
                    _sink_begin_line(sink);
                    if (row.source.data)
                    {
                        _sink_string(sink, row.source);
                    }
                    else
                    {
                        _sink_write(sink, "|", 1);
                        if (row.text.length)
                        {
                            _sink_write(sink, " ", 1);
                            _sink_string(sink, row.text);
                        }
                    }
                }
            }
        }

        static void _emit_entries(_sink_t *sink, const list_t<entry_t *> &entries)
        {
            for (uint32_t entry_index = 0; entry_index < entries.length; entry_index++)
            {
                const entry_t &entry = *entries.data[entry_index];
                _sink_begin_line(sink);
                if (entry.source.data)
                {
                    _sink_string(sink, entry.source);
                }
                else if (entry.kind == entry_kind_t::comment)
                {
                    _sink_write(sink, "#", 1);
                    if (entry.comment.length)
                    {
                        _sink_write(sink, " ", 1);
                        _sink_string(sink, entry.comment);
                    }
                }
            }
        }

        void _emit_document(_sink_t *sink, const document_t &document)
        {
            sink->newline = document.crlf ? "\r\n" : "\n";
            sink->newline_length = document.crlf ? 2 : 1;
            _emit_entries(sink, document.preamble);
            for (uint32_t record_index = 0; record_index < document.records.length; record_index++)
            {
                _emit_record(sink, *document.records.data[record_index]);
            }
            if (sink->lines && !document.no_final_newline)
            {
                _sink_write(sink, sink->newline, sink->newline_length);
            }
        }
    } // namespace document
} // namespace pyco
