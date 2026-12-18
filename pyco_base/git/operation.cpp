// operation.cpp - the operation in progress, read from the worktree's own git directory as git's status reads it
// (wt-status.c, wt_status_get_state): a merge, a rebase, a cherry-pick, a revert or `git am`, with a rebase's steps,
// branch and onto (pyco_git.h, "the operation in progress"). git says it in no machine-readable form. Every file is a
// stranger's - the git directory is wherever a `.git` says - so each is read through no link, a regular file alone and
// bounded, and held to its form before anything of it is answered; presence decides the state, a value not of its form
// is left empty.

#include "internal.h"
#include <stdio.h>
#include <string.h>

namespace pyco
{
    namespace git
    {
        constexpr uint64_t _OPERATION_COUNT_BYTES = 32;       // msgnum, end, next, last: a decimal and its line's end
        constexpr uint64_t _OPERATION_LINE_BYTES = 4096;      // MERGE_HEAD (an octopus's heads, a line each), the other heads, onto
        constexpr uint64_t _OPERATION_NAME_FILE_BYTES = 1024; // head-name
        constexpr uint64_t _OPERATION_TODO_BYTES = 1u << 20;  // sequencer/todo: some 20,000 picks; its first command alone is read

        // A file of the git directory's: its name and bound, then what it held.
        struct _operation_file_t
        {
            const char *name;
            uint64_t maximum;
            char *bytes; // a regular file within `maximum`, read: `size + 1` bytes, the caller's to free
            size_t size;
            bool present;                       // there in any form: a link, a folder, a FIFO, one past its bound or one the
                                                // person may not read is there, and unread
            filesystem::read_failure_t failure; // why it was not read: a fact of the tree, or a fault
        };

        // `file` read under the git directory, through no link. A fact of the tree is an answer, said nowhere; a fault -
        // a refused room, a read that failed - is said by read_beneath, and is no state at all.
        static void _operation_file(allocator_t *allocator, const char *git_directory, _operation_file_t *file)
        {
            using filesystem::read_failure_t;
            void *data = nullptr;
            bool read = filesystem::read_beneath(allocator, git_directory, file->name, &data, &file->size, file->maximum, &file->failure);
            file->present = read || file->failure == read_failure_t::link || file->failure == read_failure_t::not_regular || file->failure == read_failure_t::too_large ||
                            file->failure == read_failure_t::denied;
            file->bytes = read ? (char *)data : nullptr;
            if (!read)
            {
                file->size = 0;
            }
        }

        static void _operation_free(allocator_t *allocator, char *bytes, size_t size)
        {
            if (bytes)
            {
                free(allocator, bytes, size + 1);
            }
        }

        // The file's first line, its `\n` (and a `\r` before it) not included.
        static string_t _first_line(const char *bytes, size_t size)
        {
            if (!bytes)
            {
                return {};
            }
            const char *end = (const char *)memchr(bytes, '\n', size);
            uint32_t length = (uint32_t)(end ? (size_t)(end - bytes) : size);
            if (length && bytes[length - 1] == '\r')
            {
                length--;
            }
            return {bytes, length};
        }

        // A count: digits alone on the first line, within UINT32_MAX; else 0, "not said".
        uint32_t _operation_count(const char *bytes, size_t size)
        {
            string_t line = _first_line(bytes, size);
            if (!line.length || line.length > 10)
            {
                return 0;
            }
            uint64_t value = 0;
            for (uint32_t index = 0; index < line.length; index++)
            {
                if (line.data[index] < '0' || line.data[index] > '9')
                {
                    return 0;
                }
                value = value * 10 + (uint64_t)(line.data[index] - '0');
            }
            return value <= UINT32_MAX ? (uint32_t)value : 0;
        }

        // An object name: the first line, hex at the repository's length, into `out` (65); else empty.
        void _operation_object(const char *bytes, size_t size, uint32_t name_length, char out[65])
        {
            out[0] = 0;
            string_t line = _first_line(bytes, size);
            if (name_length && name_length <= 64 && _object_name_valid(line, name_length))
            {
                memcpy(out, line.data, name_length);
                out[name_length] = 0;
            }
        }

        // A rebase's head-name: `refs/...` escaped and cut at OPERATION_NAME_BYTES; "detached HEAD" or any other form empty.
        void _operation_head_name(const char *bytes, size_t size, char out[OPERATION_NAME_BYTES])
        {
            out[0] = 0;
            string_t line = _first_line(bytes, size);
            if (line.length > 5 && memcmp(line.data, "refs/", 5) == 0 && !memchr(line.data, 0, line.length))
            {
                _quoted(out, OPERATION_NAME_BYTES, line.data, line.length, OPERATION_NAME_BYTES - 1);
            }
        }

