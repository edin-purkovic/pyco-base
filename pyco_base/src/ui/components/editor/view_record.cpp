// view_record.cpp - a code view saved as a .pdoc record and read back.
//
// What a person made in a view - its carets, where it is scrolled, its folds, its find strip, its
// toggles and its navigation stack - written as positional rows, the form graph_write keeps, and
// read back all or nothing. Every place is a line and a byte column, never an offset: on the text
// it was saved over that is exact, and over a text edited since it degrades by line rather than
// landing at the same byte of different text. So no hash of the whole text is kept - it would
// say only "different", and every item would still need its own rule: a place is clamped to the
// text and its carets snapped by the editor, a navigation entry past the end is dropped, and a
// fold is judged by its two lines' fingerprints and the block the text gives there.

#include "internal.h"
#include "../../../internal.h" // the editor's rooms a read has before it touches the view
#include <stdio.h>             // snprintf
#include <float.h>             // FLT_MAX
#include <string.h>

namespace pyco
{
    namespace ui
    {
        static constexpr uint32_t _CODE_VIEW_RECORD_VERSION = 1; // what this writes and the newest this reads

        struct _record_place_t
        {
            uint32_t line, column; // the column in bytes from the line's start
        };

        struct _record_caret_t
        {
            _record_place_t anchor, head;
        };

        struct _record_fold_t
        {
            uint32_t head, last;
            uint32_t head_fingerprint, last_fingerprint;
        };

        // Everything a record says, read before anything of the view is touched.
        struct _view_read_t
        {
            list_t<_record_caret_t> carets;
            code_scroll_t scroll;
            list_t<_record_fold_t> folds;
            code_find_t find;
            bool wrap, wrap_toggled, seen_wrap;
            bool whitespace, whitespace_toggled, seen_whitespace;
            list_t<_record_place_t> navigation;
            uint32_t navigation_index;
        };

        static _record_place_t _place_of(const pyco::text::buffer_t &buffer, uint32_t offset)
        {
            uint32_t line = pyco::text::buffer_line_of(buffer, offset);
            return {line, offset - pyco::text::buffer_line_offset(buffer, line)};
        }

        // A place in the text as it is now: the line clamped to the last, the column to the line's
        // end before its newline. What is inside a cluster is the editor's to snap, where it places.
        static uint32_t _offset_of(const pyco::text::buffer_t &buffer, _record_place_t place)
        {
            uint32_t lines = pyco::text::buffer_line_count(buffer);
            uint32_t line = minimum(place.line, lines ? lines - 1 : 0);
            uint32_t begin = pyco::text::buffer_line_offset(buffer, line);
            uint32_t end = line + 1 < lines ? pyco::text::buffer_line_offset(buffer, line + 1) - 1 : pyco::text::buffer_length(buffer);
            return minimum(begin + minimum(place.column, end - begin), end);
        }

        static void _write_place(document::writer_t *writer, _record_place_t place)
        {
            document::write_uint32(writer, place.line);
            document::write_uint32(writer, place.column);
        }

        static void _write_fold(document::writer_t *writer, const _record_fold_t &fold)
        {
            document::write_uint32(writer, fold.head);
            document::write_uint32(writer, fold.last);
            document::write_uint32(writer, fold.head_fingerprint);
            document::write_uint32(writer, fold.last_fingerprint);
            document::write_line(writer);
        }

        // ---- the writer ---------------------------------------------------------------------------

