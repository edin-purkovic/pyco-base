// document.cpp - the DOM: a whole file parsed into an arena that owns every record and every
// string in it, written back out exactly, and the records searched, added and removed.

#include "internal.h"

namespace pyco
{
    namespace document
    {
        // ---- DOM ------------------------------------------------------------------------

        static void _ensure(document_t *document)
        {
            if (document->_arena_allocator.allocate)
            {
                return;
            }
            document->allocator = document->allocator ? document->allocator : allocator_default();
            arena_init(&document->_arena, document->allocator, ARENA_BLOCK_SIZE);
            document->_arena_allocator = arena_allocator(&document->_arena);
            list_init(&document->preamble, &document->_arena_allocator);
            list_init(&document->records, &document->_arena_allocator);
        }

        void destroy(document_t *document)
        {
            arena_free(&document->_arena);
            *document = {};
        }

        void init(allocator_t *allocator, document_t *document) // a live document is released first
        {
            destroy(document);
            document->allocator = allocator;
            _ensure(document);
        }

        // **The reader's adoption**: an entry, a line before the first record and a record, copied from the
        // cursor into the document's arena - each whole, or false on a refused room, and then the parse fails: never a
        // document short of what it read. What a refused adoption had allocated is the arena's, freed with the document.
        static entry_t *_adopt_entry(document_t *document, const entry_t &source)
        {
            entry_t *entry = allocate_struct<entry_t>(&document->_arena_allocator);
            if (!entry)
            {
                return nullptr;
            }
            *entry = source;
            entry->rows = {};
            list_init(&entry->rows, &document->_arena_allocator);
            if (!list_reserve(&entry->rows, source.rows.length))
            {
                return nullptr;
            }
            for (uint32_t row_index = 0; row_index < source.rows.length; row_index++)
            {
                list_push_reserved(&entry->rows) = source.rows.data[row_index];
            }
            return entry;
        }

        static bool _adopt_preamble(document_t *document, const cursor_t &cursor)
        {
            for (uint32_t entry_index = 0; entry_index < cursor.preamble.length; entry_index++)
            {
                const entry_t &source = *cursor.preamble.data[entry_index];
                entry_t *entry = _adopt_entry(document, source);
                if (!entry || !_copy_string(&document->_arena_allocator, source.source, &entry->source) || !list_reserve_more(&document->preamble, 1))
                {
                    return false;
                }
                entry->comment = source.comment.length ? _span(entry->source.data + (source.comment.data - source.source.data), entry->source.data + (source.comment.data - source.source.data) + source.comment.length) : string_t{};
                entry->_index = document->preamble.length;
                list_push_reserved(&document->preamble) = entry;
            }
            return true;
        }

        static bool _adopt_record(document_t *document, const record_t &source)
        {
            record_t *record = allocate_struct<record_t>(&document->_arena_allocator);
            if (!record)
            {
                return false;
            }
            *record = source;
            record->entries = {};
            // a quoted name was unescaped into the cursor's arena
            if (!_copy_string(&document->_arena_allocator, source.name, &record->name))
            {
                return false;
            }
            record->_allocator = &document->_arena_allocator;
            record->path = document->path;
            list_init(&record->entries, &document->_arena_allocator);
            if (!list_reserve(&record->entries, source.entries.length) || !list_reserve_more(&document->records, 1))
            {
                return false;
            }
            for (uint32_t entry_index = 0; entry_index < source.entries.length; entry_index++)
            {
                entry_t *entry = _adopt_entry(document, *source.entries.data[entry_index]);
                if (!entry)
                {
                    return false;
                }
                entry->_index = entry_index;
                list_push_reserved(&record->entries) = entry;
            }
            record->_index = document->records.length;
            list_push_reserved(&document->records) = record;
            return true;
        }

