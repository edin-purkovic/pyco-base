// document.cpp - the code editor's document.
//
// The document is the caller's struct: the buffer, the carets and the undo in one
// `text::editor_t`, the language it is bound to and that language's highlighter, and the two
// things that have to survive an edit without being re-derived - the anchors a breakpoint or a
// bookmark is, and the folds. Both are moved by the buffer's edit journal: an anchor is where
// its text went, a fold whose text was deleted is dropped, and a stale analysis is never
// *wrongly* placed, only old. That mapping is what makes "a stale analysis is never
// wrongly placed" mechanical rather than a promise.
//
// Nothing here declares an element or reads a frame. A test opens a document, edits it, asks
// its anchors and its folds and saves it without a window, which is the point of keeping it out
// of the view.

#include "internal.h"
#include "../../../internal.h" // filesystem's _canonical_path, which tells a refused room from a path that names nothing
#include <stdio.h>             // snprintf
#include <string.h>            // strlen, memcpy

namespace pyco
{
    namespace ui
    {
        // ---- the private table --------------------------------------------------------------

        static const pyco::text::language_t *_language(const code_document_t &document) { return document.language ? document.language : pyco::text::language_plain(); }

        // The language's indentation, from its indent string: spaces of its length,
        // a leading tab tabs of CODE_TAB_COLUMNS, none at all CODE_TAB_COLUMNS spaces. A descriptor is
        // the app's and is not refused here: a longer string is held to CODE_MAXIMUM_INDENT_WIDTH.
        static pyco::text::indentation_t _language_indentation(const code_document_t &document)
        {
            string_t indent = _language(document)->indent;
            if (indent.length && indent.data[0] == '\t')
            {
                return {true, CODE_TAB_COLUMNS, CODE_TAB_COLUMNS};
            }
            uint32_t width = indent.length ? minimum(indent.length, CODE_MAXIMUM_INDENT_WIDTH) : CODE_TAB_COLUMNS;
            return {false, width, width};
        }

        static void _take_indentation(code_document_t *document, pyco::text::indentation_t indentation, code_indentation_source_t source)
        {
            document->indentation = indentation;
            document->indentation_source = source;
        }

        // What a text says under the language's indentation (the guess's fallback): tabs or spaces
        // only when it said the kind - a tie, or nothing indented, is the language's kind and width -
        // and then the guess's width, which for tabs is the language's. The guess is the same over a
        // string or a buffer.
        static void _take_detected(code_document_t *document, pyco::text::indentation_t guess, bool found)
        {
            if (found)
            {
                _take_indentation(document, {guess.tabs, guess.width, guess.width}, code_indentation_source_t::detected);
            }
            else
            {
                _take_indentation(document, _language_indentation(*document), code_indentation_source_t::language);
            }
        }

        // What the language says about editing this text. The view applies its own options
        // (read_only, a length cap) over these every frame; these are the document's half - the
        // indent a Tab writes, the token a comment toggle writes, the brackets that pair, and
        // the ending a newline is written with.
        static pyco::text::editor_options_t _editor_options(const code_document_t &document)
        {
            const pyco::text::language_t *language = _language(document);
            pyco::text::editor_options_t options = document.editor.options;
            options.single_line = false;
            options.line_ending = document.line_ending;
            options.indentation = document.indentation;
            options.comment = language->line_comment;
            options.pairs = language->pairs;
            options.auto_indent = language->auto_indent;
            return options;
        }

        // The state, made on first use. The allocator is the caller's if they named one, else
        // the one the document already has, else the default - the rule every caller-owned
        // struct here follows.
        _code_document_t *_code_ensure(code_document_t *document, allocator_t *allocator)
        {
            if (document->_state)
            {
                return document->_state;
            }
            allocator_t *chosen = allocator ? allocator : (document->editor.allocator ? document->editor.allocator : allocator_default());
            // **Whole or not at all**: the two rooms that can be refused - the table and the
            // highlighter's state table - had before anything of the document changes; what follows them allocates
            // nothing it cannot let go (editor_init's lists are hints, its empty buffer allocates nothing).
            _code_document_t *state = allocate_struct<_code_document_t>(chosen);
            const pyco::text::language_t *language = document->language ? document->language : pyco::text::language_plain();
            bool highlighter_made = state && !document->highlighter.allocator;
            if (!state || (highlighter_made && !pyco::text::highlighter_init(&document->highlighter, chosen, language)))
            {
                if (state)
                {
                    free(chosen, state, sizeof(_code_document_t));
                    document->highlighter = {}; // as it was: never made
                }
                set_error("ui: code_editor: the room for a document's state was refused: the document is left as it was");
                return nullptr;
            }
            state->allocator = chosen;
            document->_state = state;
            document->language = language;
            _take_indentation(document, _language_indentation(*document), code_indentation_source_t::language); // first use: the language's
            if (!document->editor.allocator)
            {
                pyco::text::editor_init(&document->editor, chosen, _editor_options(*document));
            }
            return state;
        }

        // ---- what a provider published, placed ------------------------------------------------
        //
        // Anchors and folds are marks of the editing core, which every edit moves at once.
        // What a provider published is an answer about a past version, kept in that
        // version's bytes and placed through its bridge - so no journal is read
        // here and nothing is dropped for the edits since; only a version past the window is.

        void _code_sync(const code_document_t &document)
        {
            if (document._state)
            {
                _code_analysis_place(document);
            }
        }

        void synchronise_code(code_document_t *document)
        {
            if (document)
            {
                _code_sync(*document);
            }
        }

        // ---- the text -------------------------------------------------------------------------

        // The file's bytes, borrowed by the piece table: freed only after the buffer has been
        // pointed at something else, or it would be freed under the table that is reading it.
        static void _release_original(_code_document_t *state)
        {
            if (state->original.data)
            {
                free(state->allocator, (void *)state->original.data, state->original.length + 1);
            }
            state->original = {};
        }

        static void _code_reload_supersede(code_document_t *document, _code_document_t *state);
        static void _code_disk_clear(_code_document_t *state);

        static void _after_replacement(code_document_t *document, _code_document_t *state)
        {
            _code_reload_supersede(document, state); // a reload running read a file into a text that is gone
            // The anchors and every view's folds and places went with the old text: editor_set_text
            // removes every mark.
            _code_analysis_drop(state); // a different text: what was published is about none of it
            document->saved_mark = pyco::text::editor_undo_mark(document->editor);
        }

        bool set_code_text(code_document_t *document, string_t text, allocator_t *allocator)
        {
            // First, before anything reads the text - detect_line_ending would walk all of it - and
            // before the document is touched.
            if (text.length > pyco::text::BUFFER_MAXIMUM_LENGTH)
            {
                set_error("ui: set_code_text: %u bytes, past the %u a text buffer holds", text.length, pyco::text::BUFFER_MAXIMUM_LENGTH);
                return false;
            }
            _code_document_t *state = _code_ensure(document, allocator);
            if (!state)
            {
                return false; // said, the document as it was
            }
            // The text is set under the options it is read by (its line ending among them), so those go first; refused
            // - the text's copy or its rooms - false, said by the editor, with the old text and the line ending,
            // indentation and options it had put back.
            pyco::text::line_ending_t line_ending = document->line_ending;
            pyco::text::indentation_t indentation = document->indentation;
            code_indentation_source_t indentation_source = document->indentation_source;
            pyco::text::editor_options_t options = document->editor.options;
            document->line_ending = pyco::text::detect_line_ending(text);
            bool found = false;
            pyco::text::indentation_t guess = pyco::text::detect_indentation(text, _language_indentation(*document), &found);
            _take_detected(document, guess, found);
            pyco::text::editor_set_options(&document->editor, _editor_options(*document));
            if (!pyco::text::editor_set_text(&document->editor, text)) // copied: a caller's array may change behind the document
            {
                document->line_ending = line_ending;
                _take_indentation(document, indentation, indentation_source);
                pyco::text::editor_set_options(&document->editor, options);
                return false;
            }
            _release_original(state);
            _after_replacement(document, state);
            _code_disk_clear(state); // a text of no file: its first save is a Save As
            return true;
        }

        static const char *_encoding_name(pyco::text::text_encoding_t encoding)
        {
            switch (encoding)
            {
            case pyco::text::text_encoding_t::utf8:
                return "UTF-8";
            case pyco::text::text_encoding_t::utf16_le:
                return "UTF-16 LE";
            case pyco::text::text_encoding_t::utf16_be:
                return "UTF-16 BE";
            case pyco::text::text_encoding_t::binary:
                return "binary";
            }
            return "binary";
        }

        // A file read and told what it is, with every refusal load_code and
        // reload_code make - before the document is touched. `original` is the allocation the text is
        // in, the caller's to keep or to free; `text` is the UTF-8 after the mark. `encoding` is said
        // as soon as it is known, so a refusal carries it. Nothing here reads the document, so a
        // reload reads and tells it on a worker.
        struct _code_file_t
        {
            string_t original;
            string_t text;
            pyco::text::text_encoding_t encoding;
            bool bom;
            bool replaced; // an unpaired surrogate or a last odd byte of UTF-16 became U+FFFD
            // What the text says (_tell_code_file): its ending, and its indentation under the
            // language's when it was asked - `indented` when the text said a kind.
            pyco::text::line_ending_t line_ending;
            pyco::text::indentation_t indentation;
            bool indented;
            // The file as it was read: the read descriptor's stamp, a wyhash_64 of
            // the bytes before any conversion, and whether that stamp was racy.
            filesystem::file_stamp_t stamp;
            uint64_t hash;
            bool racy;
        };

        // **Racy** (git's rule, racy-git.adoc): a modification time within this of the wall clock at
        // the read, or after it, could be shared by a write made in its own tick - FAT's 2 s is the
        // coarsest - so equal stamps prove nothing and the save asks the content. Exact on a local
        // file system, whose times the kernel takes from the clock the wall clock reads; the hole is
        // a file server whose clock is behind this machine's by more than this.
        constexpr int64_t _CODE_RACY_NANOSECONDS = 2000000000;

        // The wall clock, nanoseconds since the epoch: taken before a stamp, so that the read's
        // moment is never later than the stamp's. INT64_MIN when the clock cannot be read.
        static int64_t _code_clock()
        {
            int64_t nanoseconds = 0;
            return date_time_to_epoch(date_time_now(), &nanoseconds) ? nanoseconds : INT64_MIN;
        }

        static bool _code_racy(const filesystem::file_stamp_t &stamp, int64_t clock) { return clock == INT64_MIN || stamp.modified_time >= clock - _CODE_RACY_NANOSECONDS; }

        static bool _read_code_file(allocator_t *allocator, const char *door, const char *path, const code_load_options_t &options, _code_file_t *file)
        {
            size_t length = 0;
            // Refused from its size, before anything is read, past what a buffer holds: the length
            // was cast to the buffer's 32 bits here once, and a file of 4 GiB or more became its
            // length modulo 2^32 - which a save then wrote back. Stamped from the
            // descriptor it reads, before its first byte, and the clock read before that.
            int64_t clock = _code_clock();
            char *bytes = filesystem::read_text(allocator, path, &length, pyco::text::BUFFER_MAXIMUM_LENGTH, &file->stamp);
            if (!bytes)
            {
                return false; // filesystem set the error, naming the size and the limit
            }
            file->racy = _code_racy(file->stamp, clock);
            // What the bytes are, by the one rule a change bar's base is read by too (text::decode_text).
            pyco::text::decoded_text_t decoded = {};
            bool decoded_whole = pyco::text::decode_text(bytes, length, allocator, &decoded);
            file->encoding = decoded.encoding;
            if (decoded_whole && file->encoding == pyco::text::text_encoding_t::binary && !options.as_text)
            {
                // **An answer, not an error**: refused, `encoding` binary for the caller to ask, and nothing said -
                // an app shows a binary file as a pane that says so, and `set_error` would log it as a failure.
                free(allocator, bytes, length + 1);
                return false;
            }
            hasher_t hasher = hash_begin(hash_function_t::wyhash_64); // the bytes on disk, the mark included, before they are converted and let go
            hash_update(&hasher, bytes, length);
            file->hash = digest_uint64(hash_end(&hasher));
            file->original = {bytes, (uint32_t)length};
            file->text = decoded.text;
            file->bom = decoded.bom;
            file->replaced = decoded.replaced;
            if (!decoded_whole || decoded.converted)
            {
                // Converted - a copy - and the file's bytes let go: the UTF-8 is the original now.
                file->original = decoded.text;
                free(allocator, bytes, length + 1);
                if (!decoded_whole)
                {
                    return false; // the conversion set the error: longer than a string holds
                }
                // The buffer's limit is on the text it holds, which here is longer than the file was.
                if (file->original.length > pyco::text::BUFFER_MAXIMUM_LENGTH)
                {
                    free(allocator, (void *)file->original.data, file->original.length + 1);
                    set_error("ui: %s: \"%s\" is %u bytes as UTF-8, past the %u a text buffer holds", door, path, file->original.length, pyco::text::BUFFER_MAXIMUM_LENGTH);
                    return false;
                }
                file->text = file->original;
            }
            return true;
        }