        bool code_view_write(document::record_t *record, const code_document_t &document, const code_view_t &view)
        {
            if (!record)
            {
                return false;
            }
            bool whole = true; // every attribute written whole: one refused is left as it was, said
            const pyco::text::editor_t &editor = document.editor;
            const pyco::text::buffer_t &buffer = editor.buffer;
            whole = document::write_uint32(record, string("version"), _CODE_VIEW_RECORD_VERSION) && whole;

            document::writer_t carets = document::write(record, string("carets"));
            uint32_t count = pyco::text::editor_caret_count(editor, view.carets);
            for (uint32_t index = 0; index < count; index++)
            {
                pyco::text::caret_t caret = pyco::text::editor_caret(editor, view.carets, index);
                _write_place(&carets, _place_of(buffer, caret.anchor));
                _write_place(&carets, _place_of(buffer, caret.head));
                document::write_line(&carets);
            }
            if (!count)
            {
                _write_place(&carets, {}); // a view not yet shown has the one caret it will be given
                _write_place(&carets, {});
                document::write_line(&carets);
            }
            whole = document::write_end(&carets) && whole;

            code_scroll_t scroll = code_view_scroll(document, view); // the line from its mark, where every edit since has moved it
            document::writer_t place = document::write(record, string("scroll"));
            document::write_uint32(&place, scroll.line);
            document::write_uint32(&place, scroll.row);
            document::write_float32(&place, scroll.fraction);
            document::write_float32(&place, scroll.columns);
            document::write_uint32(&place, scroll.offset); // the top row's byte in its line: what a long wrapped line's place is held by
            whole = document::write_end(&place) && whole;

            // The folds from their marks, the made and the pending together, by head line: what the
            // index would drop - a range deleted, or left on one line - is not written.
            list_t<_record_fold_t> folds = {};
            list_init(&folds, _code_scratch());
            const _code_view_folds_t *set = view._folds;
            uint32_t fold_count = set ? set->folds.length + set->pending.length : 0;
            // Their room first: refused, said, and the record's folds row is left as it was - an old answer
            // whole, never a row of some of them.
            bool folds_had = list_reserve(&folds, fold_count);
            if (!folds_had)
            {
                set_error("ui: code_view_write: the room for %u fold(s) was refused: the record's folds are left as they were", fold_count);
                whole = false;
            }
            for (uint32_t index = 0; folds_had && index < fold_count; index++)
            {
                bool pending = index >= set->folds.length;
                pyco::text::mark_t mark = pending ? set->pending.data[index - set->folds.length].mark : set->folds.data[index];
                uint32_t begin = 0;
                uint32_t end = 0;
                if (!pyco::text::mark_where(editor, mark, nullptr, &begin, &end))
                {
                    continue;
                }
                _record_fold_t fold = {};
                fold.head = pyco::text::buffer_line_of(buffer, begin);
                fold.last = pyco::text::buffer_line_of(buffer, end > begin ? end - 1 : begin);
                if (fold.head >= fold.last)
                {
                    continue;
                }
                // A pending fold keeps the lines it was saved with: it has not been judged against
                // the text yet, and is judged by those when it is.
                fold.head_fingerprint = pending ? set->pending.data[index - set->folds.length].head_fingerprint : _code_line_fingerprint(buffer, fold.head);
                fold.last_fingerprint = pending ? set->pending.data[index - set->folds.length].last_fingerprint : _code_line_fingerprint(buffer, fold.last);
                list_push_reserved(&folds) = fold;                                                                  // within the room had above: past it, stopped in every build
                for (uint32_t at = folds.length - 1; at > 0 && folds.data[at - 1].head > folds.data[at].head; at--) // the pending among the made
                {
                    _record_fold_t moved = folds.data[at - 1];
                    folds.data[at - 1] = folds.data[at];
                    folds.data[at] = moved;
                }
            }
            if (folds_had)
            {
                document::writer_t rows = document::write(record, string("folds"));
                for (uint32_t index = 0; index < folds.length; index++)
                {
                    _write_fold(&rows, folds.data[index]);
                }
                whole = document::write_end(&rows) && whole;
            }
            list_free(&folds);

            document::writer_t find = document::write(record, string("find"));
            document::write_text(&find, string(view.find.query));
            document::write_text(&find, string(view.find.replacement));
            document::write_bool(&find, view.find.open);
            document::write_bool(&find, view.find.replace_mode);
            document::write_bool(&find, view.find.match_case);
            document::write_bool(&find, view.find.whole_word);
            document::write_bool(&find, view.find.regex);
            whole = document::write_end(&find) && whole;

            document::writer_t wrap = document::write(record, string("wrap"));
            document::write_bool(&wrap, view.wrap);
            document::write_bool(&wrap, view.wrap_toggled);
            document::write_bool(&wrap, view.seen_wrap);
            whole = document::write_end(&wrap) && whole;
            document::writer_t whitespace = document::write(record, string("whitespace"));
            document::write_bool(&whitespace, view.whitespace);
            document::write_bool(&whitespace, view.whitespace_toggled);
            document::write_bool(&whitespace, view.seen_whitespace);
            whole = document::write_end(&whitespace) && whole;

            // The navigation stack from its marks: an entry whose place was deleted is one the live
            // stack skips, and it is left out, the index moving down past it as the stack would.
            document::writer_t navigation = document::write(record, string("navigation"));
            uint32_t navigation_index = view.navigation_index;
            for (uint32_t index = 0; index < view.navigation.length; index++)
            {
                uint32_t offset = 0;
                if (!pyco::text::mark_where(editor, view.navigation.data[index], &offset))
                {
                    navigation_index -= index < view.navigation_index ? 1 : 0;
                    continue;
                }
                _write_place(&navigation, _place_of(buffer, offset));
                document::write_line(&navigation);
            }
            whole = document::write_end(&navigation) && whole;
            whole = document::write_uint32(record, string("navigation_index"), navigation_index) && whole;
            return whole;
        }