        // A refused room before anything is parsed: said as a parse's failure is - into `failure` where one was asked for,
        // else error() - and the document freed.
        static bool _document_refused(document_t *document, failure_t *failure, const char *path, const char *what)
        {
            if (failure)
            {
                snprintf(failure->message, sizeof(failure->message), "the room for %s was refused", what);
                failure->cause = failure_cause_t::refused;
            }
            else
            {
                set_error("%s: the room for %s was refused", _name_of(path), what);
            }
            destroy(document);
            return false;
        }

        // text lives in the document's arena already: records span into it, nothing is copied twice
        static bool _parse_owned(document_t *document, const char *text, size_t length, failure_t *failure)
        {
            cursor_t cursor;
            if (!_open_text(document->allocator, text, length, &cursor, document->path, failure))
            {
                destroy(document); // said by the open, as `failure` asked
                return false;
            }
            cursor._failure = failure;
            record_t *record = nullptr;
            bool first = true;
            while (next(&cursor, &record))
            {
                if (first && !_adopt_preamble(document, cursor))
                {
                    _cursor_refused(&cursor, record->line, 1, record->offset, "the room to keep the lines before the first record was refused");
                    break;
                }
                first = false;
                if (!_adopt_record(document, *record))
                {
                    _cursor_refused(&cursor, record->line, 1, record->offset, "the room to keep a record was refused");
                    break;
                }
            }
            if (first && !cursor.failed && !_adopt_preamble(document, cursor))
            {
                _cursor_refused(&cursor, 0, 0, 0, "the room to keep a document's lines was refused");
            }
            bool ok = !cursor.failed;
            document->crlf = cursor.crlf;
            document->no_final_newline = cursor.no_final_newline;
            close(&cursor);
            if (!ok)
            {
                destroy(document);
            }
            return ok;
        }

        bool parse(allocator_t *allocator, const char *text, size_t length, document_t *document, const char *path, failure_t *failure)
        {
            if (failure)
            {
                *failure = {}; // untouched by a parse that succeeds: no line and no message
            }
            init(allocator, document);
            document->path = path ? string_duplicate(&document->_arena_allocator, path) : nullptr;
            if (path && !document->path)
            {
                return _document_refused(document, failure, path, "its path"); // never a document with its path lost
            }
            char *copy = (char *)allocate(&document->_arena_allocator, length + 1, 1);
            if (!copy)
            {
                return _document_refused(document, failure, path, "its text");
            }
            if (length)
            {
                memcpy(copy, text, length);
            }
            copy[length] = 0;
            return _parse_owned(document, copy, length, failure);
        }

        bool load(allocator_t *allocator, const char *path, document_t *document, failure_t *failure)
        {
            if (failure)
            {
                *failure = {}; // untouched by a load that succeeds: no line and no message
            }
            init(allocator, document);
            document->path = string_duplicate(&document->_arena_allocator, path);
            if (!document->path)
            {
                return _document_refused(document, failure, path, "its path"); // never a document with its path lost
            }
            size_t length = 0;
            // the file's read, its room told apart: through the allocator that notes a refusal,
            // so a read refused its room is told from a file that could not be read - the filesystem's doors keep their shape
            noted_allocator_t noted = {.backing = &document->_arena_allocator};
            allocator_t reading = noted_allocator(&noted);
            char *text = filesystem::read_text(&reading, path, &length);
            if (!text)
            {
                if (failure)
                {
                    // said by the read, as every filesystem door says its failure; told here too, and why: a room of ours, or
                    // the file not read - not opened, its size unknown, a short read - which is never its text's fault
                    snprintf(failure->message, sizeof(failure->message), "%s", error());
                    failure->cause = noted.refused ? failure_cause_t::refused : failure_cause_t::unread;
                }
                destroy(document);
                return false;
            }
            return _parse_owned(document, text, length, failure); // asked for none: a file the app asked for, its failure the log's
        }