        // What the text says: its ending, and - `indentation`, where the app has not said it - its
        // indentation under `fallback`, the language's. Two walks of the text, on any thread.
        static void _tell_code_file(_code_file_t *file, pyco::text::indentation_t fallback, bool indentation)
        {
            file->line_ending = pyco::text::detect_line_ending(file->text);
            file->indented = false;
            file->indentation = fallback;
            if (indentation)
            {
                file->indentation = pyco::text::detect_indentation(file->text, fallback, &file->indented);
            }
        }

        // **A path's place**: where it is as the file system names it, so that two
        // spellings of one place - `/tmp` and `/private/tmp`, a link to its directory - are one. A
        // path that names nothing - a file deleted since - is its directory's place joined with its
        // last name, so a deleted file under another spelling is still known. Null where neither can
        // be asked; `allocator`'s. **A refused room is null with `refused` set and error() said**,
        // never the directory's guess and never "names nothing": a caller that must not
        // take the one for the other asks.
        static char *_code_place(allocator_t *allocator, const char *path, bool *refused)
        {
            char *place = filesystem::_canonical_path(allocator, path, refused);
            if (place || *refused)
            {
                return place;
            }
            string_t directory = filesystem::path_directory(string(path));
            string_t name = filesystem::path_file_name(string(path));
            const char *directory_text = directory.length ? string_format(_code_scratch(), "%.*s", (int)directory.length, directory.data) : ".";
            if (!directory_text)
            {
                *refused = true; // string_format said it
                return nullptr;
            }
            char *directory_place = filesystem::_canonical_path(_code_scratch(), directory_text, refused);
            if (!directory_place || !name.length)
            {
                return nullptr;
            }
            place = filesystem::path_join(allocator, string(directory_place), name);
            *refused = place == nullptr; // path_join said it
            return place;
        }

        static void _code_disk_clear(_code_document_t *state)
        {
            _code_disk_t &disk = state->disk;
            if (disk.path)
            {
                free(state->allocator, disk.path, strlen(disk.path) + 1);
            }
            if (disk.place)
            {
                free(state->allocator, disk.place, strlen(disk.place) + 1);
            }
            disk = {};
        }

        // **What is remembered, its rooms had first**: the path's copy and its place, made
        // before anything of the document is touched or let go - by a load, a reload, a reload's
        // apply, a save and a move - so a refused room leaves the document as it was and its caller
        // answers so. Made last and unasked, a refusal would leave a document
        // that remembered no file: its next save asking the disk nothing.
        struct _code_disk_made_t
        {
            char *path;  // the state's allocator's
            char *place; // ... or null where it cannot be asked (its directory gone), as it always could be
        };

        // False + error() where a room was refused, and nothing made.
        static bool _code_disk_make(_code_document_t *state, const char *path, _code_disk_made_t *made)
        {
            *made = {};
            size_t length = strlen(path);
            made->path = (char *)allocate(state->allocator, length + 1, 1);
            if (!made->path)
            {
                set_error("ui: the room for a document's path of %zu bytes was refused", length + 1);
                return false;
            }
            memcpy(made->path, path, length + 1);
            bool refused = false;
            made->place = _code_place(state->allocator, made->path, &refused);
            if (refused)
            {
                free(state->allocator, made->path, length + 1);
                *made = {};
                return false; // _code_place said it
            }
            return true;
        }

        // What was made and not put in place, let go: the save or the read it was made for did not happen.
        static void _code_disk_unmake(_code_document_t *state, _code_disk_made_t *made)
        {
            if (made->path)
            {
                free(state->allocator, made->path, strlen(made->path) + 1);
            }
            if (made->place)
            {
                free(state->allocator, made->place, strlen(made->place) + 1);
            }
            *made = {};
        }

        // The file as it was just read or written, remembered whole: what the next save asks the disk about. Its rooms
        // were made, so nothing here can be refused, and the old are freed only now. The stamp is taken **by value**: a
        // move that keeps the old file's passes the very fields this clears.
        static void _code_disk_set(_code_document_t *state, _code_disk_made_t *made, filesystem::file_stamp_t stamp, uint64_t hash, bool racy)
        {
            _code_disk_clear(state);
            state->disk.path = made->path;
            state->disk.place = made->place;
            state->disk.stamp = stamp;
            state->disk.hash = hash;
            state->disk.racy = racy;
            *made = {};
        }

        // **The same file, by its fields**: identity, size and modification time - not the change time, which a
        // rename moves - each asked by name.
        static bool _code_same_file(const filesystem::file_stamp_t &first, const filesystem::file_stamp_t &second)
        {
            return first.identity.device == second.identity.device && first.identity.file_low == second.identity.file_low &&
                   first.identity.file_high == second.identity.file_high && first.size == second.size && first.modified_time == second.modified_time;
        }

        // Is `path` the place the document last read or wrote? Only then does a save ask the disk. A place that could
        // not be made for the room sets `refused`: not knowing is not "another place", which would be a Save As.
        static bool _code_same_place(const _code_document_t &state, const char *path, bool *refused)
        {
            *refused = false;
            if (!state.disk.path)
            {
                return false;
            }
            if (strcmp(state.disk.path, path) == 0)
            {
                return true;
            }
            char *place = _code_place(_code_scratch(), path, refused);
            return place && state.disk.place && strcmp(place, state.disk.place) == 0;
        }

        // What the file says about the document: its encoding, its mark, its ending - and its
        // indentation where the app has not said it, told under the document's language.
        static void _take_file(code_document_t *document, const _code_file_t &file)
        {
            document->encoding = file.encoding;
            document->bom = file.bom;
            document->line_ending = file.line_ending;
            if (document->indentation_source != code_indentation_source_t::app)
            {
                _take_detected(document, file.indentation, file.indented);
            }
        }

        bool load_code(code_document_t *document, const char *path, allocator_t *allocator, const code_load_options_t &options, code_load_t *result)
        {
            if (result)
            {
                *result = {};
            }
            _code_document_t *state = _code_ensure(document, allocator);
            if (!state)
            {
                return false; // said, the document as it was
            }
            _code_file_t file = {};
            bool read = _read_code_file(state->allocator, "load_code", path, options, &file);
            if (result)
            {
                result->encoding = file.encoding;
                result->replaced = read && file.replaced;
            }
            if (!read)
            {
                return false;
            }
            _code_disk_made_t made = {};
            if (!_code_disk_make(state, path, &made))
            {
                free(state->allocator, (void *)file.original.data, file.original.length + 1);
                return false; // the room said by error(); the document as it was
            }
            // **The borrow is let go only once the new text stands** (A1): every room first - the
            // state, the file, the made record - and editor_set_text the last step that can be refused. The text is set
            // under the options it is read by (its line ending among them, text/editor.cpp), so the file's fields, the
            // language they are told by and the options go first, saved; refused, they are put back, the new file's bytes
            // and the made record let go, and false is answered, said by the editor - the document as it was, its text
            // still borrowing the old original, never freed under it. The highlighter, which drops its states for a new
            // language, and the original are touched only once the text stands.
            const pyco::text::language_t *language = document->language;
            pyco::text::line_ending_t line_ending = document->line_ending;
            pyco::text::text_encoding_t encoding = document->encoding;
            bool bom = document->bom;
            pyco::text::indentation_t indentation = document->indentation;
            code_indentation_source_t indentation_source = document->indentation_source;
            pyco::text::editor_options_t editor_options = document->editor.options;
            bool language_changed = _language(*document) == pyco::text::language_plain();
            if (language_changed)
            {
                document->language = pyco::text::language_for_path(path, nullptr, 0);
            }
            document->indentation_source = code_indentation_source_t::language; // a new text detects again, over an app's pick too
            _tell_code_file(&file, _language_indentation(*document), true);
            _take_file(document, file);
            pyco::text::editor_set_options(&document->editor, _editor_options(*document));
            // Borrowed, not copied: this is the large immutable original a piece table is for - the
            // bytes after the mark, the whole allocation kept to free. The buffer lets go of the
            // previous one inside this call, so the old bytes are freed after it and never under it.
            if (!pyco::text::editor_set_text(&document->editor, file.text, false))
            {
                document->language = language;
                document->line_ending = line_ending;
                document->encoding = encoding;
                document->bom = bom;
                _take_indentation(document, indentation, indentation_source);
                pyco::text::editor_set_options(&document->editor, editor_options);
                _code_disk_unmake(state, &made);
                free(state->allocator, (void *)file.original.data, file.original.length + 1);
                return false;
            }
            if (language_changed)
            {
                pyco::text::highlighter_set_language(&document->highlighter, document->language);
            }
            _release_original(state);
            state->original = file.original;
            _after_replacement(document, state);
            _code_disk_set(state, &made, file.stamp, file.hash, file.racy);
            return true;
        }

        bool reload_code(code_document_t *document, const char *path, const code_load_options_t &options, code_reload_t *result)
        {
            if (result)
            {
                *result = {};
            }
            _code_document_t *state = _code_ensure(document, nullptr);
            if (!state)
            {
                return false; // said, the document as it was
            }
            _code_file_t file = {};
            bool read = _read_code_file(state->allocator, "reload_code", path, options, &file);
            if (result)
            {
                result->encoding = file.encoding;
                result->replaced = read && file.replaced;
            }
            if (!read)
            {
                return false;
            }
            _code_disk_made_t made = {};
            if (!_code_disk_make(state, path, &made))
            {
                free(state->allocator, (void *)file.original.data, file.original.length + 1);
                return false; // the room said by error(); the document as it was
            }
            // The text as it stands diffed against the file, read in place, and only what differs
            // written - one undo step, through the door every command's edits go through: carets,
            // anchors, folds, a view's top line and every bridge the sources and the provider hold
            // mapped, the analysis kept and placed through its bridge. The file's bytes are copied into
            // the buffer by the edits, so they go back here; the original the buffer still reads stays.
            // A refusal of either - the diff's room, or the edits' past the buffer's limit or at a
            // refused allocation - is said by error() where it is made, and leaves the document as
            // it was.
            pyco::text::diff_t changes = {};
            uint32_t freed = 0;
            bool applied = pyco::text::diff(document->editor.buffer, file.text, state->allocator, &changes) &&
                           pyco::text::editor_apply_diff(&document->editor, changes, file.text, &freed);
            uint32_t edits = changes.edits.length;
            pyco::text::diff_free(&changes);
            if (!applied)
            {
                _code_disk_unmake(state, &made);
                free(state->allocator, (void *)file.original.data, file.original.length + 1);
                return false;
            }
            _tell_code_file(&file, _language_indentation(*document), document->indentation_source != code_indentation_source_t::app);
            _take_file(document, file);
            pyco::text::editor_set_options(&document->editor, _editor_options(*document));
            free(state->allocator, (void *)file.original.data, file.original.length + 1);
            document->saved_mark = pyco::text::editor_undo_mark(document->editor); // the document reads as the disk; undoing the reload reads as modified
            _code_reload_supersede(document, state);                               // this read is newer than the one a job is making
            _code_disk_set(state, &made, file.stamp, file.hash, file.racy);
            if (result)
            {
                result->edits = edits;
                result->marks_freed = freed;
            }
            return true;
        }