        // ---- the reader ---------------------------------------------------------------------------

        static bool _refuse(const document::record_t &record, uint32_t line, const char *what)
        {
            set_error("%s:%u: code view: %s", record.path ? record.path : "code view", line, what);
            return false;
        }

        static document::reader_t _reader(const document::record_t &record, const document::entry_t &entry)
        {
            document::reader_t reader = document::read(entry);
            reader.path = record.path;
            return reader;
        }

        static document::reader_t _row(const document::record_t &record, const document::entry_t &entry, uint32_t row)
        {
            document::reader_t reader = document::read_line(entry, row);
            reader.path = record.path;
            return reader;
        }

        static bool _read_place(document::reader_t *reader, _record_place_t *place) { return document::read_uint32(reader, &place->line) && document::read_uint32(reader, &place->column); }

        static bool _read_text_into(const document::record_t &record, const document::entry_t &entry, document::reader_t *reader, char *into, uint32_t capacity, const char *what)
        {
            string_t text = {};
            allocator_t *scratch = _code_scratch();
            if (!document::read_text(reader, scratch, &text))
            {
                return false;
            }
            bool fits = text.length < capacity;
            if (fits)
            {
                memcpy(into, text.data, text.length);
                into[text.length] = 0;
            }
            free(scratch, (void *)text.data, text.length + 1);
            return fits || _refuse(record, entry.line, what);
        }