        // sequencer/todo's first command: `pick` (or `p`) a cherry-pick, `revert` a revert; anything else none.
        operation_t _operation_todo(const char *bytes, size_t size)
        {
            uint32_t at = 0;
            while (bytes && at < size)
            {
                const char *end = (const char *)memchr(bytes + at, '\n', size - at);
                uint32_t stop = end ? (uint32_t)(end - bytes) : (uint32_t)size;
                uint32_t word = at;
                while (word < stop && (bytes[word] == ' ' || bytes[word] == '\t'))
                {
                    word++;
                }
                if (word < stop && bytes[word] != '#') // a comment or an empty line is no command
                {
                    uint32_t word_end = word;
                    while (word_end < stop && bytes[word_end] != ' ' && bytes[word_end] != '\t' && bytes[word_end] != '\r')
                    {
                        word_end++;
                    }
                    string_t command = {bytes + word, word_end - word};
                    return string_equals(command, string("pick")) || string_equals(command, string("p")) ? operation_t::cherry_pick
                           : string_equals(command, string("revert"))                                    ? operation_t::revert
                                                                                                         : operation_t::none;
                }
                at = stop + 1;
            }
            return operation_t::none;
        }

        // The files the state is read from, by name.
        struct _operation_files_t
        {
            _operation_file_t merge_head, cherry_pick_head, revert_head, rebase_head;
            _operation_file_t merge_head_name, merge_onto, merge_number, merge_end;                                // rebase-merge/
            _operation_file_t apply_applying, apply_rebasing, apply_head_name, apply_onto, apply_next, apply_last; // rebase-apply/
            _operation_file_t todo;
        };

        bool _operation_read(allocator_t *allocator, const char *git_directory, uint32_t name_length, operation_state_t *out, char *words, size_t capacity, bool *refused)
        {
            *out = {};
            if (!git_directory)
            {
                return true;
            }
            _operation_files_t files = {
                {"MERGE_HEAD", _OPERATION_LINE_BYTES},
                {"CHERRY_PICK_HEAD", _OPERATION_LINE_BYTES},
                {"REVERT_HEAD", _OPERATION_LINE_BYTES},
                {"REBASE_HEAD", _OPERATION_LINE_BYTES},
                {"rebase-merge/head-name", _OPERATION_NAME_FILE_BYTES},
                {"rebase-merge/onto", _OPERATION_LINE_BYTES},
                {"rebase-merge/msgnum", _OPERATION_COUNT_BYTES},
                {"rebase-merge/end", _OPERATION_COUNT_BYTES},
                {"rebase-apply/applying", _OPERATION_COUNT_BYTES},
                {"rebase-apply/rebasing", _OPERATION_COUNT_BYTES},
                {"rebase-apply/head-name", _OPERATION_NAME_FILE_BYTES},
                {"rebase-apply/onto", _OPERATION_LINE_BYTES},
                {"rebase-apply/next", _OPERATION_COUNT_BYTES},
                {"rebase-apply/last", _OPERATION_COUNT_BYTES},
                {"sequencer/todo", _OPERATION_TODO_BYTES},
            };
            _operation_file_t *all[] = {&files.merge_head, &files.cherry_pick_head, &files.revert_head, &files.rebase_head, &files.merge_head_name, &files.merge_onto,
                                        &files.merge_number, &files.merge_end, &files.apply_applying, &files.apply_rebasing, &files.apply_head_name,
                                        &files.apply_onto, &files.apply_next, &files.apply_last, &files.todo};
            for (uint32_t index = 0; index < PYCO_COUNT_OF(all); index++)
            {
                _operation_file(allocator, git_directory, all[index]);
            }
            // A fault is no state: the read fails whole, in read_beneath's words, never a state that is not there.
            for (uint32_t index = 0; index < PYCO_COUNT_OF(all); index++)
            {
                filesystem::read_failure_t failure = all[index]->failure;
                if (failure == filesystem::read_failure_t::refused_room || failure == filesystem::read_failure_t::bad_name || failure == filesystem::read_failure_t::failed)
                {
                    snprintf(words, capacity, "the operation in progress could not be read: %s", error());
                    *refused = *refused || failure == filesystem::read_failure_t::refused_room;
                    for (uint32_t freed = 0; freed < PYCO_COUNT_OF(all); freed++)
                    {
                        _operation_free(allocator, all[freed]->bytes, all[freed]->size);
                    }
                    *out = {};
                    return false;
                }
            }
            bool rebase_merge = files.merge_head_name.present || files.merge_onto.present || files.merge_number.present || files.merge_end.present;
            bool rebase_apply = files.apply_applying.present || files.apply_rebasing.present || files.apply_next.present || files.apply_last.present || files.apply_head_name.present;
            if (rebase_merge || (rebase_apply && !files.apply_applying.present))
            {
                // A rebase - on the merge backend, or the apply one - stopped in one of its merges or not.
                out->operation = operation_t::rebase;
                out->in_merge = files.merge_head.present;
                const _operation_file_t &number = rebase_merge ? files.merge_number : files.apply_next;
                const _operation_file_t &end = rebase_merge ? files.merge_end : files.apply_last;
                const _operation_file_t &head_name = rebase_merge ? files.merge_head_name : files.apply_head_name;
                const _operation_file_t &onto = rebase_merge ? files.merge_onto : files.apply_onto;
                out->step = _operation_count(number.bytes, number.size);
                out->steps = _operation_count(end.bytes, end.size);
                _operation_head_name(head_name.bytes, head_name.size, out->head_name);
                _operation_object(onto.bytes, onto.size, name_length, out->onto);
                _operation_object(files.rebase_head.bytes, files.rebase_head.size, name_length, out->incoming);
            }
            else if (rebase_apply)
            {
                out->operation = operation_t::apply_mailbox;
                out->step = _operation_count(files.apply_next.bytes, files.apply_next.size);
                out->steps = _operation_count(files.apply_last.bytes, files.apply_last.size);
            }
            else if (files.merge_head.present)
            {
                out->operation = operation_t::merge;
                _operation_object(files.merge_head.bytes, files.merge_head.size, name_length, out->incoming);
            }
            else if (files.cherry_pick_head.present)
            {
                out->operation = operation_t::cherry_pick;
                _operation_object(files.cherry_pick_head.bytes, files.cherry_pick_head.size, name_length, out->incoming);
            }
            else if (files.revert_head.present)
            {
                out->operation = operation_t::revert;
                _operation_object(files.revert_head.bytes, files.revert_head.size, name_length, out->incoming);
            }
            else if (files.todo.present)
            {
                out->operation = _operation_todo(files.todo.bytes, files.todo.size); // between two steps of a sequence
            }
            for (uint32_t index = 0; index < PYCO_COUNT_OF(all); index++)
            {
                _operation_free(allocator, all[index]->bytes, all[index]->size);
            }
            return true;
        }