        // ---- a reload on a worker ----------------------------------------------
        //
        // What the job and the document share, and nothing else: no pointer of the job's reaches the
        // document. Two hold it - the document while the reload is its own, and the job until it ends
        // - and whichever lets go last frees it, so a document freed or a reload superseded with the
        // job in flight leaves the job to free it as it ends. A lock of its own rather than
        // run_on_main: that queue can be full, and a job that spins waiting on it holds a worker (the
        // shader provider's lesson). Everything the job writes is written before `done` under the
        // lock, and read by the main thread only after it saw `done` under it.
        struct _code_reload_job_t
        {
            allocator_t *allocator; // the document's: everything here comes from it, on either thread
            mutex_t mutex;
            uint32_t holders; // under the lock
            bool done;        // under the lock: the job has written all it will
            // Given at the begin and read by the job alone.
            char *path;
            code_load_options_t options;
            string_t before;                    // the text at `version`, a copy: the job never reads the buffer
            pyco::text::indentation_t fallback; // the language's indentation at the begin
            bool indentation;                   // the app had not set it: told from the file
            // The main thread's alone: the version copied and its bridge to now.
            uint64_t version;
            pyco::text::bridge_t bridge;
            const pyco::text::language_t *language; // what `fallback` is: told again on main if it changed
            // What the job found.
            bool read;
            _code_file_t file;
            pyco::text::diff_t changes;
            char error[LOG_BUFFER_SIZE]; // a refused read's error(), which is the worker's thread's
        };

        static void _code_reload_job_free(_code_reload_job_t *job)
        {
            allocator_t *allocator = job->allocator;
            pyco::text::diff_free(&job->changes);
            if (job->file.original.data)
            {
                free(allocator, (void *)job->file.original.data, (size_t)job->file.original.length + 1);
            }
            if (job->before.data)
            {
                free(allocator, (void *)job->before.data, (size_t)job->before.length + 1);
            }
            free(allocator, job->path, strlen(job->path) + 1);
            pyco::destroy(job->mutex);
            free(allocator, job, sizeof(_code_reload_job_t));
        }

        // One holder lets go, under the lock; the last frees.
        static void _code_reload_job_release(_code_reload_job_t *job)
        {
            pyco::lock(job->mutex);
            uint32_t holders = --job->holders;
            pyco::unlock(job->mutex);
            if (!holders)
            {
                _code_reload_job_free(job);
            }
        }

        static void _code_reload_run(void *user_data, uint32_t worker_index)
        {
            PYCO_UNUSED(worker_index); // a reload keeps nothing per worker
            _code_reload_job_t *job = (_code_reload_job_t *)user_data;
            pyco::lock(job->mutex);
            bool alone = job->holders == 1; // let go before it ran: nobody asks for what it would find
            pyco::unlock(job->mutex);
            _code_file_t file = {};
            pyco::text::diff_t changes = {};
            bool read = false;
            if (!alone)
            {
                read = _read_code_file(job->allocator, "code_reload", job->path, job->options, &file);
                if (read)
                {
                    _tell_code_file(&file, job->fallback, job->indentation);
                    read = pyco::text::diff(job->before, file.text, job->allocator, &changes); // a refused diff is a refused reload, its error() handed on
                }
            }
            pyco::lock(job->mutex);
            job->read = read;
            job->file = file;
            job->changes = changes;
            job->error[0] = 0;
            if (!read && file.encoding != pyco::text::text_encoding_t::binary)
            {
                snprintf(job->error, sizeof(job->error), "%s", error()); // logged here as it failed; handed to main's error()
            }
            job->done = true;
            uint32_t holders = --job->holders;
            pyco::unlock(job->mutex);
            if (!holders)
            {
                _code_reload_job_free(job); // the document let go while it ran
                return;
            }
            application::wake(); // a loop at rest turns, and its frame asks for the answer
        }

        // The document lets go of its reload: the bridge ended and its hold released.
        static void _code_reload_drop(code_document_t *document, _code_document_t *state)
        {
            _code_reload_job_t *job = state->reload;
            if (!job)
            {
                return;
            }
            state->reload = nullptr;
            pyco::text::end_bridge(&document->editor, job->bridge); // nothing for one editor_set_text already ended
            _code_reload_job_release(job);
        }

        static void _code_reload_supersede(code_document_t *document, _code_document_t *state)
        {
            if (state->reload)
            {
                _code_reload_drop(document, state);
                state->reload_said = code_reload_status_t::superseded;
            }
        }

        bool begin_code_reload(code_document_t *document, jobs::context_t jobs, const char *path, const code_load_options_t &options)
        {
            _code_document_t *state = _code_ensure(document, nullptr);
            if (!state)
            {
                return false; // said, the document as it was
            }
            allocator_t *allocator = state->allocator;
            const pyco::text::buffer_t &buffer = document->editor.buffer;
            // The job, its path and the copy, each asked before anything is begun: a reload whose
            // room was refused begins nothing, and says so. A diff against a copy read as
            // empty would put the whole file in again beside the text.
            size_t path_length = strlen(path);
            _code_reload_job_t *job = allocate_struct<_code_reload_job_t>(allocator);
            char *job_path = (char *)allocate(allocator, path_length + 1, 1);
            string_t before = pyco::text::buffer_text(buffer, 0, pyco::text::buffer_length(buffer), allocator);
            if (!job || !job_path || !before.data)
            {
                set_error("ui: begin_code_reload: the room to reload \"%s\" was refused", path);
                free(allocator, (void *)before.data, (size_t)before.length + 1);
                free(allocator, job_path, path_length + 1);
                free(allocator, job, sizeof(_code_reload_job_t));
                return false;
            }
            *job = {};
            job->allocator = allocator;
            job->mutex = mutex_create();
            job->holders = 2;
            job->path = job_path;
            memcpy(job->path, path, path_length + 1);
            job->options = options;
            // The copy and the bridge at one version, on this thread: take_code_snapshot's idiom.
            job->before = before;
            job->version = buffer.version;
            job->bridge = pyco::text::begin_bridge(&document->editor);
            job->language = _language(*document);
            job->fallback = _language_indentation(*document);
            job->indentation = document->indentation_source != code_indentation_source_t::app;
            if (!pyco::text::bridge_held(document->editor, job->bridge))
            {
                _code_reload_job_free(job); // its room refused, and said: an answer it could not carry would read as superseded
                return false;
            }
            if (!jobs::run(jobs, {_code_reload_run, job}))
            {
                pyco::text::end_bridge(&document->editor, job->bridge);
                _code_reload_job_free(job); // never ran: the queue said why, and the running one, if any, goes on
                return false;
            }
            _code_reload_drop(document, state); // a newer begin: the older one's answer is this one's
            state->reload = job;
            state->reload_said = code_reload_status_t::none;
            return true;
        }

        // A finished job's file taken onto the document as it is now.
        static code_reload_status_t _code_reload_finish(code_document_t *document, _code_reload_job_t *job, code_reload_t *result)
        {
            if (result)
            {
                result->encoding = job->file.encoding;
                result->replaced = job->read && job->file.replaced;
            }
            if (!job->read)
            {
                if (job->error[0])
                {
                    relay_error(job->error); // a failure's words; a binary file's refusal has none: `result` says it
                }
                return code_reload_status_t::refused;
            }
            if (!pyco::text::bridge_held(document->editor, job->bridge))
            {
                return code_reload_status_t::superseded; // editor_set_text on the document's editor: the text copied is gone
            }
            // Each edit carried from the copy to now, untouched or not at all. An untouched range
            // keeps its length and the order of the others, so what the door checks still holds; the
            // hunks are the copy's and the door reads none of them.
            pyco::text::diff_t &changes = job->changes;
            for (uint32_t index = 0; index < changes.edits.length; index++)
            {
                pyco::text::diff_range_t &edit = changes.edits.data[index];
                uint32_t begin = edit.old_begin;
                uint32_t end = edit.old_end;
                if (!pyco::text::bridge_map_untouched(document->editor, job->bridge, &begin, &end))
                {
                    return code_reload_status_t::conflicted;
                }
                edit.old_begin = begin;
                edit.old_end = end;
            }
            bool typed = document->editor.buffer.version != job->version;
            uint32_t freed = 0;
            _code_disk_made_t made = {};
            if (!_code_disk_make(document->_state, job->path, &made))
            {
                return code_reload_status_t::refused; // the room said by error(); the document as it was
            }
            if (!pyco::text::editor_apply_diff(&document->editor, changes, job->file.text, &freed))
            {
                _code_disk_unmake(document->_state, &made);
                return code_reload_status_t::refused; // past the buffer's limit or at a refused allocation, said by error()
            }
            // Told under the language at the begin, and by whether the app had set the indentation
            // then: told again here where either moved meanwhile.
            bool indentation = document->indentation_source != code_indentation_source_t::app;
            if (_language(*document) != job->language || indentation != job->indentation)
            {
                _tell_code_file(&job->file, _language_indentation(*document), indentation);
            }
            _take_file(document, job->file);
            pyco::text::editor_set_options(&document->editor, _editor_options(*document));
            // Untyped, this state is the disk's, as after reload_code. Typed, none is: the disk holds the
            // file, and every state holds the typing or the old file - so every state reads modified.
            document->saved_mark = typed ? CODE_NO_SAVED_STATE : pyco::text::editor_undo_mark(document->editor);
            _code_disk_set(document->_state, &made, job->file.stamp, job->file.hash, job->file.racy); // the file the job read: the person merged onto it
            if (result)
            {
                result->edits = changes.edits.length;
                result->marks_freed = freed;
            }
            return code_reload_status_t::applied;
        }

        code_reload_status_t code_reload(code_document_t *document, code_reload_t *result)
        {
            if (result)
            {
                *result = {};
            }
            _code_document_t *state = document->_state;
            if (!state)
            {
                return code_reload_status_t::none;
            }
            _code_reload_job_t *job = state->reload;
            if (!job)
            {
                code_reload_status_t said = state->reload_said;
                state->reload_said = code_reload_status_t::none;
                return said;
            }
            pyco::lock(job->mutex);
            bool done = job->done;
            pyco::unlock(job->mutex);
            if (!done)
            {
                return code_reload_status_t::running;
            }
            code_reload_status_t status = _code_reload_finish(document, job, result);
            _code_reload_drop(document, state);
            return status;
        }

        // Bytes written to a save and hashed as they go, the mark included: what the disk will hold.
        struct _code_save_sink_t
        {
            filesystem::file_t file;
            hasher_t *hasher;
        };

        static bool _code_save_write(void *user_data, const void *data, size_t size)
        {
            _code_save_sink_t *sink = (_code_save_sink_t *)user_data;
            hash_update(sink->hasher, data, size);
            return filesystem::write(sink->file, data, size) == size;
        }

        // Where the encoder's bytes go: the save's file and hasher, or `code_document_bytes`' list. false stops it.
        typedef bool (*_code_sink_t)(void *user_data, const void *data, size_t size);

        static bool _code_utf16(const code_document_t &document)
        {
            return document.encoding == pyco::text::text_encoding_t::utf16_le || document.encoding == pyco::text::text_encoding_t::utf16_be;
        }

        // The encoding's mark, when the document has one: binary has none.
        static string_t _code_mark(const code_document_t &document)
        {
            if (document.bom && document.encoding == pyco::text::text_encoding_t::utf8)
            {
                return string("\xef\xbb\xbf");
            }
            if (document.bom && _code_utf16(document))
            {
                return document.encoding == pyco::text::text_encoding_t::utf16_be ? string("\xfe\xff") : string("\xff\xfe");
            }
            return {};
        }

        // **The bytes a save writes, once for every reader of them**: `save_code` into its file, `code_document_bytes`
        // into a list. The mark first; then the buffer's own bytes - endings included: a file that came in with \r\n
        // goes out with them, because that is what it holds - streamed piece by piece, so the text of a file that never
        // fit in memory is never assembled. UTF-16 goes through one bounded scratch: a piece can be the whole file, so it
        // is cut into slices, and the writer carries a sequence across any cut; its empty last write ends what the text
        // ended inside. A byte with no character stops it there unless `replace_invalid` (`*unencodable`, either way).
        // -> false where the sink refused a write, or the scratch's room was refused (`*scratch_refused`).
        static bool _code_encode(const code_document_t &document, bool replace_invalid, _code_sink_t sink, void *user_data, bool *unencodable, bool *scratch_refused)
        {
            const pyco::text::buffer_t &buffer = document.editor.buffer;
            *unencodable = false;
            *scratch_refused = false;
            string_t mark = _code_mark(document);
            bool written = sink(user_data, mark.data, mark.length);
            pyco::text::buffer_cursor_t cursor = pyco::text::buffer_chunks(buffer, 0, pyco::text::buffer_length(buffer));
            string_t chunk = {};
            if (!_code_utf16(document))
            {
                while (written && pyco::text::buffer_next_chunk(&cursor, &chunk))
                {
                    written = sink(user_data, chunk.data, chunk.length);
                }
                return written;
            }
            if (!written)
            {
                return false;
            }
            size_t scratch_size = 2 * (size_t)pyco::text::ENCODE_SLICE_BYTES + 8;
            uint8_t *scratch = (uint8_t *)allocate(_code_scratch(), scratch_size, 1);
            if (!scratch)
            {
                *scratch_refused = true;
                return false;
            }
            pyco::text::utf16_writer_t writer = {.big_endian = document.encoding == pyco::text::text_encoding_t::utf16_be};
            bool more = true;
            while (more && written && !(writer.replaced && !replace_invalid))
            {
                more = pyco::text::buffer_next_chunk(&cursor, &chunk);
                string_t rest = more ? chunk : string_t{}; // past the last chunk, the empty last write
                uint32_t offset = 0;
                do
                {
                    uint32_t slice = minimum(rest.length - offset, pyco::text::ENCODE_SLICE_BYTES);
                    uint32_t bytes = pyco::text::utf16_write(&writer, {rest.data + offset, slice}, !more, scratch);
                    written = sink(user_data, scratch, bytes);
                    offset += slice;
                } while (offset < rest.length && written && !(writer.replaced && !replace_invalid));
            }
            free(_code_scratch(), scratch, scratch_size);
            *unencodable = writer.replaced;
            return written;
        }