        // One key's value into `read`. A key's rows are read whole or the key is refused.
        static bool _read_entry(const document::record_t &record, const document::entry_t &entry, _view_read_t *read)
        {
            string_t key = entry.key;
            if (string_equals(key, string("version")))
            {
                return true; // read before every other key
            }
            if (string_equals(key, string("carets")))
            {
                uint32_t rows = document::line_count(entry);
                if (rows == 0 || rows > pyco::text::MAXIMUM_CARETS)
                {
                    return _refuse(record, entry.line, rows ? "more carets than a view holds (text::MAXIMUM_CARETS)" : "`carets` is a block - a row per caret, `anchor line, anchor column, head line, head column` - and a view has one at least");
                }
                for (uint32_t row = 0; row < rows; row++)
                {
                    document::reader_t reader = _row(record, entry, row);
                    _record_caret_t caret = {};
                    if (!_read_place(&reader, &caret.anchor) || !_read_place(&reader, &caret.head) || !document::read_end(&reader))
                    {
                        return false;
                    }
                    if (!list_push(&read->carets, caret))
                    {
                        set_error("ui: code_view_read: the room for %u caret(s) was refused", rows); // the record refused whole
                        return false;
                    }
                }
                return true;
            }
            if (string_equals(key, string("scroll")))
            {
                document::reader_t reader = _reader(record, entry);
                // The top row's byte last, and optional: an older record has four
                // values and reads with it 0, which places that record's line by its row, as it was.
                if (!document::read_uint32(&reader, &read->scroll.line) || !document::read_uint32(&reader, &read->scroll.row) || !document::read_float32(&reader, &read->scroll.fraction) ||
                    !document::read_float32(&reader, &read->scroll.columns) || !(document::at_end(&reader) || document::read_uint32(&reader, &read->scroll.offset)) ||
                    !document::read_end(&reader))
                {
                    return false;
                }
                // Asked as the rest is: a writer never writes either, and the draw clamping them
                // later would make a record that does not say what was saved read as one that does.
                if (!(read->scroll.fraction >= 0.0f && read->scroll.fraction <= 1.0f))
                {
                    return _refuse(record, entry.line, "the scroll's fraction of a row is 0 to 1");
                }
                if (!(read->scroll.columns >= 0.0f && read->scroll.columns <= FLT_MAX))
                {
                    return _refuse(record, entry.line, "the scroll's columns are 0 or more");
                }
                return true;
            }
            if (string_equals(key, string("folds")))
            {
                for (uint32_t row = 0; row < document::line_count(entry); row++)
                {
                    document::reader_t reader = _row(record, entry, row);
                    _record_fold_t fold = {};
                    if (!document::read_uint32(&reader, &fold.head) || !document::read_uint32(&reader, &fold.last) || !document::read_uint32(&reader, &fold.head_fingerprint) ||
                        !document::read_uint32(&reader, &fold.last_fingerprint) || !document::read_end(&reader))
                    {
                        return false;
                    }
                    if (!list_push(&read->folds, fold))
                    {
                        set_error("ui: code_view_read: the room for %u fold(s) was refused", document::line_count(entry)); // the record refused whole
                        return false;
                    }
                }
                return true;
            }
            if (string_equals(key, string("find")))
            {
                document::reader_t reader = _reader(record, entry);
                return _read_text_into(record, entry, &reader, read->find.query, sizeof(read->find.query), "a find query holds 255 bytes") &&
                       _read_text_into(record, entry, &reader, read->find.replacement, sizeof(read->find.replacement), "a replacement holds 255 bytes") &&
                       document::read_bool(&reader, &read->find.open) && document::read_bool(&reader, &read->find.replace_mode) && document::read_bool(&reader, &read->find.match_case) &&
                       document::read_bool(&reader, &read->find.whole_word) &&
                       (document::at_end(&reader) || document::read_bool(&reader, &read->find.regex)) && // a record written before the toggle has none: off
                       document::read_end(&reader);
            }
            if (string_equals(key, string("wrap")) || string_equals(key, string("whitespace")))
            {
                bool wrap = string_equals(key, string("wrap"));
                document::reader_t reader = _reader(record, entry);
                return document::read_bool(&reader, wrap ? &read->wrap : &read->whitespace) && document::read_bool(&reader, wrap ? &read->wrap_toggled : &read->whitespace_toggled) &&
                       document::read_bool(&reader, wrap ? &read->seen_wrap : &read->seen_whitespace) && document::read_end(&reader);
            }
            if (string_equals(key, string("navigation")))
            {
                uint32_t rows = document::line_count(entry);
                if (rows > NAVIGATION_ENTRIES)
                {
                    return _refuse(record, entry.line, "more navigation entries than a view keeps (ui::NAVIGATION_ENTRIES)");
                }
                for (uint32_t row = 0; row < rows; row++)
                {
                    document::reader_t reader = _row(record, entry, row);
                    _record_place_t place = {};
                    if (!_read_place(&reader, &place) || !document::read_end(&reader))
                    {
                        return false;
                    }
                    if (!list_push(&read->navigation, place))
                    {
                        set_error("ui: code_view_read: the room for %u navigation place(s) was refused", rows); // the record refused whole
                        return false;
                    }
                }
                return true;
            }
            if (string_equals(key, string("navigation_index")))
            {
                document::reader_t reader = _reader(record, entry);
                return document::read_uint32(&reader, &read->navigation_index) && document::read_end(&reader);
            }
            char what[128];
            snprintf(what, sizeof(what), "an unknown key '%.*s'", (int)key.length, key.data);
            return _refuse(record, entry.line, what);
        }