        char *write(allocator_t *allocator, const document_t &document)
        {
            list_t<char> buffer;
            list_init(&buffer, allocator, 4096);
            _sink_t sink = {};
            sink.buffer = &buffer;
            _emit_document(&sink, document);
            if (!sink.failed && !list_push(&buffer, '\0'))
            {
                sink.failed = true;
                set_error("document: the room to end a written document was refused");
            }
            char *exact = sink.failed ? nullptr : (char *)reallocate(allocator, buffer.data, (size_t)buffer.capacity, (size_t)buffer.length, 1);
            if (!exact)
            {
                // A refused room, said where it was: null, and nothing of the text kept. A refused shrink
                // leaves the block as it was, which is the list's, freed at its own size.
                if (!sink.failed)
                {
                    set_error("document: the room for a written document of %u byte(s) was refused", buffer.length);
                }
                list_free(&buffer);
            }
            return exact;
        }

        // A save (filesystem's `replace`). The file used to be opened for writing, which
        // truncates it, and streamed into: a full disk or a crash midway left half a theme, a
        // settings file, a layout. Now the file holds the whole old document or the whole new one.
        bool save(const document_t &document, const char *path)
        {
            filesystem::file_t file = filesystem::open(path, filesystem::file_mode_t::replace);
            if (!filesystem::is_open(file))
            {
                return false;
            }
            _sink_t sink = {};
            sink.file = file;
            _emit_document(&sink, document);
            _sink_flush(&sink);
            if (sink.failed)
            {
                filesystem::close(file); // the save cancelled: the file is as it was
                return false;
            }
            return filesystem::commit(file);
        }

        record_t *find_next(document_t *document, string_t type, const record_t *after)
        {
            uint32_t start = 0;
            if (after)
            {
                PYCO_ASSERT(after->_index < document->records.length && document->records.data[after->_index] == after);
                start = after->_index + 1;
            }
            for (uint32_t record_index = start; record_index < document->records.length; record_index++)
            {
                record_t *record = document->records.data[record_index];
                if (string_equals(record->type, type))
                {
                    return record;
                }
            }
            return nullptr;
        }

        record_t *find(document_t *document, string_t type, string_t name)
        {
            for (uint32_t record_index = 0; record_index < document->records.length; record_index++)
            {
                record_t *record = document->records.data[record_index];
                if (string_equals(record->type, type) && string_equals(record->name, name))
                {
                    return record;
                }
            }
            return nullptr;
        }

        record_t *add(document_t *document, string_t type, string_t name) { return insert(document, document->records.length, type, name); }

        record_t *insert(document_t *document, uint32_t index, string_t type, string_t name)
        {
            PYCO_ASSERT(_is_identifier(type));
            _ensure(document);
            // Every room first - the record, its type and name, its place in `records` - and then the insert: a refused one
            // leaves the document as it was. An index past the count is list_insert_reserved's to stop.
            record_t *record = allocate_struct<record_t>(&document->_arena_allocator);
            string_t type_copy = {};
            string_t name_copy = {};
            if (!record || !_copy_string(&document->_arena_allocator, type, &type_copy) || !_copy_string(&document->_arena_allocator, name, &name_copy) ||
                !list_reserve_more(&document->records, 1))
            {
                // the refusal said first, and what was asked for after it, cut short: a name may be any length
                set_error("document: the room for a record was refused (%.*s '%.*s'): the document is as it was", (int)minimum(type.length, 64u), type.data, (int)minimum(name.length, 64u),
                          name.data ? name.data : "");
                return nullptr;
            }
            record->type = type_copy;
            record->name = name_copy;
            record->path = document->path;
            record->_allocator = &document->_arena_allocator;
            list_init(&record->entries, &document->_arena_allocator);
            list_insert_reserved(&document->records, index, record);
            for (uint32_t record_index = index; record_index < document->records.length; record_index++)
            {
                document->records.data[record_index]->_index = record_index;
            }
            return record;
        }

        void remove(document_t *document, record_t *record)
        {
            uint32_t index = record->_index;
            PYCO_ASSERT(index < document->records.length && document->records.data[index] == record);
            list_remove_ordered(&document->records, index);
            for (uint32_t record_index = index; record_index < document->records.length; record_index++)
            {
                document->records.data[record_index]->_index = record_index;
            }
        }
    } // namespace document
} // namespace pyco