        // The question a save asks of the file it replaces, after the text is written and synced and
        // just before it takes the path (filesystem::commit_check_t).
        struct _code_save_check_t
        {
            _code_disk_t *disk;
            const char *path;
            code_save_conflict_t conflict;
        };

        static bool _code_save_deleted(_code_save_check_t *check)
        {
            check->conflict = code_save_conflict_t::deleted;
            set_error("ui: save_code: \"%s\" was deleted on disk since it was read or saved (code_save_options_t::overwrite_changed makes it again)", check->path);
            return false;
        }

        static bool _code_save_unchanged(void *user_data, const char *target)
        {
            _code_save_check_t *check = (_code_save_check_t *)user_data;
            int64_t clock = _code_clock(); // before the stamp, as at a read
            filesystem::file_stamp_t now = {};
            if (!filesystem::stamp(target, &now))
            {
                return filesystem::exists(target) ? false : _code_save_deleted(check); // an error the stamp named, or nothing there
            }
            if (filesystem::stamps_equal(now, check->disk->stamp) && !check->disk->racy)
            {
                return true; // the file as it was read or written, by every field and not racy
            }
            // Something about it moved, or its stamp could be shared: the content decides.
            digest_t content = {};
            if (!filesystem::hash_file(hash_function_t::wyhash_64, target, &content))
            {
                return filesystem::exists(target) ? false : _code_save_deleted(check);
            }
            if (digest_uint64(content) == check->disk->hash)
            {
                // The same bytes - a touch, a chmod, another program's save of the same text: the
                // disk's stamp taken and judged as at a read, should the commit go no further.
                check->disk->stamp = now;
                check->disk->racy = _code_racy(now, clock);
                return true;
            }
            check->conflict = code_save_conflict_t::changed;
            set_error("ui: save_code: \"%s\" changed on disk since it was read or saved (code_save_options_t::overwrite_changed saves over it)", check->path);
            return false;
        }

        // A save (filesystem's `replace`): the file the person had keeps what it is - its
        // links, its mode, its owner, its other names - and holds the whole old text or the whole
        // new one at every moment, a crash included.
        // The save itself, written and committed: what it left handed back - the commit's stamp and the
        // hash of the bytes as written - for `save_code` to remember.
        static bool _code_save_committed(code_document_t *document, _code_document_t *state, const char *path, const code_save_options_t &options, code_save_t *result,
                                         filesystem::file_stamp_t *saved_stamp, uint64_t *saved_hash)
        {
            // The place last read or written is asked about before it is written over; another is a
            // Save As, which the app's dialog asked about. A place that could not be made is neither.
            bool refused = false;
            bool checked = !options.overwrite_changed && _code_same_place(*state, path, &refused);
            if (refused)
            {
                return false; // _code_place said it; nothing written
            }
            hasher_t hasher = hash_begin(hash_function_t::wyhash_64);
            filesystem::file_t file = filesystem::open(path, filesystem::file_mode_t::replace);
            if (!filesystem::is_open(file))
            {
                return false; // filesystem set the error
            }
            _code_save_sink_t sink = {file, &hasher};
            bool unencodable = false;
            bool scratch_refused = false;
            bool written = _code_encode(*document, options.replace_invalid, _code_save_write, &sink, &unencodable, &scratch_refused);
            if (scratch_refused)
            {
                filesystem::close(file); // the save cancelled: the file is as it was
                set_error("ui: the room to encode \"%s\" as UTF-16 was refused: nothing was written", path);
                return false;
            }
            if (!written)
            {
                filesystem::close(file); // the save cancelled: the file is as it was
                set_error("ui: could not write the whole of \"%s\"", path);
                return false;
            }
            if (result)
            {
                result->unencodable = unencodable;
            }
            if (unencodable && !options.replace_invalid)
            {
                filesystem::close(file); // never committed: the file is as it was
                set_error("ui: save_code: \"%s\" holds bytes that are no character, which %s cannot write (code_save_options_t::replace_invalid writes U+FFFD for each)", path, _encoding_name(document->encoding));
                return false;
            }
            _code_save_check_t check = {&state->disk, path, code_save_conflict_t::none};
            filesystem::commit_check_t asked = {_code_save_unchanged, &check};
            filesystem::file_stamp_t saved = {};
            if (!filesystem::commit(file, &saved, checked ? &asked : nullptr))
            {
                if (result)
                {
                    result->conflict = check.conflict;
                }
                return false; // the check or filesystem set the error; the file is as it was
            }
            document->saved_mark = pyco::text::editor_undo_mark(document->editor);
            *saved_stamp = saved;
            *saved_hash = digest_uint64(hash_end(&hasher));
            return true;
        }

        bool save_code(code_document_t *document, const char *path, const code_save_options_t &options, code_save_t *result)
        {
            if (result)
            {
                *result = {};
            }
            _code_document_t *state = _code_ensure(document, nullptr); // the first use, as every call here makes it
            if (!state)
            {
                return false; // said, the document as it was
            }
            // **What the save will remember, had first**: a refused room is a save not made -
            // false + error(), nothing written - never a file written that the document then cannot
            // remember, whose next save would ask the disk nothing.
            _code_disk_made_t made = {};
            if (!_code_disk_make(state, path, &made))
            {
                return false;
            }
            filesystem::file_stamp_t saved = {};
            uint64_t hash = 0;
            if (!_code_save_committed(document, state, path, options, result, &saved, &hash))
            {
                _code_disk_unmake(state, &made);
                return false;
            }
            // What this save left, remembered - and racy, always: a write in its own tick, right after
            // the commit, would leave the same stamp, so the next save reads the file once.
            _code_disk_set(state, &made, saved, hash, true);
            return true;
        }

        // An append into room had before the encoder ran: it cannot be refused, and past the room is a bug, stopped in every
        // build as `list_push_reserved`'s is.
        static bool _code_bytes_append(void *user_data, const void *data, size_t size)
        {
            list_t<uint8_t> *out = (list_t<uint8_t> *)user_data;
            PYCO_ASSERT((uint64_t)out->length + size <= out->capacity);
            if ((uint64_t)out->length + size > out->capacity)
            {
                PYCO_TRAP(); // never a write past the block: a handler that returned, or asserts turned off, do not reach it
            }
            if (size)
            {
                memcpy(out->data + out->length, data, size);
                out->length += (uint32_t)size;
            }
            return true;
        }

        bool code_document_bytes(const code_document_t &document, list_t<uint8_t> *out, const code_bytes_options_t &options, bool *unencodable)
        {
            if (unencodable)
            {
                *unencodable = false;
            }
            if (!out)
            {
                set_error("ui: code_document_bytes: no list to append to");
                return false;
            }
            // **The room first, all of it**: the mark, and the buffer's length - twice it for UTF-16, which
            // writes at most two bytes for each byte of UTF-8 (a 1-byte character 2, a 3-byte one 2, a 4-byte one 4) and
            // two for a byte with no character, U+FFFD. Had before any byte goes in, so the answer is all or nothing.
            uint64_t length = pyco::text::buffer_length(document.editor.buffer);
            uint64_t most = (uint64_t)_code_mark(document).length + (_code_utf16(document) ? 2 * length : length);
            uint32_t before = out->length;
            if ((uint64_t)before + most > (uint64_t)UINT32_MAX - 1)
            {
                set_error("ui: code_document_bytes: %llu bytes in %s past the %u a list holds: nothing appended", (unsigned long long)most, _encoding_name(document.encoding), UINT32_MAX - 1 - before);
                return false;
            }
            if (!list_reserve_more(out, (uint32_t)most))
            {
                set_error("ui: code_document_bytes: the room for %llu bytes was refused: nothing appended", (unsigned long long)most);
                return false;
            }
            bool replaced = false;
            bool scratch_refused = false;
            bool written = _code_encode(document, options.replace_invalid, _code_bytes_append, out, &replaced, &scratch_refused);
            if (unencodable)
            {
                *unencodable = replaced;
            }
            if (scratch_refused)
            {
                list_truncate(out, before);
                set_error("ui: code_document_bytes: the room to encode as UTF-16 was refused: nothing appended");
                return false;
            }
            if (!written || (replaced && !options.replace_invalid))
            {
                list_truncate(out, before);
                set_error("ui: code_document_bytes: the text holds bytes that are no character, which %s cannot write (code_bytes_options_t::replace_invalid writes U+FFFD for each): nothing appended",
                          _encoding_name(document.encoding));
                return false;
            }
            return true;
        }

        // **A document's file moved** (pyco_base.h). The new place is made first, so a refused room leaves
        // everything as it was; then the disk is asked as the save's check asks it - the clock before the stamp, the
        // stamp before the bytes - and only then is anything remembered changed.
        code_moved_t code_file_moved(code_document_t *document, const char *path)
        {
            _code_document_t *state = document->_state;
            if (!state || !state->disk.path)
            {
                return code_moved_t::none;
            }
            if (!path || !path[0])
            {
                set_error("ui: code_file_moved: no path");
                return code_moved_t::refused;
            }
            _code_disk_made_t made = {};
            if (!_code_disk_make(state, path, &made))
            {
                return code_moved_t::refused; // the room said by error(); the document as it was
            }
            code_moved_t answer = code_moved_t::other_file;
            int64_t clock = _code_clock(); // before the stamp, as at a read
            filesystem::file_stamp_t now = {};
            bool asked = true;
            if (!filesystem::stamp(made.path, &now))
            {
                asked = !filesystem::exists(made.path); // nothing there; or an error the stamp named
                answer = code_moved_t::missing;
            }
            else if (_code_same_file(now, state->disk.stamp) && !state->disk.racy)
            {
                answer = code_moved_t::followed; // the file itself, as it was: nothing read
            }
            else if (now.size == state->disk.stamp.size)
            {
                // Another identity (a copy between volumes), a time moved, or a stamp that proves nothing: the bytes
                // decide, by the hash the save's check asks - whole, through hash_file's own buffer, and never more than
                // the size a load or a save of the buffer left.
                digest_t content = {};
                if (!filesystem::hash_file(hash_function_t::wyhash_64, made.path, &content))
                {
                    asked = !filesystem::exists(made.path);
                    answer = code_moved_t::missing;
                }
                else if (digest_uint64(content) == state->disk.hash)
                {
                    answer = code_moved_t::followed;
                }
            }
            if (!asked)
            {
                _code_disk_unmake(state, &made);
                return code_moved_t::refused; // filesystem said it; the document as it was
            }
            _code_reload_supersede(document, state); // its job read the old path, and its apply would remember it again
            if (answer == code_moved_t::followed)
            {
                _code_disk_set(state, &made, now, state->disk.hash, _code_racy(now, clock));
            }
            else
            {
                _code_disk_set(state, &made, state->disk.stamp, state->disk.hash, state->disk.racy); // the old file's, so the save asks
            }
            return answer;
        }

        string_t code_text(const code_document_t &document, allocator_t *allocator) { return pyco::text::editor_text(document.editor, allocator); }

        bool code_modified(const code_document_t &document) { return pyco::text::editor_undo_mark(document.editor) != document.saved_mark; }