        static const char *const _KEYS[] = {"version", "carets", "scroll", "folds", "find", "wrap", "whitespace", "navigation", "navigation_index"};

        // Every key once, the version first and no newer than this reads: a record missing one was
        // not written whole, and one a newer pyco base wrote may mean something else by the rest.
        static bool _read_record(const document::record_t &record, _view_read_t *read)
        {
            const document::entry_t *version = document::find(record, string("version"));
            if (!version)
            {
                return _refuse(record, record.line, "no `version`: a code view record says which form it is in");
            }
            uint32_t number = 0;
            document::reader_t reader = _reader(record, *version);
            if (!document::read_uint32(&reader, &number) || !document::read_end(&reader))
            {
                return false;
            }
            if (number == 0 || number > _CODE_VIEW_RECORD_VERSION)
            {
                char what[128];
                snprintf(what, sizeof(what), "version %u, and this reads 1 to %u", number, _CODE_VIEW_RECORD_VERSION);
                return _refuse(record, version->line, what);
            }
            uint32_t seen = 0;
            for (uint32_t index = 0; index < record.entries.length; index++)
            {
                const document::entry_t &entry = *record.entries.data[index];
                if (entry.kind != document::entry_kind_t::attribute)
                {
                    continue;
                }
                for (uint32_t known = 0; known < PYCO_COUNT_OF(_KEYS); known++)
                {
                    if (string_equals(entry.key, string(_KEYS[known])))
                    {
                        if (seen & (1u << known))
                        {
                            char what[128];
                            snprintf(what, sizeof(what), "`%s` a second time", _KEYS[known]);
                            return _refuse(record, entry.line, what);
                        }
                        seen |= 1u << known;
                    }
                }
                if (!_read_entry(record, entry, read))
                {
                    return false;
                }
            }
            for (uint32_t known = 0; known < PYCO_COUNT_OF(_KEYS); known++)
            {
                if (!(seen & (1u << known)))
                {
                    char what[128];
                    snprintf(what, sizeof(what), "no `%s`", _KEYS[known]);
                    return _refuse(record, record.line, what);
                }
            }
            if (read->navigation_index > read->navigation.length)
            {
                return _refuse(record, document::find(record, string("navigation_index"))->line, "`navigation_index` is past the navigation stack");
            }
            return true;
        }

        // **The read's whole room, had before the view is touched**: the folds' and the pending folds'
        // lists, the editor's marks for every one the read adds - a fold's, a navigation entry's and the top's - the
        // view's navigation list, and the set's carets. Each count is made in 64 bits before it is narrowed: a record past
        // what a list can hold is refused as a refused room is. False, said, the view as it was; the read then answers
        // false, and every insert after a true one is into room had.
        static bool _code_view_read_room(code_document_t *document, code_view_t *view, const _view_read_t &read)
        {
            uint64_t marks = (uint64_t)read.folds.length + read.navigation.length + 1;
            uint32_t navigation = minimum(read.navigation.length, NAVIGATION_ENTRIES);
            if (!view->navigation.allocator)
            {
                list_init(&view->navigation, _code_state(*document)->allocator, 8); // attached before the room is asked, which made it
            }
            if (marks > UINT32_MAX || !_code_view_folds_room(document, view, read.folds.length) || !pyco::text::_editor_marks_room(&document->editor, (uint32_t)marks) ||
                !list_reserve(&view->navigation, navigation) || !pyco::text::_editor_carets_room(&document->editor, view->carets, read.carets.length))
            {
                set_error("ui: code_view_read: the room for the record's %u caret(s), %u fold(s) and %u navigation entr(ies) was refused: the view is left as it was",
                          read.carets.length, read.folds.length, read.navigation.length);
                return false;
            }
            return true;
        }