        // ---- a conflict checkout's paths checked ----

        // One `ls-files -u -z` or `--resolve-undo -z` record at `*at`: `<mode> <object> <stage>\t<path>\0`. -> false at
        // the end, or (`*bad`) for a record not that form.
        static bool _stage_record(string_t records, uint32_t *at, uint32_t *stage, string_t *path, bool *bad)
        {
            if (*at >= records.length)
            {
                return false;
            }
            const char *start = records.data + *at;
            const char *end = (const char *)memchr(start, 0, records.length - *at);
            uint32_t length = end ? (uint32_t)(end - start) : records.length - *at;
            *at += length + (end ? 1 : 0);
            const char *tab = (const char *)memchr(start, '\t', length);
            // the stage is the one digit before the tab, after a space
            if (!end || !tab || tab - start < 3 || tab[-2] != ' ' || tab[-1] < '1' || tab[-1] > '3' || tab + 1 == start + length)
            {
                *bad = true;
                return false;
            }
            *stage = (uint32_t)(tab[-1] - '0');
            *path = {tab + 1, (uint32_t)(start + length - (tab + 1))};
            return true;
        }

        checkout_refusal_t _checkout_check(string_t unmerged, string_t resolved, string_t paths, uint32_t path_count, conflict_side_t side, char *words, size_t capacity)
        {
            words[0] = 0;
            uint32_t wanted = side == conflict_side_t::ours ? 2u : side == conflict_side_t::theirs ? 3u
                                                                                                   : 0u;
            uint32_t at_path = 0;
            for (uint32_t path_index = 0; path_index < path_count && at_path < paths.length; path_index++)
            {
                const char *start = paths.data + at_path;
                const char *end = (const char *)memchr(start, 0, paths.length - at_path);
                string_t path = {start, end ? (uint32_t)(end - start) : paths.length - at_path};
                at_path += path.length + 1;
                bool conflicted = false;
                bool sided = false;
                bool bad = false;
                uint32_t stage = 0;
                string_t found = {};
                for (uint32_t at = 0; _stage_record(unmerged, &at, &stage, &found, &bad);)
                {
                    if (string_equals(found, path))
                    {
                        conflicted = true;
                        sided = sided || stage == wanted;
                    }
                }
                for (uint32_t at = 0; side == conflict_side_t::markers && !conflicted && !bad && _stage_record(resolved, &at, &stage, &found, &bad);)
                {
                    conflicted = string_equals(found, path); // a resolved conflict git can put back
                }
                char quoted[4 * 160 + 1];
                if (bad)
                {
                    snprintf(words, capacity, "ls-files' record is not its form");
                    return checkout_refusal_t::failed;
                }
                if (!conflicted)
                {
                    snprintf(words, capacity, "'%s' is %s: nothing was done", _quoted(quoted, sizeof(quoted), path.data, path.length, 160),
                             side == conflict_side_t::markers ? "in no conflict, and has none to put back" : "in no conflict");
                    return checkout_refusal_t::not_unmerged;
                }
                if (wanted && !sided)
                {
                    snprintf(words, capacity, "'%s' has no %s version - that side deleted it: nothing was done", _quoted(quoted, sizeof(quoted), path.data, path.length, 160),
                             side == conflict_side_t::ours ? "our" : "their");
                    return checkout_refusal_t::no_side;
                }
            }
            return checkout_refusal_t::none;
        }
    } // namespace git
} // namespace pyco