        bool set_code_language(code_document_t *document, const pyco::text::language_t *language)
        {
            if (!_code_ensure(document, nullptr))
            {
                return false; // said, the document as it was
            }
            document->language = language ? language : pyco::text::language_plain();
            pyco::text::highlighter_set_language(&document->highlighter, document->language);
            // Detected again over the text as it now stands, edits and all, under the new language's
            // indentation - VS Code's rule, so a tab-indented file's tab width follows the language -
            // unless the app said what it is.
            if (document->indentation_source != code_indentation_source_t::app)
            {
                bool found = false;
                pyco::text::indentation_t guess = pyco::text::detect_indentation(document->editor.buffer, _language_indentation(*document), &found);
                _take_detected(document, guess, found);
            }
            pyco::text::editor_set_options(&document->editor, _editor_options(*document));
            _code_state(*document)->fold_epoch++; // every view's folds were the old language's ranges: each lets go of them when next asked
            return true;
        }

        bool set_code_token_bound(code_document_t *document, uint32_t bytes)
        {
            if (!_code_ensure(document, nullptr))
            {
                return false; // said, the document as it was
            }
            if (pyco::text::highlighter_bound(document->highlighter) == (bytes ? bytes : pyco::text::TOKENIZE_LINE_BYTES))
            {
                return true;
            }
            // Every state again: a long line's exit state is another under another bound. The folds
            // stay: each view judges again, when its folds are next asked about, those whose block a
            // long line's brackets could have moved (`_fold_bound_follow`) - the rest are as true as
            // they were, and the person's.
            pyco::text::highlighter_set_bound(&document->highlighter, bytes);
            return true;
        }

        uint32_t code_token_bound(const code_document_t &document) { return pyco::text::highlighter_bound(document.highlighter); }

        bool set_code_indentation(code_document_t *document, pyco::text::indentation_t indentation)
        {
            uint32_t width = indentation.tabs ? indentation.tab_width : indentation.width; // with tabs a level is one tab
            if (width == 0 || width > CODE_MAXIMUM_INDENT_WIDTH || indentation.tab_width == 0 || indentation.tab_width > CODE_MAXIMUM_INDENT_WIDTH)
            {
                set_error("ui: set_code_indentation: a width of %u and a tab width of %u; each is 1 to %u (CODE_MAXIMUM_INDENT_WIDTH)", width, indentation.tab_width, CODE_MAXIMUM_INDENT_WIDTH);
                return false;
            }
            if (!_code_ensure(document, nullptr))
            {
                return false; // said, the document as it was
            }
            _take_indentation(document, {indentation.tabs, width, indentation.tab_width}, code_indentation_source_t::app);
            pyco::text::editor_set_options(&document->editor, _editor_options(*document));
            return true;
        }

        void free_code(code_document_t *document)
        {
            _code_document_t *state = document->_state;
            if (state)
            {
                _code_reload_drop(document, state); // a job in flight frees what it holds as it ends
            }
            pyco::text::highlighter_free(&document->highlighter);
            pyco::text::editor_free(&document->editor); // the buffer lets go of the borrowed original here
            if (state)
            {
                _code_analysis_free(state); // the provider is told the document is gone before anything it kept for it is
                _code_sources_free(state);  // after the editor, whose bridges went with it
                _release_original(state);
                _code_disk_clear(state);
                free(state->allocator, state->tokens, (size_t)state->token_capacity * sizeof(pyco::text::token_t));
                allocator_t *allocator = state->allocator;
                free(allocator, state, sizeof(_code_document_t));
            }
            *document = {};
        }

        // ---- anchors: the document's own marks --------------------------------

        // A position *and* the byte it sits on: the position moves with the text under its side,
        // and the byte says whether the text is still there - which is what removes a breakpoint on
        // a deleted line. One rule for both would have to choose and be wrong about the other: a
        // position that stayed put through an insertion would report its own text deleted the
        // moment that insertion was undone. The editing core moves both at every edit.
        code_anchor_t add_code_anchor(code_document_t *document, uint32_t offset, pyco::text::map_side_t side)
        {
            if (!_code_ensure(document, nullptr))
            {
                return {}; // said: no anchor, the document as it was
            }
            uint32_t length = pyco::text::buffer_length(document->editor.buffer);
            uint32_t at = minimum(offset, length);
            pyco::text::mark_description_t description = {};
            description.kind = pyco::text::mark_kind_t::anchor;
            description.offset = at;
            description.side = side;
            description.begin = at;
            description.end = minimum(at + 1, length); // the byte it sits on; none at the end of the buffer, where it never dies
            pyco::text::mark_t mark = pyco::text::add_mark(&document->editor, description);
            return {mark.index, mark.generation};
        }

        bool code_anchor_offset(const code_document_t &document, code_anchor_t anchor, uint32_t *offset)
        {
            uint32_t at = 0;
            if (!pyco::text::mark_where(document.editor, {anchor.index, anchor.generation}, &at))
            {
                return false;
            }
            if (offset)
            {
                *offset = at;
            }
            return true;
        }

        uint32_t code_anchor_line(const code_document_t &document, code_anchor_t anchor)
        {
            uint32_t offset = 0;
            return code_anchor_offset(document, anchor, &offset) ? pyco::text::buffer_line_of(document.editor.buffer, offset) : 0;
        }

        bool _code_placed_line(const code_document_t &document, uint32_t line, code_anchor_t anchor, uint32_t *out)
        {
            if (!anchor.generation)
            {
                *out = line;
                return true;
            }
            uint32_t offset = 0;
            if (!code_anchor_offset(document, anchor, &offset))
            {
                return false; // its text is gone and so is it
            }
            *out = pyco::text::buffer_line_of(document.editor.buffer, offset);
            return true;
        }

        void remove_code_anchor(code_document_t *document, code_anchor_t anchor)
        {
            if (document)
            {
                pyco::text::remove_mark(&document->editor, {anchor.index, anchor.generation});
            }
        }

        // ---- folds -------------------------------------------------------------------------------

        // The leading whitespace of a line as columns, and whether the line is blank. Columns
        // rather than characters, because a file that mixes tabs and spaces would otherwise
        // compare two indents that look identical as different ones.
        static uint32_t _indent_columns(const pyco::text::buffer_t &buffer, uint32_t line, uint32_t tab_width, bool *blank)
        {
            uint32_t at = pyco::text::buffer_line_offset(buffer, line);
            uint32_t end = line + 1 < pyco::text::buffer_line_count(buffer) ? pyco::text::buffer_line_offset(buffer, line + 1) : pyco::text::buffer_length(buffer);
            uint32_t columns = 0;
            while (at < end)
            {
                char character = pyco::text::buffer_at(buffer, at);
                if (character == ' ')
                {
                    columns++;
                }
                else if (character == '\t')
                {
                    columns += tab_width - columns % tab_width;
                }
                else
                {
                    break;
                }
                at++;
            }
            char rest = at < end ? pyco::text::buffer_at(buffer, at) : '\n';
            *blank = rest == '\n' || rest == '\r';
            return columns;
        }

        // A block by indentation: every following line indented deeper than the head, blank
        // lines carried along when something deeper follows them.
        static bool _indent_range(const pyco::text::buffer_t &buffer, uint32_t line, uint32_t tab_width, uint32_t *last_line)
        {
            bool blank = false;
            uint32_t head = _indent_columns(buffer, line, tab_width, &blank);
            if (blank)
            {
                return false;
            }
            uint32_t lines = pyco::text::buffer_line_count(buffer);
            uint32_t limit = minimum(lines, line + 1 + CODE_FOLD_SCAN_LINES);
            uint32_t last = line;
            for (uint32_t below = line + 1; below < limit; below++)
            {
                bool empty = false;
                uint32_t indent = _indent_columns(buffer, below, tab_width, &empty);
                if (empty)
                {
                    continue;
                }
                if (indent <= head)
                {
                    break;
                }
                last = below;
            }
            *last_line = last;
            return last > line;
        }

        // One token array per document, reused and grown to what a line needs - a token a byte at the
        // most, and a line read to the highlighter's bound at the most: the gutter's
        // question is asked of every visible line every frame, and an allocation per line is not what
        // that should cost.
        // Null, said, when the room is refused: the array it had stays, at its own capacity.
        static pyco::text::token_t *_scratch_tokens(_code_document_t *state, uint32_t needed)
        {
            if (state->token_capacity < needed)
            {
                uint32_t capacity = maximum(needed, 256u);
                pyco::text::token_t *grown = allocate_array<pyco::text::token_t>(state->allocator, capacity);
                if (!grown)
                {
                    set_error("ui: the room for the tokens of a line of %u bytes was refused", needed - 1);
                    return nullptr;
                }
                free(state->allocator, state->tokens, (size_t)state->token_capacity * sizeof(pyco::text::token_t));
                state->tokens = grown;
                state->token_capacity = capacity;
            }
            return state->tokens;
        }

        // ---- where the brackets come from ------------------------------------

        bool _code_brackets_lexical(const code_document_t &document) { return _language(document)->tokenize != nullptr; }

        // `advance` says whether this may drive the highlighter's frontier. A fold the person asked
        // for may - it is one action, and the walk is bounded - but the gutter's marker may not:
        // it asks about every visible line every frame, and forcing the chain from there would
        // put the whole cost the budget exists to spread out into one frame, forty times over.
        // Beyond the frontier the marker simply does not appear yet, and the next frame asks again.
        bool _code_bracket_tokens(code_document_t *document, uint32_t line, const pyco::text::token_t **tokens, uint32_t *count, bool advance)
        {
            *count = 0;
            *tokens = nullptr;
            _code_document_t *state = document->_state; // a reader: a document never made has no tokens
            if (!state)
            {
                return false;
            }
            const pyco::text::buffer_t &buffer = document->editor.buffer;
            uint32_t bound = pyco::text::highlighter_bound(document->highlighter); // a line read to the token bound and no further
            if (!_code_brackets_lexical(*document))
            {
                // No lexer: the provider's syntax layer, placed through its version's bridge - and
                // nothing to tell until it has published, which no frontier brings.
                _code_layer_read_t layer = {};
                if (!_code_layer_of(*document, pyco::text::token_layer_t::syntax, &layer))
                {
                    return false;
                }
                uint32_t line_begin = pyco::text::buffer_line_offset(buffer, line);
                uint32_t line_end = line + 1 < pyco::text::buffer_line_count(buffer) ? pyco::text::buffer_line_offset(buffer, line + 1) : pyco::text::buffer_length(buffer);
                uint32_t capacity = minimum(line_end - line_begin, bound) + 1; // a span a byte at the most
                pyco::text::token_t *scratch = _scratch_tokens(state, capacity);
                if (!scratch)
                {
                    return false; // refused, and said: asked again as a line not yet reached is
                }
                *count = _code_layer_line(*document, layer, line, bound, scratch, capacity);
                *tokens = scratch;
                return true;
            }
            if (advance ? !pyco::text::highlighter_ensure(&document->highlighter, buffer, line, CODE_FOLD_SCAN_LINES) : line >= document->highlighter.frontier)
            {
                return false; // the chain has not reached this line: ask again once it has
            }
            string_t text = pyco::text::highlighter_text(document->highlighter, buffer, line, _code_scratch());
            pyco::text::token_t *scratch = text.data ? _scratch_tokens(state, text.length + 1) : nullptr;
            if (!scratch)
            {
                free(_code_scratch(), (void *)text.data, text.length + 1);
                return false; // refused, and said: asked again as a line not yet reached is
            }
            pyco::text::highlighter_tokens(document->highlighter, line, text, scratch, text.length + 1, count);
            free(_code_scratch(), (void *)text.data, text.length + 1);
            *tokens = scratch;
            return true;
        }

        bool _code_brackets_awaited(const code_document_t &document)
        {
            const _code_document_t *state = document._state;
            if (_code_brackets_lexical(document) || !_code_brackets_of(document).length || !state || !state->analysis.provider || !state->analysis.provider->tokens)
            {
                return false; // the lexer's, or no layer that could ever bring them
            }
            _code_layer_read_t layer = {};
            return !_code_layer_of(document, pyco::text::token_layer_t::syntax, &layer);
        }

        uint64_t _code_brackets_version(const code_document_t &document)
        {
            _code_layer_read_t layer = {};
            return !_code_brackets_lexical(document) && _code_layer_of(document, pyco::text::token_layer_t::syntax, &layer) ? layer.version : 0;
        }