        bool code_view_read(const document::record_t &record, code_document_t *document, code_view_t *view)
        {
            if (!document || !view)
            {
                return false;
            }
            allocator_t *allocator = _code_scratch(); // scratch for this call, as the writer's
            _view_read_t read = {};
            list_init(&read.carets, allocator, 4);
            list_init(&read.folds, allocator, 8);
            list_init(&read.navigation, allocator, 8);
            // All or nothing: the record read whole, and the view refused or attached, before
            // anything of it is touched - its whole room included, so a refusal
            // there is false with the view as it was, and what is put below goes into room had.
            bool whole = _read_record(record, &read) && attach_code_view(document, view) && _code_view_read_room(document, view, read);
            if (whole)
            {
                pyco::text::editor_t *editor = &document->editor;
                const pyco::text::buffer_t &buffer = editor->buffer;
                pyco::text::caret_t carets[pyco::text::MAXIMUM_CARETS] = {};
                for (uint32_t index = 0; index < read.carets.length; index++)
                {
                    carets[index].anchor = _offset_of(buffer, read.carets.data[index].anchor);
                    carets[index].head = _offset_of(buffer, read.carets.data[index].head);
                }
                pyco::text::editor_set_carets(editor, view->carets, carets, read.carets.length); // snapped to clusters, sorted and merged by the editor
                scroll_code_view(document, view, read.scroll);                                   // after the carets: the place they were saved at is where it goes, wherever they are

                _code_view_folds_clear(document, view); // replaced, never merged
                for (uint32_t index = 0; index < read.folds.length; index++)
                {
                    const _record_fold_t &fold = read.folds.data[index];
                    _code_fold_restore(document, view, fold.head, fold.last, fold.head_fingerprint, fold.last_fingerprint); // into the room had above: its answer let go
                }

                view->find = {};
                memcpy(view->find.query, read.find.query, sizeof(view->find.query));
                memcpy(view->find.replacement, read.find.replacement, sizeof(view->find.replacement));
                view->find.open = read.find.open;
                view->find.replace_mode = read.find.replace_mode;
                view->find.match_case = read.find.match_case;
                view->find.whole_word = read.find.whole_word;
                view->find.regex = read.find.regex;
                view->wrap = read.wrap;
                view->wrap_toggled = read.wrap_toggled;
                view->seen_wrap = read.seen_wrap;
                view->whitespace = read.whitespace;
                view->whitespace_toggled = read.whitespace_toggled;
                view->seen_whitespace = read.seen_whitespace;

                // The stack replaced: an entry past the end of the text is gone, as one whose place an
                // edit deleted is, and the index moves down past every one gone below it.
                for (uint32_t index = 0; index < view->navigation.length; index++)
                {
                    pyco::text::remove_mark(editor, view->navigation.data[index]);
                }
                list_clear(&view->navigation);
                view->navigation_index = 0;
                uint32_t navigation_index = read.navigation_index;
                uint32_t lines = pyco::text::buffer_line_count(buffer);
                for (uint32_t index = 0; index < read.navigation.length; index++)
                {
                    if (read.navigation.data[index].line >= lines)
                    {
                        navigation_index -= index < read.navigation_index ? 1 : 0;
                        continue;
                    }
                    push_code_navigation(document, view, _offset_of(buffer, read.navigation.data[index]));
                }
                view->navigation_index = navigation_index;
            }
            list_free(&read.carets);
            list_free(&read.folds);
            list_free(&read.navigation);
            return whole;
        }
    } // namespace ui
} // namespace pyco