        // One line's brackets, from its bracket tokens (`_code_bracket_tokens`) - so a brace inside a
        // string or a comment is not a brace. `depth` comes in and goes out; `closed` is set when the
        // depth reached zero on this line, which is where the block ends - and only on a line the
        // walk entered with a block open, a line below the head. On the head line itself a pair it
        // opens and closes is just a pair: `if (x) {` is `(` and `)` and then the block's `{`, and
        // stopping at the `)` would never reach it.
        static bool _line_brackets(code_document_t *document, uint32_t line, int32_t *depth, bool *closed, bool advance)
        {
            const pyco::text::buffer_t &buffer = document->editor.buffer;
            uint32_t count = 0;
            const pyco::text::token_t *tokens = nullptr;
            if (!_code_bracket_tokens(document, line, &tokens, &count, advance))
            {
                return false; // not yet: ask again once the chain, or the layer, has reached it
            }
            _code_document_t *state = document->_state;
            string_t text = pyco::text::highlighter_text(document->highlighter, buffer, line, state->allocator); // as far as its tokens go
            if (!text.data)
            {
                return false; // refused, and said: a line read as empty would close no block
            }
            string_t brackets = _language(*document)->brackets;
            bool below = *depth > 0; // entered with a block open: the head is above
            *closed = false;
            for (uint32_t index = 0; index < count && !*closed; index++)
            {
                if (tokens[index].kind != pyco::text::token_kind_t::bracket)
                {
                    continue;
                }
                for (uint32_t at = tokens[index].byte_begin; at < tokens[index].byte_end && at < text.length && !*closed; at++)
                {
                    for (uint32_t pair = 0; pair + 1 < brackets.length; pair += 2)
                    {
                        if (text.data[at] == brackets.data[pair])
                        {
                            (*depth)++;
                        }
                        else if (text.data[at] == brackets.data[pair + 1] && *depth > 0)
                        {
                            // A closer with nothing open on this walk closes a block that began
                            // above the head line - `} else {` opens a block of its own, and the
                            // `}` in front is not its business.
                            (*depth)--;
                            *closed = below && *depth == 0;
                        }
                    }
                }
            }
            free(state->allocator, (void *)text.data, text.length + 1);
            return true;
        }

        // A block by brackets: the head line leaves one open, and the block ends on the line
        // whose closer brings the depth back to zero. The walk is bounded, because it is the one
        // cost here that is the block's length rather than the viewport's - a block that has not
        // closed inside the bound is not foldable, never folded to the bound.
        // Whether the line's first non-whitespace byte is one of the language's closing brackets.
        static bool _closer_leads(code_document_t *document, uint32_t line)
        {
            const pyco::text::buffer_t &buffer = document->editor.buffer;
            string_t brackets = _language(*document)->brackets;
            uint32_t at = pyco::text::buffer_line_offset(buffer, line);
            uint32_t end = line + 1 < pyco::text::buffer_line_count(buffer) ? pyco::text::buffer_line_offset(buffer, line + 1) : pyco::text::buffer_length(buffer);
            while (at < end && (pyco::text::buffer_at(buffer, at) == ' ' || pyco::text::buffer_at(buffer, at) == '\t'))
            {
                at++;
            }
            char character = at < end ? pyco::text::buffer_at(buffer, at) : 0;
            for (uint32_t pair = 1; pair < brackets.length; pair += 2)
            {
                if (character == brackets.data[pair])
                {
                    return true;
                }
            }
            return false;
        }

        static _code_fold_answer_t _bracket_range(code_document_t *document, uint32_t line, uint32_t *last_line, bool advance)
        {
            int32_t depth = 0;
            bool closed = false;
            bool found = false;
            if (!_line_brackets(document, line, &depth, &closed, advance))
            {
                return _code_fold_answer_t::not_yet;
            }
            if (depth > 0)
            {
                uint32_t lines = pyco::text::buffer_line_count(document->editor.buffer);
                uint32_t limit = minimum(lines, line + 1 + CODE_FOLD_SCAN_LINES);
                for (uint32_t below = line + 1; below < limit && !found; below++)
                {
                    if (!_line_brackets(document, below, &depth, &closed, advance))
                    {
                        return _code_fold_answer_t::not_yet; // the walk needs a line the chain has not reached
                    }
                    if (closed)
                    {
                        // The closing line stays visible when the closer is what it *begins*
                        // with: hiding `}` under the `{` it belongs to reads as a block that
                        // lost its end - the line after the block simply follows the opening
                        // brace, and nothing says why. A closer sitting at the end of a line of
                        // code (`foo(); }`) is the other case: that line is content, so it goes
                        // with the block.
                        *last_line = _closer_leads(document, below) ? below - 1 : below;
                        found = *last_line > line;
                        break;
                    }
                }
            }
            return found ? _code_fold_answer_t::block : _code_fold_answer_t::no_block;
        }

        // The marker's question, and only it: is there a block starting here? For brackets that is
        // the head line's own net depth, and for indentation the next line that is not blank -
        // neither of which walks anything, which is what lets the gutter ask it of every visible
        // line every frame while `code_fold_at` (the walk to the block's end) is what a fold costs.
        bool code_fold_starts_at(code_document_t *document, uint32_t line)
        {
            if (!document->_state)
            {
                return false; // a reader: a document never made starts no fold
            }
            const pyco::text::buffer_t &buffer = document->editor.buffer;
            uint32_t lines = pyco::text::buffer_line_count(buffer);
            if (line + 1 >= lines)
            {
                return false;
            }
            if (_code_provider_folds(*document))
            {
                return _code_provider_fold_range(*document, line, nullptr); // the provider's set replaces the language's rule, an empty one included
            }
            if (_language(*document)->fold_by_indentation)
            {
                bool blank = false;
                uint32_t head = _indent_columns(buffer, line, document->indentation.tab_width, &blank);
                if (blank)
                {
                    return false;
                }
                uint32_t limit = minimum(lines, line + 1 + CODE_FOLD_SCAN_LINES);
                for (uint32_t below = line + 1; below < limit; below++)
                {
                    bool empty = false;
                    uint32_t indent = _indent_columns(buffer, below, document->indentation.tab_width, &empty);
                    if (!empty)
                    {
                        return indent > head;
                    }
                }
                return false;
            }
            int32_t depth = 0;
            bool closed = false;
            return _line_brackets(document, line, &depth, &closed, false) && depth > 0;
        }

        _code_fold_answer_t _code_fold_decide(code_document_t *document, uint32_t line, uint32_t *last_line, bool advance)
        {
            if (!document->_state)
            {
                return _code_fold_answer_t::no_block; // a reader: a document never made has no block
            }
            uint32_t last = line;
            const pyco::text::buffer_t &buffer = document->editor.buffer;
            if (line + 1 >= pyco::text::buffer_line_count(buffer))
            {
                return _code_fold_answer_t::no_block;
            }
            _code_fold_answer_t answer = _code_fold_answer_t::no_block;
            if (_code_provider_folds(*document))
            {
                answer = _code_provider_fold_range(*document, line, &last) ? _code_fold_answer_t::block : _code_fold_answer_t::no_block;
            }
            else if (_language(*document)->fold_by_indentation)
            {
                answer = _indent_range(buffer, line, document->indentation.tab_width, &last) ? _code_fold_answer_t::block : _code_fold_answer_t::no_block;
            }
            else
            {
                answer = _bracket_range(document, line, &last, advance);
            }
            if (answer == _code_fold_answer_t::block && last_line)
            {
                *last_line = last;
            }
            return answer;
        }

        bool code_fold_at(code_document_t *document, uint32_t line, uint32_t *last_line) { return _code_fold_decide(document, line, last_line, true) == _code_fold_answer_t::block; }

        // Whether `code_fold_at` walks brackets here - and so needs the highlighter's tokens - rather
        // than a provider's published ranges or the language's indentation.
        static bool _fold_by_brackets(const code_document_t &document) { return !_code_provider_folds(document) && !_language(document)->fold_by_indentation; }

        // What a fold waits for: the provider's ranges where it gives them; else, for brackets read
        // from a syntax layer, that layer's publish - the two answers a frontier never brings. A fold
        // is held only while one is awaited, and the pending pass that returns for it leaves its
        // judged versions as they were, so the publish that ends the wait is what judges it again.
        static bool _fold_awaited(const code_document_t &document) { return _code_provider_folds_awaited(document) || (_fold_by_brackets(document) && _code_brackets_awaited(document)); }

        // ---- a view's folds ------------------------------------------------------

        // The head line is the line the range begins on; the last hidden line is the line its last
        // byte is on - the newline that ends it, or the file's last byte. Derived rather than
        // stored, so they cannot drift from the text the way a remembered line count would.
        static uint32_t _fold_head_line(const pyco::text::buffer_t &buffer, uint32_t begin) { return pyco::text::buffer_line_of(buffer, begin); }

        static uint32_t _fold_last_line(const pyco::text::buffer_t &buffer, uint32_t begin, uint32_t end) { return pyco::text::buffer_line_of(buffer, end > begin ? end - 1 : begin); }

        // The view's folds, made the first time they are needed: null, said, where their room is refused,
        // and made again by the next ask. The lists' capacities are hints.
        static _code_view_folds_t *_view_folds(code_document_t *document, code_view_t *view)
        {
            _code_document_t *state = _code_state(*document); // every caller attached the view first, which made it
            if (!view->_folds)
            {
                allocator_t *allocator = state->allocator;
                _code_view_folds_t *made = allocate_struct<_code_view_folds_t>(allocator);
                if (!made)
                {
                    set_error("ui: code_editor: the room for a view's folds was refused: the view folds nothing");
                    return nullptr;
                }
                view->_folds = made;
                view->_folds->allocator = allocator;
                view->_folds->epoch = state->fold_epoch;
                view->_folds->bound = pyco::text::highlighter_bound(document->highlighter);
                list_init(&view->_folds->folds, allocator, 8);
                list_init(&view->_folds->heads, allocator, 8);
                list_init(&view->_folds->hidden, allocator, 8);
                list_init(&view->_folds->pending, allocator, 4);
                list_init(&view->_folds->rejudge, allocator, 4);
            }
            return view->_folds;
        }

        void _code_view_folds_free(code_view_t *view)
        {
            _code_view_folds_t *folds = view->_folds;
            if (!folds)
            {
                return;
            }
            list_free(&folds->folds);
            list_free(&folds->heads);
            list_free(&folds->hidden);
            list_free(&folds->pending);
            list_free(&folds->rejudge);
            free(folds->allocator, folds, sizeof(_code_view_folds_t));
            view->_folds = nullptr;
        }

        // The first of the view's folds whose range begins at or after `begin`: the set is sorted by it.
        static uint32_t _fold_lower_bound(const code_document_t &document, const _code_view_folds_t &folds, uint32_t begin)
        {
            uint32_t low = 0;
            uint32_t high = folds.folds.length;
            while (low < high)
            {
                uint32_t middle = low + (high - low) / 2;
                uint32_t at = 0;
                pyco::text::mark_where(document.editor, folds.folds.data[middle], nullptr, &at);
                if (at < begin)
                {
                    low = middle + 1;
                }
                else
                {
                    high = middle;
                }
            }
            return low;
        }

        // A fold of [head, last] into the view's sorted set, as a range mark the view owns: a lower
        // bound on `begin`, read from the marks, keeps the set sorted - and a head that has a fold
        // already keeps the one it has, so one unfold always unfolds it (a pending fold judged after
        // the person folded the same block meets one). **Refused** - its mark's room or the set's - false
        // and said, the lines left unfolded: no mark kept, the set and its version as they were.
        static bool _fold_insert(code_document_t *document, code_view_t *view, _code_view_folds_t *folds, uint32_t head, uint32_t last)
        {
            const pyco::text::buffer_t &buffer = document->editor.buffer;
            uint32_t lines = pyco::text::buffer_line_count(buffer);
            pyco::text::mark_description_t description = {};
            description.kind = pyco::text::mark_kind_t::range;
            description.begin = pyco::text::buffer_line_offset(buffer, head);
            description.end = last + 1 < lines ? pyco::text::buffer_line_offset(buffer, last + 1) : pyco::text::buffer_length(buffer);
            description.owner = view->carets; // it goes with the view
            uint32_t low = _fold_lower_bound(*document, *folds, description.begin);
            uint32_t found = 0;
            if (low < folds->folds.length && pyco::text::mark_where(document->editor, folds->folds.data[low], nullptr, &found) && found == description.begin)
            {
                return true;
            }
            pyco::text::mark_t mark = pyco::text::add_mark(&document->editor, description);
            if (!mark.generation || !list_insert(&folds->folds, low, mark))
            {
                pyco::text::remove_mark(&document->editor, mark); // none where the mark itself was refused
                set_error("ui: code_editor: the room for a fold at line %u was refused: its lines are left unfolded", head + 1);
                return false;
            }
            folds->version++;
            return true;
        }

        // The line's whole text, without its ending, hashed as it lies in the buffer, chunk by chunk:
        // the line is the question, but never a copy of it.
        uint32_t _code_line_fingerprint(const pyco::text::buffer_t &buffer, uint32_t line)
        {
            uint32_t begin = pyco::text::buffer_line_offset(buffer, line);
            uint32_t end = line + 1 < pyco::text::buffer_line_count(buffer) ? pyco::text::buffer_line_offset(buffer, line + 1) : pyco::text::buffer_length(buffer);
            if (end > begin && pyco::text::buffer_at(buffer, end - 1) == '\n') // one ending, never two, as buffer_line takes it
            {
                end--;
            }
            if (end > begin && pyco::text::buffer_at(buffer, end - 1) == '\r')
            {
                end--;
            }
            hasher_t hasher = hash_begin(hash_function_t::fnv1a_32);
            pyco::text::buffer_cursor_t cursor = pyco::text::buffer_chunks(buffer, begin, end);
            string_t chunk = {};
            while (pyco::text::buffer_next_chunk(&cursor, &chunk))
            {
                hash_update(&hasher, chunk.data, chunk.length);
            }
            return digest_uint32(hash_end(&hasher));
        }

        // **The restore's rule, the one a pending fold is judged by too**: both
        // lines still there and reading as they did, and the text giving a block on the head line
        // that ends on the last. A fold the text gives no block for, or a block ending elsewhere,
        // is not the fold that was saved - and no search for one elsewhere, since a lone `{` line's
        // fingerprint repeats down a file and a wrong fold is worse than none. Not yet while the
        // provider whose ranges replace the language's has not published, or the highlighter has
        // not reached what the walk needs - asked first, and in O(1), so a fold that cannot be told
        // costs no line copied. `advance` lets the walk drive the highlighter, as a read does like
        // `fold_code`; without it a bracket fold whose lines are past the frontier is not yet.
        //
        // `fingerprints` are the head's and the last line's as they were saved, or null for a fold the
        // view holds - its mark moved with every edit, so its lines are where its block is asked about.
        static _code_fold_answer_t _fold_judge(code_document_t *document, uint32_t head, uint32_t last, const uint32_t *fingerprints, bool advance)
        {
            const pyco::text::buffer_t &buffer = document->editor.buffer;
            uint32_t lines = pyco::text::buffer_line_count(buffer);
            if (head >= last || last >= lines)
            {
                return _code_fold_answer_t::no_block;
            }
            if (_fold_awaited(*document))
            {
                return _code_fold_answer_t::not_yet;
            }
            if (!advance && _fold_by_brackets(*document) && _code_brackets_lexical(*document) && minimum(last + 1, lines - 1) >= document->highlighter.frontier)
            {
                return _code_fold_answer_t::not_yet; // the walk ends on the line after `last` at the furthest, for a block that is the one saved
            }
            if (fingerprints && (_code_line_fingerprint(buffer, head) != fingerprints[0] || _code_line_fingerprint(buffer, last) != fingerprints[1]))
            {
                return _code_fold_answer_t::no_block;
            }
            uint32_t block_last = 0;
            _code_fold_answer_t answer = _code_fold_decide(document, head, &block_last, advance);
            if (answer == _code_fold_answer_t::block && block_last != last)
            {
                return _code_fold_answer_t::no_block;
            }
            if (answer == _code_fold_answer_t::not_yet && !advance)
            {
                // Every line the saved block needs is inside the frontier (asked above): a walk that
                // needs one past them is a block that ends elsewhere now - and asking again when the
                // frontier moves on would be a fold held, and a view asking for frames, for ever.
                return _code_fold_answer_t::no_block;
            }
            return answer;
        }

        // **A change of the token bound, followed**: the folds whose block may read
        // otherwise under the document's bound than under the one the set was judged at are given to
        // judge again, and the rest are left as they are - the person's, and as true as they were.
        // Only a line longer than the smaller of the two bounds reads otherwise, and only brackets
        // read tokens: a fold by indentation or by a provider's ranges is never touched. A bracket
        // block reads every line of [head, last + 1]; and the lexer's states chain, so a long line's
        // exit state - its entry's under one bound, its own under another - reaches every line below
        // it, where a provider's syntax layer is cut line by line. Rebuilt in the set's own order from
        // what was waiting already and what this change adds, so a fold is in it once.
        static void _fold_bound_follow(code_document_t *document, _code_view_folds_t *folds)
        {
            uint32_t bound = pyco::text::highlighter_bound(document->highlighter);
            if (folds->bound == bound)
            {
                return;
            }
            uint32_t shorter = minimum(folds->bound, bound);
            folds->bound = bound;
            if (!folds->folds.length || !_fold_by_brackets(*document))
            {
                return;
            }
            const pyco::text::buffer_t &buffer = document->editor.buffer;
            uint32_t lines = pyco::text::buffer_line_count(buffer);
            list_t<uint32_t> long_lines = {};
            list_init(&long_lines, _code_scratch(), 16);
            uint32_t pushed = 0;
            if (!pyco::text::buffer_long_lines(buffer, shorter, &long_lines, &pushed) || !pushed) // refused, and said: no fold is found by brackets this pass
            {
                list_free(&long_lines);
                return;
            }
            bool chained = _code_brackets_lexical(*document);
            list_t<pyco::text::mark_t> waiting = {};
            list_init(&waiting, _code_scratch(), folds->folds.length);
            uint32_t earlier = 0; // the next of those waiting already: in the set's order, which marks never leave
            for (uint32_t index = 0; index < folds->folds.length; index++)
            {
                pyco::text::mark_t mark = folds->folds.data[index];
                uint32_t begin = 0;
                uint32_t end = 0;
                if (!pyco::text::mark_where(document->editor, mark, nullptr, &begin, &end))
                {
                    continue;
                }
                while (earlier < folds->rejudge.length && !pyco::text::mark_where(document->editor, folds->rejudge.data[earlier], nullptr, nullptr))
                {
                    earlier++; // unfolded since, or its text gone
                }
                bool already = earlier < folds->rejudge.length && folds->rejudge.data[earlier].index == mark.index && folds->rejudge.data[earlier].generation == mark.generation;
                if (already)
                {
                    earlier++;
                }
                uint32_t head = _fold_head_line(buffer, begin);
                uint32_t reach = minimum(_fold_last_line(buffer, begin, end) + 1, lines - 1);
                uint32_t from = chained ? 0 : head;
                uint32_t low = 0;
                uint32_t high = long_lines.length;
                while (low < high)
                {
                    uint32_t middle = low + (high - low) / 2;
                    if (long_lines.data[middle] < from)
                    {
                        low = middle + 1;
                    }
                    else
                    {
                        high = middle;
                    }
                }
                if (already || (low < long_lines.length && long_lines.data[low] <= reach))
                {
                    list_push(&waiting, mark);
                }
            }
            list_clear(&folds->rejudge);
            for (uint32_t index = 0; index < waiting.length; index++)
            {
                list_push(&folds->rejudge, waiting.data[index]);
            }
            folds->judged = false; // judged at once: what can be told now is not left for something else to move
            list_free(&waiting);
            list_free(&long_lines);
        }

        bool _code_view_folds_reach(code_document_t *document, code_view_t *view, uint32_t *line)
        {
            _code_view_folds_t *folds = view->_folds;
            if (folds && document->_state)
            {
                _fold_bound_follow(document, folds); // what the bound's change gives to judge again is held from this frame
            }
            if (!folds || (!folds->pending.length && !folds->rejudge.length) || !document->_state || _fold_awaited(*document) || !_fold_by_brackets(*document) ||
                !_code_brackets_lexical(*document))
            {
                return false; // nothing held, or held for a provider's publish - its ranges, or its syntax layer - which no frontier brings
            }
            const pyco::text::buffer_t &buffer = document->editor.buffer;
            uint32_t lines = pyco::text::buffer_line_count(buffer);
            bool holding = false;
            for (uint32_t index = 0; index < folds->pending.length; index++)
            {
                uint32_t begin = 0;
                uint32_t end = 0;
                if (!pyco::text::mark_where(document->editor, folds->pending.data[index].mark, nullptr, &begin, &end))
                {
                    continue; // gone: the next judging drops it, and it needs nothing
                }
                uint32_t needed = minimum(_fold_last_line(buffer, begin, end) + 1, lines ? lines - 1 : 0); // the walk ends on the line after the last at the furthest
                *line = holding ? maximum(*line, needed) : needed;
                holding = true;
            }
            for (uint32_t index = 0; index < folds->rejudge.length; index++)
            {
                uint32_t begin = 0;
                uint32_t end = 0;
                if (!pyco::text::mark_where(document->editor, folds->rejudge.data[index], nullptr, &begin, &end))
                {
                    continue;
                }
                uint32_t needed = minimum(_fold_last_line(buffer, begin, end) + 1, lines ? lines - 1 : 0);
                *line = holding ? maximum(*line, needed) : needed;
                holding = true;
            }
            return holding;
        }

        bool _code_view_folds_room(code_document_t *document, code_view_t *view, uint32_t count)
        {
            if (!count)
            {
                return true;
            }
            _code_view_folds_t *folds = _view_folds(document, view);
            if (!folds)
            {
                return false;
            }
            // The set and the pending set are cleared before a record's folds are restored, so each needs room for all of
            // them. Their marks' room is the read's to ask, with every other mark it adds.
            return list_reserve(&folds->folds, count) && list_reserve(&folds->pending, count);
        }

        bool _code_fold_restore(code_document_t *document, code_view_t *view, uint32_t head, uint32_t last, uint32_t head_fingerprint, uint32_t last_fingerprint)
        {
            _code_view_folds_t *folds = _view_folds(document, view);
            if (!folds)
            {
                return false; // said
            }
            uint32_t fingerprints[2] = {head_fingerprint, last_fingerprint};
            _code_fold_answer_t answer = _fold_judge(document, head, last, fingerprints, true);
            if (answer == _code_fold_answer_t::block)
            {
                return _fold_insert(document, view, folds, head, last);
            }
            if (answer == _code_fold_answer_t::not_yet)
            {
                const pyco::text::buffer_t &buffer = document->editor.buffer;
                uint32_t lines = pyco::text::buffer_line_count(buffer);
                pyco::text::mark_description_t description = {};
                description.kind = pyco::text::mark_kind_t::range;
                description.begin = pyco::text::buffer_line_offset(buffer, head);
                description.end = last + 1 < lines ? pyco::text::buffer_line_offset(buffer, last + 1) : pyco::text::buffer_length(buffer);
                description.owner = view->carets;
                // Kept sorted by head, which every edit keeps since marks never pass each other:
                // what lets the pass stop at the first the frontier has not reached. The place
                // first - after every pending fold whose head is at or above this one's - then the
                // insert, which has its room before it moves anything.
                uint32_t at = folds->pending.length;
                while (at > 0)
                {
                    uint32_t before = 0;
                    pyco::text::mark_where(document->editor, folds->pending.data[at - 1].mark, nullptr, &before);
                    if (before <= description.begin)
                    {
                        break;
                    }
                    at--;
                }
                pyco::text::mark_t mark = pyco::text::add_mark(&document->editor, description);
                if (!mark.generation || !list_insert(&folds->pending, at, _code_pending_fold_t{mark, head_fingerprint, last_fingerprint}))
                {
                    pyco::text::remove_mark(&document->editor, mark); // none where the mark itself was refused
                    set_error("ui: code_editor: the room for a held fold at line %u was refused: it is not restored", head + 1);
                    return false;
                }
            }
            return true;
        }

        void _code_view_folds_clear(code_document_t *document, code_view_t *view)
        {
            _code_view_folds_t *folds = view->_folds;
            if (!folds)
            {
                return;
            }
            for (uint32_t index = 0; index < folds->folds.length; index++)
            {
                pyco::text::remove_mark(&document->editor, folds->folds.data[index]);
            }
            for (uint32_t index = 0; index < folds->pending.length; index++)
            {
                pyco::text::remove_mark(&document->editor, folds->pending.data[index].mark);
            }
            list_clear(&folds->folds);
            list_clear(&folds->pending);
            list_clear(&folds->rejudge); // marks of the folds, removed with them
            folds->version++;
        }

        // The pending folds judged again, once what the judgement reads has moved since the last
        // time: the text or the highlighter's frontier - which the view's own drawing moves, never
        // this, so a fold the frontier has not reached waits for it to come. Nothing is done for what
        // cannot be told yet: while a publish is awaited (`_fold_awaited`) the pass returns before
        // touching a fold, and records nothing, so the pass after the publish runs - which is why
        // the publish is no part of what it records: a fold is held only while one is awaited, and
        // with an answer in hand it is made or dropped, never held for the next one. And for a
        // walk over brackets the folds are sorted by head, so the pass stops at the first whose head
        // the frontier has not reached - every one after it is not reached either. Each it does judge
        // is made, dropped, or kept for the next move.
        static void _fold_pending_judge(code_document_t *document, code_view_t *view, _code_view_folds_t *folds)
        {
            const pyco::text::buffer_t &buffer = document->editor.buffer;
            if (_fold_awaited(*document) || (folds->judged && folds->judged_buffer == buffer.version && folds->judged_frontier == document->highlighter.frontier))
            {
                return;
            }
            bool brackets = _fold_by_brackets(*document) && _code_brackets_lexical(*document); // only the lexer's brackets wait for the frontier
            uint32_t frontier = document->highlighter.frontier;
            uint32_t kept = 0;
            uint32_t index = 0;
            for (; index < folds->pending.length; index++)
            {
                _code_pending_fold_t pending = folds->pending.data[index];
                uint32_t begin = 0;
                uint32_t end = 0;
                _code_fold_answer_t answer = _code_fold_answer_t::no_block;
                uint32_t head = 0;
                uint32_t last = 0;
                if (pyco::text::mark_where(document->editor, pending.mark, nullptr, &begin, &end))
                {
                    head = _fold_head_line(buffer, begin);
                    last = _fold_last_line(buffer, begin, end);
                    if (brackets && head >= frontier)
                    {
                        break; // this one and every one after it wait for the frontier
                    }
                    uint32_t fingerprints[2] = {pending.head_fingerprint, pending.last_fingerprint};
                    answer = _fold_judge(document, head, last, fingerprints, false);
                }
                if (answer == _code_fold_answer_t::not_yet)
                {
                    folds->pending.data[kept++] = pending;
                    continue;
                }
                pyco::text::remove_mark(&document->editor, pending.mark);
                if (answer == _code_fold_answer_t::block && !_fold_insert(document, view, folds, head, last))
                {
                    // Refused, said by the insert: this fold is lost as one judged no block is, and the
                    // judging stops here - every one after it is held for the next, so one pass says it once.
                    index++;
                    break;
                }
            }
            for (; index < folds->pending.length; index++)
            {
                folds->pending.data[kept++] = folds->pending.data[index];
            }
            folds->pending.length = kept;
            // The folds a bound's change gave to judge again stay shown while they wait, by the
            // restore's rule over the lines their marks are on now: kept where the text gives the
            // block they hide, let go where it gives none or one ending elsewhere.
            kept = 0;
            for (index = 0; index < folds->rejudge.length; index++)
            {
                pyco::text::mark_t mark = folds->rejudge.data[index];
                uint32_t begin = 0;
                uint32_t end = 0;
                if (!pyco::text::mark_where(document->editor, mark, nullptr, &begin, &end))
                {
                    continue; // unfolded meanwhile, or its text gone: nothing left to judge
                }
                _code_fold_answer_t answer = _fold_judge(document, _fold_head_line(buffer, begin), _fold_last_line(buffer, begin, end), nullptr, false);
                if (answer == _code_fold_answer_t::not_yet)
                {
                    folds->rejudge.data[kept++] = mark;
                }
                else if (answer == _code_fold_answer_t::no_block)
                {
                    uint32_t at = _fold_lower_bound(*document, *folds, begin);
                    if (at < folds->folds.length && folds->folds.data[at].index == mark.index && folds->folds.data[at].generation == mark.generation)
                    {
                        list_remove_ordered(&folds->folds, at);
                    }
                    pyco::text::remove_mark(&document->editor, mark);
                    folds->version++;
                }
            }
            folds->rejudge.length = kept;
            folds->judged_buffer = buffer.version;
            folds->judged_frontier = frontier; // the judging above walked only lines inside it, and moved it nowhere
            folds->judged = true;
        }

        // The index: each fold's head line, and the **union** of the lines they hide.
        //
        // The union is the load-bearing part. Folds **nest**, so searching the heads for "does one
        // of them cover this line" is unsound - an outer fold begins above an inner one and covers
        // lines the inner one does not - and taking the union first makes nesting stop being a
        // question rather than answering it with a rule about which fold to consult. Runs that
        // touch are merged as well as those that overlap: no gap between them means no visible
        // line between them, so the merged run has exactly the same members.
        //
        // Rebuilt whenever either version it derives from - the buffer's or the set's - moved, and
        // the pass that rebuilds it is where a fold the edits have finished is let go: one whose
        // range was deleted (its mark is gone) or left on one line (nothing left to hide, its mark
        // removed). Either moves the set's version.
        static void _fold_index_ensure(code_document_t *document, code_view_t *view)
        {
            _code_view_folds_t *folds = view->_folds;
            const pyco::text::buffer_t &buffer = document->editor.buffer;
            if (folds->epoch != _code_state(*document)->fold_epoch)
            {
                // The language changed since these were made: they were its ranges, and they go -
                // the pending with them. An emptied set is a change to the set, and only the version
                // says so - nothing about the buffer moved.
                _code_view_folds_clear(document, view);
                folds->epoch = _code_state(*document)->fold_epoch;
            }
            _fold_bound_follow(document, folds);
            if (folds->pending.length || folds->rejudge.length)
            {
                _fold_pending_judge(document, view, folds);
            }
            if (folds->built && folds->built_buffer == buffer.version && folds->built_version == folds->version)
            {
                return;
            }
            list_clear(&folds->heads);
            list_clear(&folds->hidden);
            uint32_t kept = 0;
            for (uint32_t index = 0; index < folds->folds.length; index++)
            {
                pyco::text::mark_t mark = folds->folds.data[index];
                uint32_t begin = 0;
                uint32_t end = 0;
                uint32_t head = 0;
                uint32_t last = 0;
                bool live = pyco::text::mark_where(document->editor, mark, nullptr, &begin, &end);
                if (live)
                {
                    head = _fold_head_line(buffer, begin);
                    last = _fold_last_line(buffer, begin, end);
                    live = head < last; // edited into one line: there is nothing left to hide
                }
                if (!live)
                {
                    pyco::text::remove_mark(&document->editor, mark);
                    folds->version++;
                    continue;
                }
                folds->folds.data[kept++] = mark; // forward and compacting: the order survives, a removal shifts
                list_push(&folds->heads, head);   // one per fold and in the set's own order, which is what makes the two parallel
                _code_line_span_t span = {head + 1, last};
                if (folds->hidden.length && span.first <= list_last(&folds->hidden)->last + 1)
                {
                    list_last(&folds->hidden)->last = maximum(list_last(&folds->hidden)->last, span.last);
                    continue;
                }
                list_push(&folds->hidden, span);
            }
            folds->folds.length = kept;
            folds->built_buffer = buffer.version;
            folds->built_version = folds->version;
            folds->built = true;
        }

        // The fold whose head is this line, or -1: a lower bound, so two folds an edit has left on
        // one head answer with the first of them - and the index into `heads` is the index into
        // `folds`, the two being built in step.
        static int32_t _fold_at_line(const _code_view_folds_t *folds, uint32_t line)
        {
            uint32_t low = 0;
            uint32_t high = folds->heads.length;
            while (low < high)
            {
                uint32_t middle = low + (high - low) / 2;
                if (folds->heads.data[middle] < line)
                {
                    low = middle + 1;
                }
                else
                {
                    high = middle;
                }
            }
            return low < folds->heads.length && folds->heads.data[low] == line ? (int32_t)low : -1;
        }

        // Is this line inside a folded run? The runs are sorted and never touch, so the only one
        // that can hold it is the last one beginning at or before it.
        static bool _fold_hides(const _code_view_folds_t *folds, uint32_t line)
        {
            uint32_t low = 0;
            uint32_t high = folds->hidden.length;
            while (low < high)
            {
                uint32_t middle = low + (high - low) / 2;
                if (folds->hidden.data[middle].first <= line)
                {
                    low = middle + 1;
                }
                else
                {
                    high = middle;
                }
            }
            return low > 0 && line <= folds->hidden.data[low - 1].last;
        }

        // The view's folds, current - or null for a view that has none, which pays nothing at all:
        // not even the descent, which is what every view is until someone collapses something.
        static _code_view_folds_t *_folds_now(code_document_t *document, code_view_t *view)
        {
            if (!document || !view || !view->_folds || (!view->_folds->folds.length && !view->_folds->pending.length) || !document->_state)
            {
                return nullptr;
            }
            _fold_index_ensure(document, view);
            return view->_folds;
        }

        bool fold_code(code_document_t *document, code_view_t *view, uint32_t line, bool folded) { return _code_fold_line(document, view, line, folded, nullptr); }

        bool _code_fold_line(code_document_t *document, code_view_t *view, uint32_t line, bool folded, bool *refused)
        {
            if (refused)
            {
                *refused = false;
            }
            if (!document || !view || !attach_code_view(document, view))
            {
                return false;
            }
            _code_view_folds_t *folds = _view_folds(document, view);
            if (!folds)
            {
                if (refused)
                {
                    *refused = true; // said
                }
                return false;
            }
            _fold_index_ensure(document, view);
            int32_t existing = _fold_at_line(folds, line);
            if (!folded)
            {
                if (existing < 0)
                {
                    return false;
                }
                pyco::text::remove_mark(&document->editor, folds->folds.data[existing]);
                list_remove_ordered(&folds->folds, (uint32_t)existing);
                folds->version++;
                return true;
            }
            if (existing >= 0)
            {
                return true;
            }
            uint32_t last = line;
            if (!code_fold_at(document, line, &last))
            {
                return false;
            }
            if (!_fold_insert(document, view, folds, line, last))
            {
                if (refused)
                {
                    *refused = true; // said by the insert
                }
                return false;
            }
            return true;
        }

        bool code_folded(code_document_t *document, code_view_t *view, uint32_t line)
        {
            _code_view_folds_t *folds = _folds_now(document, view);
            return folds && _fold_at_line(folds, line) >= 0;
        }

        bool code_line_hidden(code_document_t *document, code_view_t *view, uint32_t line)
        {
            _code_view_folds_t *folds = _folds_now(document, view);
            return folds && _fold_hides(folds, line); // nothing folded: no index, no descent, no walk
        }

        void unfold_all_code(code_document_t *document, code_view_t *view)
        {
            if (!document || !view || !view->_folds || (!view->_folds->folds.length && !view->_folds->pending.length))
            {
                return;
            }
            _code_view_folds_clear(document, view); // a fold a restore is waiting on included: unfold all is what the person said
        }

        uint32_t code_fold_count(code_document_t *document, code_view_t *view)
        {
            _code_view_folds_t *folds = _folds_now(document, view);
            return folds ? folds->folds.length : 0;
        }

        bool code_fold_bounds(code_document_t *document, code_view_t *view, uint32_t index, uint32_t *head, uint32_t *last)
        {
            _code_view_folds_t *folds = _folds_now(document, view);
            uint32_t begin = 0;
            uint32_t end = 0;
            if (!folds || index >= folds->folds.length || !pyco::text::mark_where(document->editor, folds->folds.data[index], nullptr, &begin, &end))
            {
                return false;
            }
            if (head)
            {
                *head = _fold_head_line(document->editor.buffer, begin);
            }
            if (last)
            {
                *last = _fold_last_line(document->editor.buffer, begin, end);
            }
            return true;
        }

        // The set's version, not the buffer's: a view compares it to know whether the rows it hid
        // are still the rows its folds hide. Brought up to the text first, so it answers for the
        // folds an edit has just ended as well as for the ones a person folded.
        uint64_t code_fold_version(code_document_t *document, code_view_t *view)
        {
            _folds_now(document, view);
            return view && view->_folds ? view->_folds->version : 0;
        }
    } // namespace ui
} // namespace pyco
