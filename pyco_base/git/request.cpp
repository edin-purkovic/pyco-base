// request.cpp - what a repository is asked. A one-shot request is a command started on the context's process
// thread, its output gathered as it comes and parsed once the command has ended - on a worker of the description's
// jobs context, or by take on the caller's thread: status, an entry, a blob as checkout writes it (its output the
// answer, nothing to parse). A blob as stored is asked of the repository's cat-file (batch.cpp) and framed as it comes.
// Each is taken once.

#include "internal.h"
#include <errno.h>
#include <limits.h>
#include <stdlib.h> // atoi: a progress line's percent
#include <stdio.h>
#include <string.h>

namespace pyco
{
    namespace git
    {
        static const char *const _KIND_NAMES[] = {"status", "blob", "blob", "entry", "changes", "blame", "log", "refs", "worktrees", "write", "ignore_sources", "hunks", "stash_list", "sync", "operation", "conflict_checkout", "line_counts", "switch_to", "stash_push", "stash_apply", "marker_sizes"};                                        // by _request_kind_t: a call's name
        static const char *const _KIND_WORDS[] = {"a status", "a blob", "a blob", "an entry", "changes", "a blame", "a log", "refs", "worktrees", "a write", "ignore sources", "hunks", "a stash list", "a sync", "an operation's write", "a conflict checkout", "line counts", "a switch", "a stash pushed", "a stash applied", "marker sizes"}; // ... and what it asked for
        static_assert(PYCO_COUNT_OF(_KIND_NAMES) == (uint32_t)_request_kind_t::marker_sizes + 1 && PYCO_COUNT_OF(_KIND_WORDS) == PYCO_COUNT_OF(_KIND_NAMES), "a name and words for every request kind");

        // Under the lock: a request held, or null - a whole write's let go by a cancel is no one's (`orphaned`).
        static _request_slot_t *_held(git_context_t *state, request_t request)
        {
            _request_slot_t *slot = pool_get(&state->requests, request.handle);
            return slot && !slot->orphaned ? slot : nullptr;
        }

        static uint32_t _name_length(const _repository_slot_t *repository) { return repository->object_format == object_format_t::sha256 ? 64 : 40; }

        // The empty tree's name in the repository's object format: what changes from an unborn HEAD compares
        // from - `git hash-object -t tree /dev/null`, each format's.
        static const char *_empty_tree(const _repository_slot_t *repository)
        {
            return repository->object_format == object_format_t::sha256 ? "6ef19b41225c5369f1c104d45d8d85efa9b057b53b14b4b9b939dd74decc5321" : "4b825dc642cb6eb9a060e54bf8d69288fbee4904";
        }

        // changes' command, into `arguments` (sixteen): diff-tree between two revisions, diff-index --cached to the index
        // for an empty `to`; read-only plumbing, which reads none of the diff.* settings a porcelain diff does but
        // diff.renameLimit, which -l pins (`limit`); every path literal, the revisions after --end-of-options. -> how many.
        static uint32_t _changes_arguments(const char *from, string_t to, string_t path, const char *limit, const char **arguments)
        {
            uint32_t count = 0;
            arguments[count++] = "--literal-pathspecs";
            arguments[count++] = "--no-optional-locks";
            arguments[count++] = to.length ? "diff-tree" : "diff-index";
            arguments[count++] = to.length ? "-r" : "--cached";
            arguments[count++] = "-z";
            arguments[count++] = "-M";
            arguments[count++] = limit;
            arguments[count++] = "--end-of-options";
            arguments[count++] = from;
            if (to.length)
            {
                arguments[count++] = to.data;
            }
            if (path.length)
            {
                arguments[count++] = "--";
                arguments[count++] = path.data;
            }
            return count;
        }

        // A copy with a zero after it, for argv and for the slot: `{}` where its room was refused, every
        // caller asking `.data`.
        static string_t _copied(allocator_t *allocator, string_t text)
        {
            char *copy = (char *)allocate(allocator, (size_t)text.length + 1, 1); // written whole: the text, then the zero
            if (!copy)
            {
                return {};
            }
            if (text.length)
            {
                memcpy(copy, text.data, text.length);
            }
            copy[text.length] = 0;
            return {copy, text.length};
        }

        static void _copied_free(allocator_t *allocator, string_t *text)
        {
            if (text->data)
            {
                free(allocator, (char *)text->data, (size_t)text->length + 1);
            }
            *text = {};
        }

        // The answer parsed into the slot: the output copied to its exact size (the result's own), the gathered list
        // let go. Only the parse touches these while it runs.
        // The command of each stage of ignore_sources, into `arguments` (seven): -> how many. Read-only, each.
        static uint32_t _ignore_stage(uint32_t stage, const char **arguments)
        {
            static const char *const stages[3][6] = {
                {"--no-optional-locks", "config", "-z", "--show-origin", "--path", "--get"}, // core.excludesFile follows
                {"--no-optional-locks", "config", "--bool", "--get", "core.ignorecase"},
                {"--no-optional-locks", "rev-parse", "--path-format=absolute", "--git-path", "info/exclude"},
            };
            static const uint32_t counts[3] = {6, 5, 5};
            for (uint32_t index = 0; index < counts[stage]; index++)
            {
                arguments[index] = stages[stage][index];
            }
            if (stage == 0)
            {
                arguments[counts[0]] = "core.excludesFile";
                return counts[0] + 1;
            }
            return counts[stage];
        }

        // **One of git's two ignore files**, read as git reads it: through a link, nothing at IGNORE_MAXIMUM_BYTES or
        // more - refused from its size before a byte is read - and nothing at all for one that is missing or cannot be
        // read, which git skips. `= {}` for no path. -> false where a room was refused: its bytes' room, had
        // before it is opened, or the parse's - never a file skipped for it, nor rules half parsed.
        // `programs` and `tokens`: what the sources before it hold, a chain of their own, and its own added once parsed
        // - so the sources never start a path's chain past IGNORE_MAXIMUM_PROGRAMS or
        // IGNORE_MAXIMUM_PROGRAM_TOKENS: one that would take them past is not followed, said by its parse.
        static bool _ignore_file(allocator_t *allocator, string_t path, bool ignore_case, uint32_t *programs, uint32_t *tokens, filesystem::ignore_rules_t *rules)
        {
            *rules = {};
            filesystem::path_info_t information = {};
            if (!path.length || !filesystem::info(path.data, &information) || information.kind != filesystem::path_kind_t::file)
            {
                return true;
            }
            if (information.size >= filesystem::IGNORE_MAXIMUM_BYTES)
            {
                rules->too_large = true;
                rules->source = path; // the answer's own string, alive while the answer is
                return true;
            }
            size_t allocated = (size_t)information.size + 1;
            char *bytes = (char *)allocate(allocator, allocated, 1);
            if (!bytes)
            {
                return false;
            }
            filesystem::file_t file = filesystem::open(path.data, filesystem::file_mode_t::read);
            if (!filesystem::is_open(file))
            {
                free(allocator, bytes, allocated);
                return true; // unreadable: git skips it too
            }
            size_t size = filesystem::read(file, bytes, (size_t)information.size); // short where it shrank since it was asked
            filesystem::close(file);
            bytes[size] = 0;
            bool parsed = filesystem::parse(allocator, bytes, size, string(""), path, rules, {.case_insensitive = ignore_case, .programs_above = *programs, .program_tokens_above = *tokens}); // false: a refused room alone
            free(allocator, bytes, allocated);
            *programs += parsed ? rules->programs : 0; // within the bounds: parse took the chain past neither
            *tokens += parsed ? rules->program_tokens : 0;
            return parsed;
        }

        // A path as the answer keeps it: absolute as git gave it, or a relative one joined to the root.
        static uint32_t _rooted(char *out, size_t capacity, string_t root, string_t path)
        {
            bool absolute = path.length && (path.data[0] == '/' || (path.length > 2 && path.data[1] == ':'));
            int written = absolute || !path.length ? snprintf(out, capacity, "%.*s", (int)path.length, path.data) : snprintf(out, capacity, "%.*s/%.*s", (int)root.length, root.data, (int)path.length, path.data);
            return (uint32_t)minimum((size_t)maximum(written, 0), capacity - 1);
        }

        // **ignore_sources' answer**, from its three stages: where core.excludesFile is and who set it - or git's
        // default - core.ignoreCase, and info/exclude; then both files read and parsed with it.
        static bool _ignore_sources_build(_request_slot_t *slot)
        {
            ignore_sources_t *sources = &slot->sources;
            *sources = {};
            string_t origin = {};
            string_t value = {};
            if (slot->stage_code[0] == 0 && !_excludes_setting(slot->stage_text[0], &origin, &value))
            {
                snprintf(slot->words, sizeof(slot->words), "core.excludesFile's answer is not git config's");
                return false;
            }
            string_t exclude = slot->stage_text[2];
            while (exclude.length && (exclude.data[exclude.length - 1] == '\n' || exclude.data[exclude.length - 1] == '\r'))
            {
                exclude.length--;
            }
            if (!exclude.length || (exclude.data[0] != '/' && !(exclude.length > 2 && exclude.data[1] == ':')))
            {
                snprintf(slot->words, sizeof(slot->words), "rev-parse's info/exclude is not an absolute path");
                return false;
            }
            sources->ignore_case = slot->stage_code[1] == 0 && slot->stage_text[1].length >= 4 && memcmp(slot->stage_text[1].data, "true", 4) == 0;
            // The three paths in one allocation, each with a zero after it.
            size_t capacity = (size_t)exclude.length + slot->root.length + value.length + slot->name.length + slot->root.length + origin.length + 8;
            char *text = allocate_array<char>(slot->allocator, capacity);
            if (!text)
            {
                snprintf(slot->words, sizeof(slot->words), "the room for its paths was refused");
                slot->refused = true;
                return false;
            }
            char *at = text;
            uint32_t length = _rooted(at, capacity, {}, exclude);
            sources->exclude_path = {at, length};
            at += length + 1;
            length = value.length ? _rooted(at, capacity - (size_t)(at - text), slot->root, value) : _rooted(at, capacity - (size_t)(at - text), {}, slot->name); // unset: git's default
            sources->excludes_file_path = {at, length};
            at += length + 1;
            length = _rooted(at, capacity - (size_t)(at - text), slot->root, origin); // "file:.git/config" is the root's
            sources->excludes_file_origin = {at, length};
            sources->_allocator = slot->allocator;
            sources->_text = text;
            sources->_text_bytes = (uint32_t)capacity;
            // In the order git asks them - info/exclude, then core.excludesFile - as one chain.
            uint32_t programs = 0;
            uint32_t tokens = 0;
            if (!_ignore_file(slot->allocator, sources->exclude_path, sources->ignore_case, &programs, &tokens, &sources->exclude) ||
                !_ignore_file(slot->allocator, sources->excludes_file_path, sources->ignore_case, &programs, &tokens, &sources->excludes_file))
            {
                close(sources); // never an answer with a file's rules left out for a room
                snprintf(slot->words, sizeof(slot->words), "the room for an ignore file's rules was refused");
                slot->refused = true;
                return false;
            }
            return true;
        }

        static bool _parse(_request_slot_t *slot)
        {
            if (slot->kind == _request_kind_t::ignore_sources)
            {
                list_free(&slot->output);
                return _ignore_sources_build(slot);
            }
            uint32_t length = slot->output.length;
            if (slot->kind == _request_kind_t::checkout)
            {
                // One allocation, as a blob's: the name, a zero, the bytes, a zero - each written here, so not zeroed.
                blob_t *blob = &slot->blob;
                char *bytes = (char *)allocate(slot->allocator, (size_t)slot->name.length + 1 + length + 1, 1);
                if (!bytes)
                {
                    list_free(&slot->output);
                    snprintf(slot->words, sizeof(slot->words), "the room for its bytes was refused");
                    slot->refused = true;
                    return false;
                }
                blob->_allocator = slot->allocator;
                blob->_text_bytes = slot->name.length + 1 + length + 1;
                blob->_text = bytes;
                memcpy(blob->_text, slot->name.data, slot->name.length + 1);
                if (length)
                {
                    memcpy(blob->_text + slot->name.length + 1, slot->output.data, length);
                }
                blob->_text[blob->_text_bytes - 1] = 0;
                blob->object_name = {blob->_text, slot->name.length};
                blob->bytes = {blob->_text + slot->name.length + 1, length};
                list_free(&slot->output);
                return true;
            }
            char *text = _terminated(slot->allocator, slot->output);
            list_free(&slot->output);
            if (!text)
            {
                snprintf(slot->words, sizeof(slot->words), "the room for its answer was refused");
                slot->refused = true;
                return false;
            }
            bool parsed = slot->kind == _request_kind_t::entry          ? _entry_parse(slot->allocator, text, length, slot->name_length, slot->name, slot->index, &slot->entry, slot->words, sizeof(slot->words))
                          : slot->kind == _request_kind_t::changes      ? _changes_parse(slot->allocator, text, length, slot->name_length, &slot->changes, slot->words, sizeof(slot->words), &slot->refused, slot->entries_maximum,
                                                                                         slot->output_cut)
                          : slot->kind == _request_kind_t::refs         ? _refs_parse(slot->allocator, text, length, slot->name_length, slot->tracking, &slot->refs, slot->words, sizeof(slot->words), &slot->refused)
                          : slot->kind == _request_kind_t::worktrees    ? _worktrees_parse(slot->allocator, text, length, slot->name_length, &slot->worktrees, slot->words, sizeof(slot->words), &slot->refused)
                          : slot->kind == _request_kind_t::hunks        ? _hunks_parse(slot->allocator, text, length, slot->hunks.side, &slot->hunks, slot->words, sizeof(slot->words), &slot->refused, slot->output_cut)
                          : slot->kind == _request_kind_t::stash_list   ? _stash_list_parse(slot->allocator, text, length, slot->name_length, &slot->stashes, slot->words, sizeof(slot->words), &slot->refused)
                          : slot->kind == _request_kind_t::line_counts  ? _line_counts_parse(slot->allocator, text, length, &slot->counts, slot->words, sizeof(slot->words), &slot->refused)
                          : slot->kind == _request_kind_t::marker_sizes ? _marker_sizes_parse(slot->allocator, text, length, slot->name, slot->marker_count, &slot->markers, slot->words, sizeof(slot->words), &slot->refused)
                                                                        : _status_parse(slot->allocator, text, length, slot->name_length, &slot->status, slot->words, sizeof(slot->words), &slot->refused);
            if (!parsed)
            {
                free(slot->allocator, text, (size_t)length + 1);
                return false;
            }
            if (slot->kind == _request_kind_t::hunks && slot->between)
            {
                slot->hunks.whole_only = true; // a commit's hunks: no apply door takes them into the index
            }
            // The operation in progress, just after git's status ended: the moment's. A fault reading it fails the status
            // as a request - never a state that is not there.
            if (slot->kind == _request_kind_t::status &&
                !_operation_read(slot->allocator, slot->git_directory, slot->name_length, &slot->status.operation, slot->words, sizeof(slot->words), &slot->refused))
            {
                close(&slot->status); // its text with it
                return false;
            }
            return true;
        }

        static void _parse_job(void *user_data, uint32_t worker_index)
        {
            PYCO_UNUSED(worker_index);
            _request_slot_t *slot = (_request_slot_t *)user_data;
            slot->parsed = _parse(slot);
            application::wake(); // a loop at rest turns, and the app's done() finds it; nothing before init
        }

        // **A commit refused on its output** - "nothing to commit", "no changes added to commit": git says why on its
        // output, after the status it shows, and nothing on its error stream. Its last line that is not empty, its
        // control bytes escaped, is the failure's words - git's own; the exit code is let go, as the words now say it.
        static void _output_words(_request_slot_t *slot)
        {
            const char *said = slot->ran.error ? slot->ran.error : "";
            if (strcspn(said, "\r\n") || !slot->output.length)
            {
                return; // the error stream said something: its first line is the failure's, as for every command
            }
            uint32_t end = slot->output.length;
            while (end && (slot->output.data[end - 1] == '\n' || slot->output.data[end - 1] == '\r'))
            {
                end--;
            }
            uint32_t begin = end;
            while (begin && slot->output.data[begin - 1] != '\n' && slot->output.data[begin - 1] != '\r')
            {
                begin--;
            }
            if (begin == end)
            {
                return;
            }
            _quoted(slot->words, sizeof(slot->words), slot->output.data + begin, end - begin, UINT32_MAX);
            slot->ran.code = 0; // take says `words`, as for every failure whose words are had
        }

        // A follow-up stage's command started in the request's root, its output and error gathered afresh; the stage before's
        // ending let go - the request's own is kept in `asked_ran`. -> false where git could not be started: the request's
        // own words given back, and it fails as it would have.
        static bool _unborn_stage(git_context_t *state, _request_slot_t *slot, uint32_t stage, const char *const *arguments, uint32_t count)
        {
            slot->unborn_stage = stage;
            _ran_free(state, &slot->ran);
            list_clear(&slot->output);
            list_init(&slot->error, state->allocator, 256);
            slot->error_past = false;
            int32_t system_error = 0;
            if (!_start(state, slot->stops, slot->root.data, arguments, count, _command_t::once, 0, &slot->child, &system_error, &slot->refused))
            {
                slot->child = {};
                list_free(&slot->error);
                slot->ran = slot->asked_ran;
                slot->ran.refused = slot->refused; // a follow-up refused its room: the answer is not known, and is refused
                slot->asked_ran = {};
                return false;
            }
            return true;
        }

        // **An unborn HEAD is no failure, the one rule**, under the lock, as `_advance` hands over a request at
        // HEAD that has ended. git's words cannot tell HEAD before its first commit from a name that does not exist, so a
        // request that failed asks: `rev-parse --verify -q HEAD^{commit}` - exit 1, HEAD is no commit - then `symbolic-ref
        // -q HEAD` - exit 0, it names a branch: no commit yet. Then the answer is the command's: an entry missing, a log
        // empty, a blame missing, and changes again from the empty tree. Anything else - HEAD resolves, or names no
        // branch (a detached HEAD at nothing: a broken repository) - gives the request's own words back. Nothing costs a
        // request that succeeded. -> true where a stage was started or the answer given: nothing more for `_advance` to do.
        static bool _unborn_follow_up(git_context_t *state, _request_slot_t *slot)
        {
            switch (slot->unborn_stage)
            {
            case 0:
            {
                if (slot->ran.code == 0)
                {
                    return false; // answered: nothing to follow
                }
                slot->asked_ran = slot->ran; // its words, kept
                slot->ran = {};
                const char *arguments[] = {"--no-optional-locks", "rev-parse", "--verify", "-q", "HEAD^{commit}"}; // a commit, not a name: a detached HEAD at nothing names one
                return _unborn_stage(state, slot, 1, arguments, PYCO_COUNT_OF(arguments));
            }
            case 1:
            {
                if (slot->ran.code != 1)
                {
                    break; // HEAD resolves, or rev-parse failed otherwise: the request's own failure
                }
                const char *arguments[] = {"--no-optional-locks", "symbolic-ref", "-q", "HEAD"};
                return _unborn_stage(state, slot, 2, arguments, PYCO_COUNT_OF(arguments));
            }
            case 2:
            {
                if (slot->ran.code != 0)
                {
                    break; // HEAD names no branch: a detached HEAD at nothing is a broken repository, not a fresh one
                }
                _ran_free(state, &slot->asked_ran);
                _ran_free(state, &slot->ran);
                list_clear(&slot->output);
                if (slot->kind == _request_kind_t::changes)
                {
                    char limit[24];
                    snprintf(limit, sizeof(limit), "-l%u", RENAME_LIMIT);
                    const char *arguments[16] = {};
                    uint32_t count = _changes_arguments(slot->empty_tree, slot->to, slot->name, limit, arguments);
                    list_init(&slot->error, state->allocator, 256);
                    slot->error_past = false;
                    slot->unborn_stage = 3;
                    int32_t system_error = 0;
                    if (!_start(state, slot->stops, slot->root.data, arguments, count, _command_t::once, 0, &slot->child, &system_error, &slot->refused))
                    {
                        slot->child = {};
                        snprintf(slot->words, sizeof(slot->words), "%s%s", slot->refused ? "the room for its arguments was refused" : "git could not be started: ", slot->refused ? "" : strerror(system_error));
                        slot->state = _request_state_t::failed;
                    }
                    return true;
                }
                slot->entry = {};
                slot->entry.missing = slot->kind == _request_kind_t::entry; // nothing at that path: there is no commit
                slot->unborn = slot->kind == _request_kind_t::blame;
                slot->state = _request_state_t::parsed; // a log empty, a blame missing, an entry missing
                return true;
            }
            default:
                return false; // changes from the empty tree: an answer as any other request's
            }
            // the request's own failure, its words given back
            _ran_free(state, &slot->ran);
            slot->ran = slot->asked_ran;
            slot->asked_ran = {};
            return false;
        }

        static void _sync_advance(git_context_t *state, _request_slot_t *slot);      // below, with the doors
        static void _operation_advance(git_context_t *state, _request_slot_t *slot); // ... and the operation's

        // **A request moved on**, under the lock. A blob: its repository's cat-file framed. A one-shot: its bytes
        // gathered and, once both streams are at their end and it has exited, its child let go and its output handed
        // to the parse - a checkout's at once, being only a copy; a parse on a worker that has finished read.
        static void _advance(git_context_t *state, _request_slot_t *slot)
        {
            if (slot->kind == _request_kind_t::sync)
            {
                _sync_advance(state, slot);
                return;
            }
            if (slot->kind == _request_kind_t::operation || slot->kind == _request_kind_t::conflict_checkout || slot->tree)
            {
                _operation_advance(state, slot); // the two staged writes share their bytes' gathering
                return;
            }
            if (slot->kind == _request_kind_t::blob)
            {
                _repository_slot_t *repository = pool_get(&state->repositories, slot->repository.handle);
                if (repository && slot->state == _request_state_t::running)
                {
                    _batch_advance(state, repository);
                }
                return;
            }
            if (slot->state == _request_state_t::running)
            {
                bool past = false;
                if (slot->kind == _request_kind_t::log && slot->unborn_stage == 0)
                {
                    slot->refused = slot->refused || !_drain_within(state->processes, slot->child, process::stream_t::output, &slot->output, slot->output_bound); // past it, git waits for parts to be taken
                }
                else
                {
                    _drain(state->processes, slot->child, process::stream_t::output, &slot->output, slot->output_bound, &past, &slot->refused);
                }
                _drain(state->processes, slot->child, process::stream_t::error, &slot->error, COMMAND_ERROR_BYTES, &slot->error_past, &slot->refused);
                bool streamed = slot->unborn_stage == 0; // a follow-up stage's output is its own, no blame's or log's
                bool read = slot->refused                                      ? false
                            : streamed && slot->kind == _request_kind_t::blame ? _blame_read(&slot->blame, slot->output.data, slot->output.length, slot->words, sizeof(slot->words), &slot->refused)
                            : streamed && slot->kind == _request_kind_t::log   ? _log_read(&slot->log, &slot->output, slot->words, sizeof(slot->words), &slot->refused)
                                                                               : true;
                if (slot->refused && read == false && !slot->words[0])
                {
                    snprintf(slot->words, sizeof(slot->words), "the room for what git said was refused"); // ended as the bound ends it
                }
                if (!read && !slot->whole) // a whole write's output is never its form's question: it runs on, drained
                {
                    process::release(state->processes, slot->child); // what it says is not its form's: no more of it is read
                    slot->child = {};
                    slot->ran.started = true;
                    slot->state = _request_state_t::failed;
                    return;
                }
                process::exit_t ending = {};
                bool ended = process::at_end(state->processes, slot->child, process::stream_t::output) && process::at_end(state->processes, slot->child, process::stream_t::error) &&
                             process::exited(state->processes, slot->child, &ending);
                bool cut = past && !slot->whole; // past the bound a whole write's words are cut, never the write
                if (!cut && !ended)
                {
                    return;
                }
                process::release(state->processes, slot->child); // ended, or past the bound: killed with its group
                slot->child = {};
                slot->ran.started = true;
                slot->output_cut = cut && slot->readable_cut; // a history's read: what came is read in part, `more` or `cut`
                slot->ran.too_much = cut && !slot->output_cut;
                slot->ran.timed_out = ending.timed_out;
                slot->ran.stalled = ending.stalled;
                slot->ran.seconds = state->command_seconds;
                slot->ran.code = slot->output_cut ? 0 : ended && !cut && !ending.signal && !ending.timed_out && !ending.stalled ? ending.code
                                                                                                                                : -1;
                slot->ran.error = _terminated(slot->allocator, slot->error);
                slot->ran.error_length = slot->error.length;
                list_free(&slot->error);
                if (!slot->ran.error)
                {
                    // Its words' room refused: no answer is read beside words that are not had.
                    slot->refused = true;
                    slot->ran.refused = true;
                    list_free(&slot->output);
                    slot->state = _request_state_t::failed;
                    return;
                }
                if (slot->at_head && _unborn_follow_up(state, slot))
                {
                    return; // a stage started, or the unborn HEAD's answer given
                }
                if (slot->kind == _request_kind_t::ignore_sources)
                {
                    // Each stage's answer kept. git config's exit 1 is "not set", an answer; any other failure is one.
                    if (slot->ran.code != 0 && !(slot->stage < 2 && slot->ran.code == 1))
                    {
                        list_free(&slot->output);
                        slot->state = _request_state_t::failed;
                        return;
                    }
                    slot->stage_text[slot->stage] = _copied(slot->allocator, {slot->output.data, slot->output.length});
                    if (!slot->stage_text[slot->stage].data)
                    {
                        snprintf(slot->words, sizeof(slot->words), "the room for what a stage said was refused");
                        slot->refused = true;
                        list_free(&slot->output);
                        slot->state = _request_state_t::failed;
                        return;
                    }
                    slot->stage_code[slot->stage] = slot->ran.code;
                    list_clear(&slot->output);
                    slot->ran.code = 0;
                    if (slot->stage < 2)
                    {
                        slot->stage++;
                        _ran_free(state, &slot->ran);
                        list_init(&slot->error, state->allocator, 256);
                        slot->error_past = false;
                        const char *arguments[7] = {};
                        uint32_t count = _ignore_stage(slot->stage, arguments);
                        int32_t system_error = 0;
                        if (!_start(state, slot->stops, slot->root.data, arguments, count, _command_t::once, 0, &slot->child, &system_error, &slot->refused))
                        {
                            slot->child = {};
                            snprintf(slot->words, sizeof(slot->words), "%s%s", slot->refused ? "the room for its arguments was refused" : "git could not be started: ", slot->refused ? "" : strerror(system_error));
                            slot->state = _request_state_t::failed;
                        }
                        return;
                    }
                }
                if (slot->kind == _request_kind_t::write && slot->checking && slot->ran.code == 1)
                {
                    // rev-parse --verify --quiet: no such branch - which git's add would have made from a remote's
                    snprintf(slot->words, sizeof(slot->words), "no branch '%s': the existing-branch form never creates one - the new-branch form does", slot->branch.data);
                    slot->ran.code = 0; // the words are the library's
                    list_free(&slot->output);
                    slot->state = _request_state_t::failed;
                    return;
                }
                if (slot->ran.code != 0)
                {
                    if (slot->words_on_output && slot->ran.code > 0)
                    {
                        _output_words(slot);
                    }
                    list_free(&slot->output);
                    slot->state = _request_state_t::failed;
                    return;
                }
                if (slot->kind == _request_kind_t::write && slot->checking)
                {
                    // The branch is there: the add itself, a write with no time limit.
                    slot->checking = false;
                    _ran_free(state, &slot->ran);
                    list_clear(&slot->output);
                    list_init(&slot->error, state->allocator, 256);
                    slot->error_past = false;
                    const char *arguments[] = {"worktree", "add", "-q", "--", slot->name.data, slot->branch.data}; // -q: its "Preparing worktree" line would come before git's refusal
                    int32_t system_error = 0;
                    if (!_start(state, slot->stops, slot->root.data, arguments, PYCO_COUNT_OF(arguments), _command_t::write, 0, &slot->child, &system_error, &slot->refused))
                    {
                        slot->child = {};
                        snprintf(slot->words, sizeof(slot->words), "%s%s", slot->refused ? "the room for its arguments was refused" : "git could not be started: ", slot->refused ? "" : strerror(system_error));
                        slot->state = _request_state_t::failed;
                    }
                    return;
                }
                if (slot->kind == _request_kind_t::write)
                {
                    slot->state = _request_state_t::parsed; // done: there is nothing to read
                    return;
                }
                if (slot->kind == _request_kind_t::log)
                {
                    bool whole = slot->log.at == slot->output.length;
                    snprintf(slot->words, sizeof(slot->words), "%s", whole ? "" : "its output was cut short inside a commit");
                    slot->state = whole ? _request_state_t::parsed : _request_state_t::failed;
                    return;
                }
                if (slot->kind == _request_kind_t::blame)
                {
                    // Read as it came: whole, or cut short inside an entry.
                    bool whole = !slot->blame.in_entry && slot->blame.at == slot->output.length;
                    snprintf(slot->words, sizeof(slot->words), "%s", whole ? "" : "its output was cut short inside an entry");
                    slot->state = whole ? _request_state_t::parsed : _request_state_t::failed;
                    return;
                }
                slot->state = _request_state_t::collected;
                if (slot->kind == _request_kind_t::checkout)
                {
                    slot->parsed = _parse(slot);
                    slot->state = _request_state_t::parsed;
                    return;
                }
                if (jobs::is_valid(state->jobs))
                {
                    slot->state = _request_state_t::parsing;
                    if (!jobs::run(state->jobs, {_parse_job, slot}, &slot->group))
                    {
                        slot->state = _request_state_t::collected; // the queue is full: take parses it
                    }
                }
            }
            if (slot->state == _request_state_t::parsing && jobs::is_done(&slot->group))
            {
                slot->state = slot->parsed ? _request_state_t::parsed : _request_state_t::failed;
            }
        }

        // Everything a request holds let go, and its slot freed - under the lock, never while a worker parses it. A
        // blob still in its repository's cat-file stays there, its answer read through and dropped.
        static void _request_free(git_context_t *state, request_t request, _request_slot_t *slot)
        {
            if (handle_is_valid(slot->child.handle))
            {
                process::release(state->processes, slot->child); // a command still running: killed and reaped
            }
            list_free(&slot->output);
            list_free(&slot->error);
            _ran_free(state, &slot->ran);
            _ran_free(state, &slot->asked_ran);
            close(&slot->status); // answered and never taken; nothing once taken
            close(&slot->blob);
            close(&slot->entry);
            close(&slot->changes);
            _blame_reader_free(&slot->blame);
            _log_reader_free(&slot->log);
            close(&slot->refs);
            close(&slot->worktrees);
            close(&slot->hunks);
            close(&slot->sources);
            close(&slot->stashes);
            close(&slot->counts);
            close(&slot->markers);
            if (slot->sync)
            {
                _sync_state_t *sync = slot->sync;
                _copied_free(slot->allocator, &sync->remote);
                _copied_free(slot->allocator, &sync->head_ref);
                _copied_free(slot->allocator, &sync->upstream);
                _copied_free(slot->allocator, &sync->upstream_remote);
                _copied_free(slot->allocator, &sync->upstream_merge);
                list_free(&sync->before);
                list_free(&sync->changes);
                list_free(&sync->change_text);
                free(slot->allocator, sync, sizeof(_sync_state_t));
                slot->sync = nullptr;
            }
            if (slot->operation)
            {
                free(slot->allocator, slot->operation, sizeof(_operation_slot_t));
                slot->operation = nullptr;
            }
            if (slot->tree)
            {
                free(slot->allocator, slot->tree, sizeof(_tree_slot_t));
                slot->tree = nullptr;
            }
            if (slot->checkout)
            {
                _checkout_slot_t *checkout = slot->checkout;
                if (checkout->paths.data)
                {
                    free(slot->allocator, (void *)checkout->paths.data, checkout->paths.length);
                }
                list_free(&checkout->unmerged);
                free(slot->allocator, checkout, sizeof(_checkout_slot_t));
                slot->checkout = nullptr;
            }
            if (slot->git_directory)
            {
                free(slot->allocator, slot->git_directory, strlen(slot->git_directory) + 1);
                slot->git_directory = nullptr;
            }
            for (uint32_t stage = 0; stage < 3; stage++)
            {
                _copied_free(slot->allocator, &slot->stage_text[stage]);
            }
            _copied_free(slot->allocator, &slot->branch);
            _copied_free(slot->allocator, &slot->root);
            _copied_free(slot->allocator, &slot->name);
            _copied_free(slot->allocator, &slot->to);
            _stops_release(state, slot->stops);
            pool_release(&state->requests, request.handle); // zeroes the slot
        }

        static request_t _slot_handle(git_context_t *state, uint32_t index) { return {handle_make(index, state->requests.type, (uint32_t)atomic_load(&state->requests.generations[index]))}; }

        // Under the lock: **every whole write a cancel let go, read on**, and each that has ended let go - so git never
        // blocks on a full pipe while nobody holds its handle. Done, wait and unfinished each ask it.
        static void _orphans_advance(git_context_t *state)
        {
            for (uint32_t index = 0; index < state->requests.capacity; index++)
            {
                _request_slot_t *slot = &state->requests.items[index];
                if (!slot->allocator || !slot->orphaned)
                {
                    continue;
                }
                _advance(state, slot);
                if (slot->state != _request_state_t::running)
                {
                    _request_free(state, _slot_handle(state, index), slot);
                }
            }
        }

        // Under the lock: **a whole write waited for to its end** - read as it goes, so git never blocks on a full pipe -
        // with no bound: what close and destroy do before anything is killed. The lock is let go while it waits, so a
        // request may be let go meanwhile (a cancel orphans it, a take frees it): it is asked for again by its handle.
        static void _whole_awaited(git_context_t *state, request_t request)
        {
            for (;;)
            {
                _request_slot_t *slot = pool_get(&state->requests, request.handle); // an orphan too: its handle is no one's
                if (!slot || !slot->whole || slot->state != _request_state_t::running)
                {
                    return;
                }
                _advance(state, slot);
                if (slot->state != _request_state_t::running || !handle_is_valid(slot->child.handle))
                {
                    return;
                }
                process::process_t child = slot->child;
                bool streams_over = process::at_end(state->processes, child, process::stream_t::output) && process::at_end(state->processes, child, process::stream_t::error);
                unlock(state->mutex);
                if (streams_over)
                {
                    process::wait(state->processes, child, 0.25); // its exit is next
                }
                else
                {
                    process::wait_output(state->processes, child, 0.25);
                }
                lock(state->mutex);
            }
        }

        // Under the lock: a request's slot, its kind and bound set and its repository's stops held, or null when
        // MAXIMUM_REQUESTS are out.
        static _request_slot_t *_request_make(git_context_t *state, repository_t owner, _repository_slot_t *repository, _request_kind_t kind, uint32_t output_bound, handle_t *handle)
        {
            *handle = pool_alloc(&state->requests);
            _request_slot_t *slot = handle_is_valid(*handle) ? pool_get(&state->requests, *handle) : nullptr;
            if (slot)
            {
                slot->allocator = state->allocator;
                slot->kind = kind;
                slot->state = _request_state_t::running;
                slot->output_bound = output_bound;
                list_init(&slot->output, state->allocator, 4096);
                list_init(&slot->error, state->allocator, 256);
                slot->stops = _stops_hold(repository->stops);
                slot->owner = owner;
            }
            return slot;
        }

        // `*refused` written always, where given: false until a door finds a room of its own refused.
        static void _refused_none(bool *refused)
        {
            if (refused)
            {
                *refused = false;
            }
        }

        // **A one-shot request's command started**, in `root` (allocated: let go here), `contents` written to its input
        // and the input closed when there are any (`data` not null, however short), and its child given to the slot
        // made under the lock before - or the slot let go. -> the request, or invalid + error(). **Never started
        // without its rooms**: `held` false - a copy the door made refused - or `root` null, and the slot is
        // let go, no git runs, and it answers invalid with `*refused` set: a root that is not had would start git in
        // the app's own directory, another repository.
        static request_t _started(git_context_t *state, handle_t handle, char *root, bool held, bool *refused, const char *const *arguments, uint32_t count, const char *who, string_t contents = {}, _command_t command = _command_t::once, const char *environment_entry = nullptr)
        {
            if (!held || !root)
            {
                if (root)
                {
                    free(state->allocator, root, strlen(root) + 1);
                }
                lock(state->mutex);
                _request_slot_t *slot = _held(state, {handle});
                if (slot)
                {
                    _request_free(state, {handle}, slot);
                }
                unlock(state->mutex);
                set_error("git::%s: the room for its arguments was refused", who);
                if (refused)
                {
                    *refused = true;
                }
                return {};
            }
            process::process_t child = {};
            int32_t system_error = 0;
            bool start_refused = false;
            uint32_t input_bytes = contents.data ? maximum(contents.length, 1u) : 0;
            // Its repository's stops, held across the start of their own: the request holds them too, but a destroy
            // may let the request go while its command starts here.
            lock(state->mutex);
            _request_slot_t *made = _held(state, {handle});
            _stops_t *stops = made ? _stops_hold(made->stops) : nullptr;
            unlock(state->mutex);
            bool started = made && _start(state, stops, root, arguments, count, command, input_bytes, &child, &system_error, &start_refused, environment_entry);
            lock(state->mutex);
            _stops_release(state, stops);
            unlock(state->mutex);
            free(state->allocator, root, strlen(root) + 1);
            if (started && contents.data)
            {
                // Written by the process thread as git reads it, the whole of it held: the input's bound is its length.
                bool write_refused = false;
                if (contents.length && !process::write(state->processes, child, contents, &write_refused))
                {
                    process::release(state->processes, child);
                    started = false;
                    system_error = EPIPE;
                    start_refused = write_refused; // the bytes' room refused: no pipe that broke
                }
                else
                {
                    process::close_input(state->processes, child);
                }
            }
            lock(state->mutex);
            _request_slot_t *slot = _held(state, {handle});
            if (slot && started)
            {
                slot->child = child;
            }
            else if (slot)
            {
                _request_free(state, {handle}, slot);
            }
            unlock(state->mutex);
            if (!started && start_refused)
            {
                set_error("git::%s: the room for its arguments was refused", who);
                if (refused)
                {
                    *refused = true;
                }
                return {};
            }
            if (!started)
            {
                set_error("git::%s: git could not be started: %s", who, strerror(system_error));
                return {};
            }
            return {handle};
        }

        // status's `--untracked-files` for each choice; a value outside the enum is no choice of the app's, and reads as
        // all, today's.
        static const char *_untracked_option(untracked_t untracked)
        {
            switch (untracked)
            {
            case untracked_t::all:
                return "--untracked-files=all";
            case untracked_t::normal:
                return "--untracked-files=normal";
            case untracked_t::none:
                return "--untracked-files=no";
            }
            return "--untracked-files=all";
        }

        request_t status(context_t context, repository_t repository, string_t path, untracked_t untracked, bool *refused)
        {
            _refused_none(refused);
            git_context_t *state = _context(context);
            if (!state)
            {
                set_error("git::status: no such context");
                return {};
            }
            if (path.length && memchr(path.data, 0, path.length))
            {
                set_error("git::status: a path with a zero byte in it, which no argument can carry");
                return {};
            }
            lock(state->mutex);
            _repository_slot_t *found = pool_get(&state->repositories, repository.handle);
            handle_t handle = {};
            _request_slot_t *slot = found ? _request_make(state, repository, found, _request_kind_t::status, COMMAND_OUTPUT_BYTES, &handle) : nullptr;
            char *root = slot ? string_duplicate(state->allocator, found->root) : nullptr;
            if (slot)
            {
                slot->name_length = _name_length(found);
                slot->git_directory = string_duplicate(state->allocator, found->git_directory); // the operation in progress is read there
            }
            bool held_directory = !slot || slot->git_directory;
            unlock(state->mutex);
            if (!slot)
            {
                set_error("git::status: %s", !found ? "no such repository" : "too many requests (MAXIMUM_REQUESTS)");
                return {};
            }
            // Read-only: no optional lock, so the index is never written behind the person's own git. --show-stash and
            // --untracked-files say what status.showStash and status.showUntrackedFiles would otherwise decide.
            // Porcelain v2 reads neither status.aheadBehind nor core.quotePath under -z (both shown by hand, git
            // 2.50.1), so no flag stands for those. A path is literal, after `--`, and whole: one argument.
            char *path_argument = path.length ? (char *)_copied(state->allocator, path).data : nullptr;
            const char *arguments[] = {"--literal-pathspecs", "--no-optional-locks", "status", "--porcelain=v2", "-z", "--branch", "--show-stash", _untracked_option(untracked), "--", path_argument};
            uint32_t count = path.length ? PYCO_COUNT_OF(arguments) : PYCO_COUNT_OF(arguments) - 2;
            request_t asked = _started(state, handle, root, (!path.length || path_argument) && held_directory, refused, arguments, count, "status");
            if (path_argument)
            {
                free(state->allocator, path_argument, (size_t)path.length + 1);
            }
            return asked;
        }

        request_t blob(context_t context, repository_t repository, string_t object_name, string_t path, bool *refused)
        {
            _refused_none(refused);
            git_context_t *state = _context(context);
            if (!state)
            {
                set_error("git::blob: no such context");
                return {};
            }
            if (path.length && memchr(path.data, 0, path.length))
            {
                set_error("git::blob: a path with a zero byte in it, which no argument can carry");
                return {};
            }
            lock(state->mutex);
            _repository_slot_t *found = pool_get(&state->repositories, repository.handle);
            if (!found || !_object_name_valid(object_name, _name_length(found)))
            {
                uint32_t name_length = found ? _name_length(found) : 0;
                unlock(state->mutex);
                if (!found)
                {
                    set_error("git::blob: no such repository");
                }
                else
                {
                    set_error("git::blob: \"%.*s\" is not an object name of this repository: %u hexadecimal digits", (int)minimum(object_name.length, 80u), object_name.data ? object_name.data : "", name_length);
                }
                return {};
            }
            handle_t handle = {};
            if (!path.length)
            {
                // As stored: asked of the repository's cat-file.
                char words[256];
                char name[65];
                memcpy(name, object_name.data, object_name.length);
                name[object_name.length] = 0;
                _request_slot_t *slot = _request_make(state, repository, found, _request_kind_t::blob, 0, &handle);
                bool ask_refused = false;
                bool asked = slot && _batch_ask(state, found, {handle}, name, words, sizeof(words), &ask_refused);
                if (slot && asked)
                {
                    slot->repository = repository;
                }
                else if (slot)
                {
                    _request_free(state, {handle}, slot);
                }
                unlock(state->mutex);
                if (!asked)
                {
                    set_error("git::blob: %s", slot ? words : "too many requests (MAXIMUM_REQUESTS)");
                    if (refused)
                    {
                        *refused = ask_refused;
                    }
                    return {};
                }
                return {handle};
            }
            // As checkout would write it at `path`: a one-shot, its output the answer, bounded by blob_bytes.
            _request_slot_t *slot = _request_make(state, repository, found, _request_kind_t::checkout, state->blob_bytes, &handle);
            char *root = slot ? string_duplicate(state->allocator, found->root) : nullptr;
            if (slot)
            {
                slot->name = _copied(state->allocator, object_name);
            }
            unlock(state->mutex);
            if (!slot)
            {
                set_error("git::blob: too many requests (MAXIMUM_REQUESTS)");
                return {};
            }
            static const char prefix[] = "--path=";
            size_t option_bytes = sizeof(prefix) + path.length;
            char *option = allocate_array<char>(state->allocator, option_bytes);
            if (option)
            {
                memcpy(option, prefix, sizeof(prefix) - 1);
                memcpy(option + sizeof(prefix) - 1, path.data, path.length);
                option[option_bytes - 1] = 0;
            }
            char name[65];
            memcpy(name, object_name.data, object_name.length);
            name[object_name.length] = 0;
            // Read-only. --path is one argument, so a path of any bytes reaches git whole; the name was checked above,
            // so it cannot be read as an option.
            const char *arguments[] = {"--no-optional-locks", "cat-file", "--filters", option, name};
            request_t asked = _started(state, handle, root, option && slot->name.data, refused, arguments, PYCO_COUNT_OF(arguments), "blob");
            free(state->allocator, option, option_bytes);
            return asked;
        }

        // An entry asked: of `revision`'s tree, or of the index for an empty one - which only index_entry asks.
        static request_t _entry(context_t context, repository_t repository, string_t revision, string_t path, const char *who, bool *refused)
        {
            _refused_none(refused);
            git_context_t *state = _context(context);
            const char *reason = !state                                                         ? "no such context"
                                 : !path.length                                                 ? "no path"
                                 : memchr(path.data, 0, path.length)                            ? "a path with a zero byte in it, which no argument can carry"
                                 : revision.length && memchr(revision.data, 0, revision.length) ? "a revision with a zero byte in it, which no argument can carry"
                                                                                                : nullptr;
            if (reason)
            {
                set_error("git::%s: %s", who, reason);
                return {};
            }
            lock(state->mutex);
            _repository_slot_t *found = pool_get(&state->repositories, repository.handle);
            handle_t handle = {};
            _request_slot_t *slot = found ? _request_make(state, repository, found, _request_kind_t::entry, COMMAND_OUTPUT_BYTES, &handle) : nullptr;
            char *root = slot ? string_duplicate(state->allocator, found->root) : nullptr;
            const char *path_argument = nullptr;
            if (slot)
            {
                slot->name_length = _name_length(found);
                slot->name = _copied(state->allocator, path);
                slot->index = revision.length == 0;
                slot->at_head = string_equals(revision, string("HEAD")); // exactly HEAD: a name it does not have fails as ever
                slot->root = root ? _copied(state->allocator, string(root)) : string_t{};
                path_argument = slot->name.data; // the slot's, alive until the request is let go - which only this call can do before it returns
            }
            unlock(state->mutex);
            if (!slot)
            {
                set_error("git::%s: %s", who, !found ? "no such repository" : "too many requests (MAXIMUM_REQUESTS)");
                return {};
            }
            // Read-only, and every path literal: a pathspec's wildcards would match other paths (`d/a*b` matches
            // `d/axb`). A revision after --end-of-options is never read as an option, whatever it starts with.
            bool held = slot->name.data && slot->root.data;
            if (revision.length == 0)
            {
                const char *arguments[] = {"--literal-pathspecs", "--no-optional-locks", "ls-files", "-s", "-z", "--", path_argument};
                return _started(state, handle, root, held, refused, arguments, PYCO_COUNT_OF(arguments), who);
            }
            string_t named = _copied(state->allocator, revision);
            const char *arguments[] = {"--literal-pathspecs", "--no-optional-locks", "ls-tree", "-z", "--full-tree", "--end-of-options", named.data, "--", path_argument};
            request_t asked = _started(state, handle, root, held && named.data, refused, arguments, PYCO_COUNT_OF(arguments), who);
            _copied_free(state->allocator, &named);
            return asked;
        }

        request_t entry(context_t context, repository_t repository, string_t revision, string_t path, bool *refused)
        {
            _refused_none(refused);
            if (!revision.length)
            {
                // **No revision is no index**: a status's commit is empty before the first commit, and an empty
                // revision meaning the index answered that silently with the index's entry. The index is index_entry's.
                set_error("git::entry: no revision - the index's entry is index_entry's");
                return {};
            }
            return _entry(context, repository, revision, path, "entry", refused);
        }

        request_t index_entry(context_t context, repository_t repository, string_t path, bool *refused) { return _entry(context, repository, {}, path, "index_entry", refused); }

        request_t changes(context_t context, repository_t repository, string_t from, string_t to, string_t path, bool *refused)
        {
            _refused_none(refused);
            git_context_t *state = _context(context);
            const char *reason = !state                                             ? "no such context"
                                 : !from.length                                     ? "no revision to compare from"
                                 : memchr(from.data, 0, from.length)                ? "a revision with a zero byte in it, which no argument can carry"
                                 : to.length && memchr(to.data, 0, to.length)       ? "a revision with a zero byte in it, which no argument can carry"
                                 : path.length && memchr(path.data, 0, path.length) ? "a path with a zero byte in it, which no argument can carry"
                                                                                    : nullptr;
            if (reason)
            {
                set_error("git::changes: %s", reason);
                return {};
            }
            lock(state->mutex);
            _repository_slot_t *found = pool_get(&state->repositories, repository.handle);
            handle_t handle = {};
            _request_slot_t *slot = found ? _request_make(state, repository, found, _request_kind_t::changes, COMMAND_OUTPUT_BYTES, &handle) : nullptr;
            char *root = slot ? string_duplicate(state->allocator, found->root) : nullptr;
            if (slot)
            {
                slot->name_length = _name_length(found);
                // from HEAD: what an unborn HEAD's follow-up runs again from the empty tree
                slot->at_head = string_equals(from, string("HEAD"));
                if (slot->at_head)
                {
                    slot->root = root ? _copied(state->allocator, string(root)) : string_t{};
                    slot->to = _copied(state->allocator, to);
                    slot->name = _copied(state->allocator, path);
                    slot->empty_tree = _empty_tree(found);
                }
            }
            unlock(state->mutex);
            if (!slot)
            {
                set_error("git::changes: %s", !found ? "no such repository" : "too many requests (MAXIMUM_REQUESTS)");
                return {};
            }
            char limit[24];
            snprintf(limit, sizeof(limit), "-l%u", RENAME_LIMIT);
            string_t named[3] = {_copied(state->allocator, from), _copied(state->allocator, to), _copied(state->allocator, path)};
            bool held = named[0].data && named[1].data && named[2].data && (!slot->at_head || (slot->root.data && slot->to.data && slot->name.data));
            const char *arguments[16] = {};
            uint32_t count = _changes_arguments(named[0].data, named[1], named[2], limit, arguments);
            request_t asked = _started(state, handle, root, held, refused, arguments, count, "changes");
            for (uint32_t index = 0; index < PYCO_COUNT_OF(named); index++)
            {
                _copied_free(state->allocator, &named[index]);
            }
            return asked;
        }

        request_t blame(context_t context, repository_t repository, string_t path, string_t revision, string_t contents, uint32_t flags, uint32_t first_line, uint32_t line_count, bool *refused)
        {
            _refused_none(refused);
            git_context_t *state = _context(context);
            const char *reason = !state                                                               ? "no such context"
                                 : !path.length                                                       ? "no path"
                                 : memchr(path.data, 0, path.length)                                  ? "a path with a zero byte in it, which no argument can carry"
                                 : !line_count && first_line                                          ? "a first line with no count: a count of 0 is the whole file"
                                 : (uint64_t)first_line + (uint64_t)line_count > (uint64_t)UINT32_MAX ? "a range of lines past UINT32_MAX"
                                                                                                      : nullptr;
            if (reason)
            {
                set_error("git::blame: %s", reason);
                return {};
            }
            lock(state->mutex);
            _repository_slot_t *found = pool_get(&state->repositories, repository.handle);
            uint32_t name_length = found ? _name_length(found) : 0;
            // A revision is an object name, or HEAD for none: blame reads everything after --end-of-options as a
            // revision, the path among them, so a revision is never free text - and with neither, blame reads the disk.
            bool named = found && (!revision.length || _object_name_valid(revision, name_length));
            handle_t handle = {};
            _request_slot_t *slot = named ? _request_make(state, repository, found, _request_kind_t::blame, COMMAND_OUTPUT_BYTES, &handle) : nullptr;
            char *root = slot ? string_duplicate(state->allocator, found->root) : nullptr;
            if (slot)
            {
                _blame_reader_init(&slot->blame, state->allocator, name_length);
                slot->at_head = !revision.length; // HEAD's: an unborn HEAD is followed up
                slot->root = slot->at_head && root ? _copied(state->allocator, string(root)) : string_t{};
            }
            unlock(state->mutex);
            if (!slot)
            {
                if (!found)
                {
                    set_error("git::blame: no such repository");
                }
                else if (!named)
                {
                    set_error("git::blame: \"%.*s\" is not an object name of this repository: %u hexadecimal digits", (int)minimum(revision.length, 80u), revision.data, name_length);
                }
                else
                {
                    set_error("git::blame: too many requests (MAXIMUM_REQUESTS)");
                }
                return {};
            }
            string_t names[2] = {_copied(state->allocator, revision.length ? revision : string("HEAD")), _copied(state->allocator, path)};
            // **No textconv program, no ignored-revisions file**: `diff.<driver>.textconv` is a program the
            // repository's config names, and `blame.ignoreRevsFile` a file it names anywhere - a device or a FIFO
            // would hold or grow the blame. A blame of the file's own bytes, every revision.
            const char *arguments[16] = {"--no-optional-locks", "blame", "--incremental", "--no-textconv", "--no-ignore-revs-file"};
            uint32_t count = 5;
            char range[32]; // `<first + 1>,+<count>`: two numbers formatted here, never a person's text
            if (line_count)
            {
                snprintf(range, sizeof(range), "%u,+%u", first_line + 1, line_count);
                arguments[count++] = "-L";
                arguments[count++] = range;
            }
            if (flags & BLAME_MOVES)
            {
                arguments[count++] = "-M";
            }
            if (flags & BLAME_COPIES)
            {
                arguments[count++] = "-C";
                arguments[count++] = "-C";
            }
            if (contents.data)
            {
                arguments[count++] = "--contents";
                arguments[count++] = "-";
            }
            arguments[count++] = names[0].data;
            arguments[count++] = "--";
            arguments[count++] = names[1].data;
            bool held = names[0].data && names[1].data && (!slot->at_head || slot->root.data);
            request_t asked = _started(state, handle, root, held, refused, arguments, count, "blame", contents, _command_t::stream); // silence its limit, not time
            for (uint32_t index = 0; index < PYCO_COUNT_OF(names); index++)
            {
                _copied_free(state->allocator, &names[index]);
            }
            return asked;
        }

        // ---- log, refs, worktrees ----

        // Under the lock: a request of `kind` on a repository held, its root copied for the command (null where its
        // room was refused: `_started` refuses it), or null with the reason in `reason`.
        static _request_slot_t *_repository_request(git_context_t *state, repository_t repository, _request_kind_t kind, uint32_t output_bound, handle_t *handle, char **root, const char **reason)
        {
            _repository_slot_t *found = pool_get(&state->repositories, repository.handle);
            _request_slot_t *slot = found ? _request_make(state, repository, found, kind, output_bound, handle) : nullptr;
            *root = slot ? string_duplicate(state->allocator, found->root) : nullptr;
            if (slot)
            {
                slot->name_length = _name_length(found);
            }
            *reason = !found ? "no such repository" : !slot ? "too many requests (MAXIMUM_REQUESTS)"
                                                            : nullptr;
            return slot;
        }

        static bool _carries(string_t text) { return !text.length || !memchr(text.data, 0, text.length); } // no zero byte: an argument can carry it

        // Line counts' one shape: the request made on the repository, its arguments started. `who` names it.
        static request_t _line_counts_started(context_t context, repository_t repository, const char *const *arguments, uint32_t count, bool held, bool *refused, const char *who)
        {
            git_context_t *state = _context(context);
            lock(state->mutex);
            handle_t handle = {};
            char *root = nullptr;
            const char *reason = nullptr;
            _request_slot_t *slot = _repository_request(state, repository, _request_kind_t::line_counts, COMMAND_OUTPUT_BYTES, &handle, &root, &reason);
            unlock(state->mutex);
            if (!slot)
            {
                set_error("git::%s: %s", who, reason);
                return {};
            }
            return _started(state, handle, root, held, refused, arguments, count, who);
        }

        request_t line_counts(context_t context, repository_t repository, side_t side, string_t path, bool *refused)
        {
            _refused_none(refused);
            git_context_t *state = _context(context);
            const char *reason = !state                                             ? "no such context"
                                 : (uint32_t)side > (uint32_t)side_t::staged        ? "a side that is no enumerator"
                                 : path.length && memchr(path.data, 0, path.length) ? "a path with a zero byte in it, which no argument can carry"
                                                                                    : nullptr;
            if (reason)
            {
                set_error("git::line_counts: %s", reason);
                return {};
            }
            // Every form that would change the counts named by a flag: the person's diff.* config never decides them, and no
            // program the repository names runs. Read-only: no optional lock.
            char limit[24];
            snprintf(limit, sizeof(limit), "-l%u", RENAME_LIMIT);
            string_t named = _copied(state->allocator, path);
            const char *arguments[20] = {"--literal-pathspecs", "--no-optional-locks", "diff"};
            uint32_t count = 3;
            if (side == side_t::staged)
            {
                arguments[count++] = "--cached";
            }
            const char *forms[] = {"--numstat", "-z", "-M", limit, "--no-color", "--no-ext-diff", "--no-textconv", "--submodule=short", "--no-relative", "--"};
            for (uint32_t form = 0; form < PYCO_COUNT_OF(forms); form++)
            {
                arguments[count++] = forms[form];
            }
            if (path.length)
            {
                arguments[count++] = named.data;
            }
            request_t asked = _line_counts_started(context, repository, arguments, count, named.data != nullptr, refused, "line_counts");
            _copied_free(state->allocator, &named);
            return asked;
        }

        request_t line_counts_between(context_t context, repository_t repository, string_t from, string_t to, string_t path, bool *refused)
        {
            _refused_none(refused);
            git_context_t *state = _context(context);
            // the history's rule (commit_changes, hunks_between): object names at the repository's length, an empty `from`
            // the empty tree in its object format
            uint32_t name_length = 0;
            const char *empty = nullptr;
            if (state)
            {
                lock(state->mutex);
                _repository_slot_t *found = pool_get(&state->repositories, repository.handle);
                name_length = found ? _name_length(found) : 0;
                empty = found ? _empty_tree(found) : nullptr;
                unlock(state->mutex);
            }
            const char *reason = !state                                                  ? "no such context"
                                 : !empty                                                ? "no such repository"
                                 : !_object_name_valid(to, name_length)                  ? "a revision that is not an object name of the repository's"
                                 : from.length && !_object_name_valid(from, name_length) ? "a revision that is not an object name of the repository's"
                                 : path.length && memchr(path.data, 0, path.length)      ? "a path with a zero byte in it, which no argument can carry"
                                                                                         : nullptr;
            if (reason)
            {
                set_error("git::line_counts_between: %s", reason);
                return {};
            }
            char limit[24];
            snprintf(limit, sizeof(limit), "-l%u", RENAME_LIMIT);
            string_t named[3] = {_copied(state->allocator, from), _copied(state->allocator, to), _copied(state->allocator, path)};
            const char *arguments[20] = {"--literal-pathspecs", "--no-optional-locks", "diff-tree", "-r", "--numstat", "-z", "-M", limit, "--no-ext-diff", "--no-textconv", "--end-of-options", from.length ? named[0].data : empty, named[1].data};
            uint32_t count = 13;
            if (path.length)
            {
                arguments[count++] = "--";
                arguments[count++] = named[2].data;
            }
            request_t asked = _line_counts_started(context, repository, arguments, count, named[0].data && named[1].data && named[2].data, refused, "line_counts_between");
            for (uint32_t index = 0; index < PYCO_COUNT_OF(named); index++)
            {
                _copied_free(state->allocator, &named[index]);
            }
            return asked;
        }

        // log's format: ten fields a commit, each ended by a NUL - the last by -z's - or nine without the body. A date is
        // the time as the commit stores it (%at: empty where git cannot read one, its digits whole past int64) and git's
        // raw date with its zone (%ad under --date=raw), a space between: `_date` reads the two.
        static const char _LOG_FORMAT[] = "--format=%H%x00%P%x00%aN%x00%aE%x00%at %ad%x00%cN%x00%cE%x00%ct %cd%x00%s%x00%b";
        static const char _LOG_FORMAT_SUBJECTS[] = "--format=%H%x00%P%x00%aN%x00%aE%x00%at %ad%x00%cN%x00%cE%x00%ct %cd%x00%s";

        request_t log_from(context_t context, repository_t repository, const string_t *revisions, uint32_t revision_count, string_t path, uint32_t skip, uint32_t count, uint32_t flags, bool *refused)
        {
            _refused_none(refused);
            git_context_t *state = _context(context);
            const char *reason = !state                                   ? "no such context"
                                 : !revision_count || !revisions          ? "no revision"
                                 : revision_count > LOG_REVISIONS_MAXIMUM ? "more revisions than LOG_REVISIONS_MAXIMUM"
                                 : (flags & LOG_ALL_REFS)                 ? "LOG_ALL_REFS is every ref: log_from walks the revisions given"
                                 : (flags & LOG_FOLLOW)                   ? "LOG_FOLLOW follows one file from one revision: log's"
                                 : !_carries(path)                        ? "a path with a zero byte in it, which no argument can carry"
                                                                          : nullptr;
            if (reason)
            {
                set_error("git::log_from: %s", reason);
                return {};
            }
            lock(state->mutex);
            handle_t handle = {};
            char *root = nullptr;
            _request_slot_t *slot = _repository_request(state, repository, _request_kind_t::log, COMMAND_OUTPUT_BYTES, &handle, &root, &reason);
            uint32_t name_length = slot ? slot->name_length : 0;
            for (uint32_t index = 0; slot && index < revision_count; index++)
            {
                if (!_object_name_valid(revisions[index], name_length))
                {
                    reason = "a revision that is no object name of this repository";
                    _request_free(state, {handle}, slot);
                    if (root)
                    {
                        free(state->allocator, root, strlen(root) + 1);
                    }
                    slot = nullptr;
                }
            }
            if (slot)
            {
                _log_reader_init(&slot->log, state->allocator, slot->name_length, !(flags & LOG_SUBJECTS)); // never HEAD's: no unborn follow-up
            }
            unlock(state->mutex);
            if (!slot)
            {
                set_error("git::log_from: %s", reason);
                return {};
            }
            // The revisions as git's input, a line each - names checked above, so nothing in them is an option or a range.
            size_t input_bytes = (size_t)revision_count * ((size_t)name_length + 1);
            char *input = (char *)allocate(state->allocator, input_bytes, 1);
            if (input)
            {
                for (uint32_t index = 0; index < revision_count; index++)
                {
                    memcpy(input + (size_t)index * (name_length + 1), revisions[index].data, name_length);
                    input[(size_t)index * (name_length + 1) + name_length] = '\n';
                }
            }
            const char *format = (flags & LOG_SUBJECTS) ? _LOG_FORMAT_SUBJECTS : _LOG_FORMAT;
            char skipping[32];
            char counting[32];
            snprintf(skipping, sizeof(skipping), "--skip=%u", skip);
            snprintf(counting, sizeof(counting), "--max-count=%u", count);
            string_t named = _copied(state->allocator, path);
            const char *arguments[20] = {"--literal-pathspecs", "--no-optional-locks", "log", "-z", "--no-show-signature", "--encoding=UTF-8", "--date=raw", format}; // --date over log.date
            uint32_t argument_count = 8;
            if (flags & LOG_TOPOLOGICAL)
            {
                arguments[argument_count++] = "--topo-order";
            }
            if (skip)
            {
                arguments[argument_count++] = skipping;
            }
            if (count)
            {
                arguments[argument_count++] = counting;
            }
            arguments[argument_count++] = "--no-follow";
            if (path.length)
            {
                arguments[argument_count++] = "--parents"; // a path's history with its parents rewritten to its own commits: what a graph joins
            }
            arguments[argument_count++] = "--stdin";
            arguments[argument_count++] = "--";
            if (path.length)
            {
                arguments[argument_count++] = named.data;
            }
            bool held = input && named.data;
            request_t asked = _started(state, handle, root, held, refused, arguments, argument_count, "log_from", {input, (uint32_t)input_bytes}, _command_t::stream);
            if (input)
            {
                free(state->allocator, input, input_bytes);
            }
            _copied_free(state->allocator, &named);
            return asked;
        }

        request_t log(context_t context, repository_t repository, string_t revision, string_t path, uint32_t skip, uint32_t count, uint32_t flags, bool *refused)
        {
            _refused_none(refused);
            git_context_t *state = _context(context);
            const char *reason = !state                                      ? "no such context"
                                 : (flags & LOG_FOLLOW) && !path.length      ? "LOG_FOLLOW follows one file: give its path"
                                 : (flags & LOG_FOLLOW) && skip              ? "a followed history is asked whole: git's --follow with --skip answers nothing"
                                 : !_carries(path)                           ? "a path with a zero byte in it, which no argument can carry"
                                 : (flags & LOG_ALL_REFS) && revision.length ? "LOG_ALL_REFS is every ref: give no revision"
                                                                             : nullptr;
            if (reason)
            {
                set_error("git::log: %s", reason);
                return {};
            }
            lock(state->mutex);
            handle_t handle = {};
            char *root = nullptr;
            _request_slot_t *slot = _repository_request(state, repository, _request_kind_t::log, COMMAND_OUTPUT_BYTES, &handle, &root, &reason);
            if (slot && revision.length && !_object_name_valid(revision, slot->name_length))
            {
                reason = "a revision that is no object name of this repository";
                _request_free(state, {handle}, slot);
                if (root)
                {
                    free(state->allocator, root, strlen(root) + 1);
                }
                slot = nullptr;
            }
            if (slot)
            {
                _log_reader_init(&slot->log, state->allocator, slot->name_length, !(flags & LOG_SUBJECTS));
                slot->at_head = !revision.length && !(flags & LOG_ALL_REFS); // HEAD's: an unborn HEAD is followed up
                slot->root = slot->at_head && root ? _copied(state->allocator, string(root)) : string_t{};
            }
            unlock(state->mutex);
            if (!slot)
            {
                set_error("git::log: %s", reason);
                return {};
            }
            // _LOG_FORMAT's fields, or _LOG_FORMAT_SUBJECTS'. Authors and committers through the work tree's .mailmap (a
            // mailmap.file is not read: the stops).
            const char *format = (flags & LOG_SUBJECTS) ? _LOG_FORMAT_SUBJECTS : _LOG_FORMAT;
            char skipping[32];
            char counting[32];
            snprintf(skipping, sizeof(skipping), "--skip=%u", skip);
            snprintf(counting, sizeof(counting), "--max-count=%u", count);
            string_t names[2] = {_copied(state->allocator, revision.length ? revision : string("HEAD")), _copied(state->allocator, path)};
            const char *arguments[20] = {"--literal-pathspecs", "--no-optional-locks", "log", "-z", "--no-show-signature", "--encoding=UTF-8", "--date=raw", format}; // --date over log.date
            uint32_t argument_count = 8;
            if (flags & LOG_TOPOLOGICAL)
            {
                arguments[argument_count++] = "--topo-order";
            }
            if (skip)
            {
                arguments[argument_count++] = skipping;
            }
            if (count)
            {
                arguments[argument_count++] = counting;
            }
            arguments[argument_count++] = (flags & LOG_FOLLOW) ? "--follow" : "--no-follow"; // never log.follow's: a directory's history is no file's
            if (path.length && !(flags & LOG_FOLLOW))
            {
                // A path's history with its parents rewritten to its own commits (git's history simplification, as `log
                // --graph -- path`): %P alone names the real parents, which the page never shows, and a graph's lanes would
                // wait for them. Under --format it adds no output (shown on 2.50.1). Never with --follow, where git
                // simplifies nothing and the parents stay the real ones whatever is asked (shown): no flag that does nothing.
                arguments[argument_count++] = "--parents";
            }
            arguments[argument_count++] = (flags & LOG_ALL_REFS) ? "--all" : names[0].data;
            arguments[argument_count++] = "--";
            if (path.length)
            {
                arguments[argument_count++] = names[1].data;
            }
            bool held = names[0].data && names[1].data && (!slot->at_head || slot->root.data);
            request_t asked = _started(state, handle, root, held, refused, arguments, argument_count, "log", {}, _command_t::stream); // silence its limit, not time
            for (uint32_t index = 0; index < PYCO_COUNT_OF(names); index++)
            {
                _copied_free(state->allocator, &names[index]);
            }
            return asked;
        }

        request_t refs(context_t context, repository_t repository, uint32_t flags, bool *refused)
        {
            _refused_none(refused);
            git_context_t *state = _context(context);
            if (!state)
            {
                set_error("git::refs: no such context");
                return {};
            }
            lock(state->mutex);
            handle_t handle = {};
            char *root = nullptr;
            const char *reason = nullptr;
            _request_slot_t *slot = _repository_request(state, repository, _request_kind_t::refs, COMMAND_OUTPUT_BYTES, &handle, &root, &reason);
            if (slot)
            {
                slot->tracking = (flags & REFS_TRACK) != 0;
            }
            unlock(state->mutex);
            if (!slot)
            {
                set_error("git::refs: %s", reason);
                return {};
            }
            // Nine fields a line. The track only when asked: a walk a branch.
            const char *format = (flags & REFS_TRACK) ? "--format=%(refname)%00%(objecttype)%00%(objectname)%00%(*objectname)%00%(symref)%00%(HEAD)%00%(upstream)%00%(upstream:track,nobracket)%00%(subject)"
                                                      : "--format=%(refname)%00%(objecttype)%00%(objectname)%00%(*objectname)%00%(symref)%00%(HEAD)%00%(upstream)%00%00%(subject)";
            const char *arguments[] = {"--no-optional-locks", "for-each-ref", format, "refs/heads", "refs/remotes", "refs/tags"};
            return _started(state, handle, root, true, refused, arguments, PYCO_COUNT_OF(arguments), "refs");
        }

        request_t worktrees(context_t context, repository_t repository, bool *refused)
        {
            _refused_none(refused);
            git_context_t *state = _context(context);
            if (!state)
            {
                set_error("git::worktrees: no such context");
                return {};
            }
            lock(state->mutex);
            handle_t handle = {};
            char *root = nullptr;
            const char *reason = nullptr;
            _request_slot_t *slot = _repository_request(state, repository, _request_kind_t::worktrees, COMMAND_OUTPUT_BYTES, &handle, &root, &reason);
            unlock(state->mutex);
            if (!slot)
            {
                set_error("git::worktrees: %s", reason);
                return {};
            }
            const char *arguments[] = {"--no-optional-locks", "worktree", "list", "--porcelain", "-z"};
            return _started(state, handle, root, true, refused, arguments, PYCO_COUNT_OF(arguments), "worktrees");
        }

        request_t worktree_add(context_t context, repository_t repository, string_t path, string_t branch, string_t new_branch, string_t commit, uint32_t flags, bool *refused)
        {
            _refused_none(refused);
            git_context_t *state = _context(context);
            uint32_t forms = (branch.length ? 1u : 0u) + (new_branch.length ? 1u : 0u) + ((flags & WORKTREE_DETACH) ? 1u : 0u);
            const char *reason = !state                                                          ? "no such context"
                                 : !path.length                                                  ? "no path"
                                 : forms != 1                                                    ? "one of an existing branch, a new branch, or WORKTREE_DETACH"
                                 : branch.length && commit.length                                ? "an existing branch is checked out where it is: give no commit"
                                 : !_carries(path) || !_carries(branch) || !_carries(new_branch) ? "a zero byte in an argument, which none can carry"
                                                                                                 : nullptr;
            if (reason)
            {
                set_error("git::worktree_add: %s", reason);
                return {};
            }
            lock(state->mutex);
            handle_t handle = {};
            char *root = nullptr;
            _request_slot_t *slot = _repository_request(state, repository, _request_kind_t::write, COMMAND_OUTPUT_BYTES, &handle, &root, &reason);
            if (slot && commit.length && !_object_name_valid(commit, slot->name_length))
            {
                reason = "a commit that is no object name of this repository";
                _request_free(state, {handle}, slot);
                if (root)
                {
                    free(state->allocator, root, strlen(root) + 1);
                }
                slot = nullptr;
            }
            if (slot)
            {
                slot->whole = true; // a worktree added half-way would be a half worktree: never killed
                slot->name = _copied(state->allocator, path);
                slot->branch = _copied(state->allocator, branch.length ? branch : new_branch);
                slot->root = root ? _copied(state->allocator, string(root)) : string_t{};
                slot->checking = branch.length > 0;
            }
            unlock(state->mutex);
            if (!slot)
            {
                set_error("git::worktree_add: %s", reason);
                return {};
            }
            string_t at = _copied(state->allocator, commit.length ? commit : string("HEAD"));
            bool held = slot->name.data && slot->branch.data && slot->root.data && at.data;
            char checked[512];
            request_t asked = {};
            if (branch.length)
            {
                // The branch must be there: git would otherwise make one from a remote's of that name. The add follows.
                snprintf(checked, sizeof(checked), "refs/heads/%.*s", (int)minimum(branch.length, 480u), branch.data);
                const char *arguments[] = {"rev-parse", "--verify", "--quiet", "--end-of-options", checked};
                asked = _started(state, handle, root, held, refused, arguments, PYCO_COUNT_OF(arguments), "worktree_add");
            }
            else if (new_branch.length)
            {
                const char *arguments[] = {"worktree", "add", "-q", "-b", slot->branch.data, "--", slot->name.data, at.data};
                asked = _started(state, handle, root, held, refused, arguments, PYCO_COUNT_OF(arguments), "worktree_add", {}, _command_t::write);
            }
            else
            {
                const char *arguments[] = {"worktree", "add", "-q", "--detach", "--", slot->name.data, at.data};
                asked = _started(state, handle, root, held, refused, arguments, PYCO_COUNT_OF(arguments), "worktree_add", {}, _command_t::write);
            }
            _copied_free(state->allocator, &at);
            return asked;
        }

        request_t worktree_remove(context_t context, repository_t repository, string_t path, uint32_t flags, bool *refused)
        {
            _refused_none(refused);
            git_context_t *state = _context(context);
            const char *reason = !state ? "no such context" : !path.length  ? "no path"
                                                          : !_carries(path) ? "a path with a zero byte in it, which no argument can carry"
                                                                            : nullptr;
            if (reason)
            {
                set_error("git::worktree_remove: %s", reason);
                return {};
            }
            lock(state->mutex);
            handle_t handle = {};
            char *root = nullptr;
            _request_slot_t *slot = _repository_request(state, repository, _request_kind_t::write, COMMAND_OUTPUT_BYTES, &handle, &root, &reason);
            if (slot)
            {
                slot->whole = true; // a worktree removed half-way would be a half worktree: never killed
                slot->name = _copied(state->allocator, path);
            }
            unlock(state->mutex);
            if (!slot)
            {
                set_error("git::worktree_remove: %s", reason);
                return {};
            }
            // One --force on the person's word: modified or untracked files. A locked worktree stays refused.
            const char *arguments[6] = {"worktree", "remove"};
            uint32_t count = 2;
            if (flags & WORKTREE_FORCE)
            {
                arguments[count++] = "--force";
            }
            arguments[count++] = "--";
            arguments[count++] = slot->name.data;
            return _started(state, handle, root, slot->name.data != nullptr, refused, arguments, count, "worktree_remove", {}, _command_t::write);
        }

        // ---- the index: a file's hunks, and what is staged ----

        // A request of the index's writes made under the lock: refused for an untrusted handle - with its own clean
        // filter neutralised, `add` would store a git-crypt file's plaintext, and its hooks would be skipped unseen.
        // **Whole**, every one: each takes `index.lock` (or a ref's lock) and renames it into place, and a kill between
        // the two - release's SIGKILL to the group, which git cannot catch - would leave the lock, and every later git
        // command in the repository refused until a person removes it. Each is short, so the wait is cheap.
        static _request_slot_t *_index_write_request(git_context_t *state, repository_t repository, handle_t *handle, char **root, const char **reason)
        {
            _repository_slot_t *found = pool_get(&state->repositories, repository.handle);
            if (found && !(found->stops && found->stops->trusted))
            {
                *root = nullptr;
                *reason = "this repository is not trusted: git's writes wait for its trust";
                return nullptr;
            }
            _request_slot_t *slot = _repository_request(state, repository, _request_kind_t::write, COMMAND_OUTPUT_BYTES, handle, root, reason);
            if (slot)
            {
                slot->whole = true;
            }
            return slot;
        }

        // The paths, each ended by a zero, as --pathspec-file-nul reads them: allocated - `*bytes` long - or null when the
        // room is refused. -> false + the reason for no path, an empty one or one holding a zero byte.
        static bool _pathspec_input(git_context_t *state, const string_t *paths, uint32_t path_count, string_t *input, const char **reason)
        {
            *input = {};
            if (!path_count || !paths)
            {
                *reason = "no path";
                return false;
            }
            uint64_t bytes = 0;
            for (uint32_t path_index = 0; path_index < path_count; path_index++)
            {
                if (!paths[path_index].length)
                {
                    *reason = "an empty path";
                    return false;
                }
                if (!_carries(paths[path_index]))
                {
                    *reason = "a path with a zero byte in it, which no path can hold";
                    return false;
                }
                bytes += (uint64_t)paths[path_index].length + 1;
            }
            if (bytes >= UINT32_MAX)
            {
                *reason = "paths past what one input holds";
                return false;
            }
            char *text = (char *)allocate(state->allocator, (size_t)bytes, 1);
            if (text)
            {
                uint32_t at = 0;
                for (uint32_t path_index = 0; path_index < path_count; path_index++)
                {
                    memcpy(text + at, paths[path_index].data, paths[path_index].length);
                    at += paths[path_index].length;
                    text[at++] = 0;
                }
            }
            *input = {text, (uint32_t)bytes};
            return true;
        }

        // stage's and unstage's one shape: the paths on git's input.
        static request_t _paths_written(context_t context, repository_t repository, const string_t *paths, uint32_t path_count, bool *refused, const char *who, const char *const *arguments, uint32_t count)
        {
            _refused_none(refused);
            git_context_t *state = _context(context);
            const char *reason = "no such context";
            string_t input = {};
            if (!state || !_pathspec_input(state, paths, path_count, &input, &reason))
            {
                set_error("git::%s: %s", who, reason);
                return {};
            }
            lock(state->mutex);
            handle_t handle = {};
            char *root = nullptr;
            _request_slot_t *slot = _index_write_request(state, repository, &handle, &root, &reason);
            unlock(state->mutex);
            if (!slot)
            {
                if (input.data)
                {
                    free(state->allocator, (void *)input.data, input.length);
                }
                set_error("git::%s: %s", who, reason);
                return {};
            }
            request_t asked = _started(state, handle, root, input.data != nullptr, refused, arguments, count, who, input, _command_t::write);
            if (input.data)
            {
                free(state->allocator, (void *)input.data, input.length);
            }
            return asked;
        }

        request_t marker_sizes(context_t context, repository_t repository, const string_t *paths, uint32_t path_count, bool *refused)
        {
            _refused_none(refused);
            git_context_t *state = _context(context);
            const char *reason = "no such context";
            string_t input = {};
            if (!state || !_pathspec_input(state, paths, path_count, &input, &reason))
            {
                set_error("git::marker_sizes: %s", reason);
                return {};
            }
            if (!input.data)
            {
                set_error("git::marker_sizes: the room for its paths was refused");
                if (refused)
                {
                    *refused = true;
                }
                return {};
            }
            lock(state->mutex);
            handle_t handle = {};
            char *root = nullptr;
            _request_slot_t *slot = _repository_request(state, repository, _request_kind_t::marker_sizes, COMMAND_OUTPUT_BYTES, &handle, &root, &reason);
            if (slot)
            {
                // The paths asked, kept to check the answer's against: the input's zero after its last path is `name`'s.
                slot->name = {input.data, input.length - 1};
                slot->marker_count = path_count;
            }
            unlock(state->mutex);
            if (!slot)
            {
                free(state->allocator, (void *)input.data, input.length);
                set_error("git::marker_sizes: %s", reason);
                return {};
            }
            // A read: no optional lock. check-attr runs no program - it reads attribute files - so any handle may ask.
            const char *arguments[] = {"--no-optional-locks", "check-attr", "-z", "--stdin", "conflict-marker-size"};
            return _started(state, handle, root, true, refused, arguments, PYCO_COUNT_OF(arguments), "marker_sizes", input);
        }

        request_t stage(context_t context, repository_t repository, const string_t *paths, uint32_t path_count, bool *refused)
        {
            const char *arguments[] = {"--literal-pathspecs", "add", "--pathspec-from-file=-", "--pathspec-file-nul"};
            return _paths_written(context, repository, paths, path_count, refused, "stage", arguments, PYCO_COUNT_OF(arguments));
        }

        request_t unstage(context_t context, repository_t repository, const string_t *paths, uint32_t path_count, bool *refused)
        {
            const char *arguments[] = {"--literal-pathspecs", "reset", "-q", "--pathspec-from-file=-", "--pathspec-file-nul"};
            return _paths_written(context, repository, paths, path_count, refused, "unstage", arguments, PYCO_COUNT_OF(arguments));
        }

        request_t hunks(context_t context, repository_t repository, string_t path, side_t side, bool *refused)
        {
            _refused_none(refused);
            git_context_t *state = _context(context);
            const char *reason = !state ? "no such context" : !path.length  ? "no path"
                                                          : !_carries(path) ? "a path with a zero byte in it, which no argument can carry"
                                                                            : nullptr;
            if (reason)
            {
                set_error("git::hunks: %s", reason);
                return {};
            }
            lock(state->mutex);
            handle_t handle = {};
            char *root = nullptr;
            _request_slot_t *slot = _repository_request(state, repository, _request_kind_t::hunks, COMMAND_OUTPUT_BYTES, &handle, &root, &reason);
            if (slot)
            {
                slot->hunks.side = side;
            }
            unlock(state->mutex);
            if (!slot)
            {
                set_error("git::hunks: %s", reason);
                return {};
            }
            // `add -p`'s own diff, every setting that changes its form named by a flag: the person's diff.* config never
            // decides what is parsed or given back to apply. Read-only: no optional lock.
            char *path_argument = (char *)_copied(state->allocator, path).data;
            const char *arguments[24] = {"--literal-pathspecs", "--no-optional-locks", "diff"};
            uint32_t count = 3;
            if (side == side_t::staged)
            {
                arguments[count++] = "--cached";
            }
            const char *forms[] = {"-p", "--no-color", "--no-ext-diff", "--no-textconv", "-U3", "--inter-hunk-context=0", "--src-prefix=a/", "--dst-prefix=b/", "--no-renames", "--diff-algorithm=histogram", "--indent-heuristic", "--submodule=short", "--no-relative", "--"};
            for (uint32_t form = 0; form < PYCO_COUNT_OF(forms); form++)
            {
                arguments[count++] = forms[form];
            }
            arguments[count++] = path_argument;
            request_t asked = _started(state, handle, root, path_argument != nullptr, refused, arguments, count, "hunks");
            if (path_argument)
            {
                free(state->allocator, path_argument, (size_t)path.length + 1);
            }
            return asked;
        }

        // ---- a history's reads: a commit's files, a file's hunks between two revisions -----------------------------------

        void _history_bounds(context_t context, uint32_t commit_changes_maximum, uint32_t commit_changes_bytes, uint32_t hunks_between_bytes)
        {
            git_context_t *state = _context(context);
            if (state)
            {
                lock(state->mutex);
                state->case_commit_changes_maximum = commit_changes_maximum;
                state->case_commit_changes_bytes = commit_changes_bytes;
                state->case_hunks_between_bytes = hunks_between_bytes;
                unlock(state->mutex);
            }
        }

        // A history's request made: its revisions checked as the repository's object names, an empty `from` the empty tree
        // (`allow_empty_from`), each copied for argv. Under the lock. Null + `*reason` where it cannot be made.
        static _request_slot_t *_history_request(git_context_t *state, repository_t repository, _request_kind_t kind, uint32_t output_bound, string_t from, string_t to, handle_t *handle, char **root,
                                                 const char **from_name, const char **reason)
        {
            *from_name = nullptr;
            _repository_slot_t *found = pool_get(&state->repositories, repository.handle);
            uint32_t name_length = found ? _name_length(found) : 0;
            if (!found)
            {
                *reason = "no such repository";
                return nullptr;
            }
            if (!_object_name_valid(to, name_length) || (from.length && !_object_name_valid(from, name_length)))
            {
                *reason = "a revision that is not an object name of the repository's";
                return nullptr;
            }
            _request_slot_t *slot = _repository_request(state, repository, kind, output_bound, handle, root, reason);
            if (slot)
            {
                slot->readable_cut = true;
                *from_name = from.length ? nullptr : _empty_tree(found);
            }
            return slot;
        }

        request_t commit_changes(context_t context, repository_t repository, string_t commit, string_t parent, bool *refused)
        {
            _refused_none(refused);
            git_context_t *state = _context(context);
            if (!state)
            {
                set_error("git::commit_changes: no such context");
                return {};
            }
            lock(state->mutex);
            handle_t handle = {};
            char *root = nullptr;
            const char *empty = nullptr;
            const char *reason = nullptr;
            uint32_t bound = state->case_commit_changes_bytes ? state->case_commit_changes_bytes : COMMAND_OUTPUT_BYTES;
            _request_slot_t *slot = _history_request(state, repository, _request_kind_t::changes, bound, parent, commit, &handle, &root, &empty, &reason);
            if (slot)
            {
                slot->entries_maximum = state->case_commit_changes_maximum ? state->case_commit_changes_maximum : COMMIT_CHANGES_MAXIMUM;
            }
            unlock(state->mutex);
            if (!slot)
            {
                set_error("git::commit_changes: %s", reason);
                return {};
            }
            char limit[24];
            snprintf(limit, sizeof(limit), "-l%u", RENAME_LIMIT);
            string_t named[2] = {_copied(state->allocator, parent), _copied(state->allocator, commit)};
            const char *arguments[16] = {};
            uint32_t count = _changes_arguments(empty ? empty : named[0].data, named[1], {}, limit, arguments);
            request_t asked = _started(state, handle, root, named[0].data && named[1].data, refused, arguments, count, "commit_changes");
            for (uint32_t index = 0; index < PYCO_COUNT_OF(named); index++)
            {
                _copied_free(state->allocator, &named[index]);
            }
            return asked;
        }

        request_t hunks_between(context_t context, repository_t repository, string_t from, string_t to, string_t path, string_t original_path, bool *refused)
        {
            _refused_none(refused);
            git_context_t *state = _context(context);
            const char *reason = !state                     ? "no such context"
                                 : !path.length             ? "no path"
                                 : !_carries(path)          ? "a path with a zero byte in it, which no argument can carry"
                                 : !_carries(original_path) ? "a path with a zero byte in it, which no argument can carry"
                                                            : nullptr;
            if (reason)
            {
                set_error("git::hunks_between: %s", reason);
                return {};
            }
            lock(state->mutex);
            handle_t handle = {};
            char *root = nullptr;
            const char *empty = nullptr;
            uint32_t bound = state->case_hunks_between_bytes ? state->case_hunks_between_bytes : HUNKS_BETWEEN_BYTES;
            _request_slot_t *slot = _history_request(state, repository, _request_kind_t::hunks, bound, from, to, &handle, &root, &empty, &reason);
            if (slot)
            {
                slot->between = true;
            }
            unlock(state->mutex);
            if (!slot)
            {
                set_error("git::hunks_between: %s", reason);
                return {};
            }
            // hunks' own form, every setting that changes it named by a flag; renames paired only for the two paths asked.
            char limit[24];
            snprintf(limit, sizeof(limit), "-l%u", RENAME_LIMIT);
            string_t named[4] = {_copied(state->allocator, from), _copied(state->allocator, to), _copied(state->allocator, path), _copied(state->allocator, original_path)};
            const char *arguments[32] = {"--literal-pathspecs", "--no-optional-locks", "diff-tree", "-r"};
            uint32_t count = 4;
            const char *forms[] = {"-p", "--no-color", "--no-ext-diff", "--no-textconv", "-U3", "--inter-hunk-context=0", "--src-prefix=a/", "--dst-prefix=b/", "--diff-algorithm=histogram", "--indent-heuristic", "--submodule=short"};
            for (uint32_t form = 0; form < PYCO_COUNT_OF(forms); form++)
            {
                arguments[count++] = forms[form];
            }
            if (original_path.length)
            {
                arguments[count++] = "-M";
                arguments[count++] = limit;
            }
            else
            {
                arguments[count++] = "--no-renames";
            }
            arguments[count++] = "--end-of-options";
            arguments[count++] = empty ? empty : named[0].data;
            arguments[count++] = named[1].data;
            arguments[count++] = "--";
            if (original_path.length)
            {
                arguments[count++] = named[3].data;
            }
            arguments[count++] = named[2].data;
            bool held = named[0].data && named[1].data && named[2].data && named[3].data;
            request_t asked = _started(state, handle, root, held, refused, arguments, count, "hunks_between");
            for (uint32_t index = 0; index < PYCO_COUNT_OF(named); index++)
            {
                _copied_free(state->allocator, &named[index]);
            }
            return asked;
        }

        // A header line the patch leaves out: a mode is staged whole, never with a hunk.
        static bool _mode_line(const char *line, uint32_t length) { return (length >= 9 && memcmp(line, "old mode ", 9) == 0) || (length >= 9 && memcmp(line, "new mode ", 9) == 0); }

        // One hunk taken into a patch: every line as git wrote it (`whole`), or the lines `lines` names chosen.
        struct _hunk_taken_t
        {
            uint32_t hunk;
            bool whole;
            const uint32_t *lines;
            uint32_t line_count;
        };

        // What becomes of a hunk's line in a patch.
        enum class _line_fate_t : uint32_t
        {
            kept = 0, // as git wrote it
            context,  // a '-' or '+' turned to ' ': it stands on both sides
            dropped,  // left out: it stands on neither
        };

        // The line at `*offset` of `lines`, its '\n' included, and `*offset` moved past it. False at the end.
        static bool _hunk_line(string_t lines, uint32_t *offset, string_t *line)
        {
            if (*offset >= lines.length)
            {
                return false;
            }
            const char *start = lines.data + *offset;
            const char *end = (const char *)memchr(start, '\n', lines.length - *offset);
            uint32_t length = end ? (uint32_t)(end - start) + 1 : lines.length - *offset;
            *line = {start, length};
            *offset += length;
            return true;
        }

        // A hunk's lines as a taking makes them, counted, its "\ No newline" lines checked: each must follow a line it
        // goes with, and end its side - so a missing newline is never left before a line on the same side. Written into
        // `text` at `*at` when `text` is set (the second pass); counted only, the first. Null, or the refusal's words.
        static const char *_hunk_taken(const hunk_t &hunk, const _hunk_taken_t &taken, bool reverse, char *text, uint32_t *at, uint32_t *old_count, uint32_t *new_count)
        {
            *old_count = 0;
            *new_count = 0;
            uint32_t offset = 0;
            uint32_t line_index = 0;
            uint32_t next = 0; // into taken.lines
            string_t line = {};
            _line_fate_t before = _line_fate_t::dropped; // the line a "\" line goes with
            char before_kind = 0;
            bool old_ended = false; // a "\" line kept for the side's last line: no line of that side may follow
            bool new_ended = false;
            while (_hunk_line(hunk.lines, &offset, &line))
            {
                bool chosen = !taken.whole && next < taken.line_count && taken.lines[next] == line_index;
                if (chosen)
                {
                    next++;
                }
                char kind = line.length && line.data[0] != '\n' ? line.data[0] : ' '; // an empty line is a blank context's
                _line_fate_t fate = _line_fate_t::kept;
                if (kind == '\\')
                {
                    if (chosen)
                    {
                        return "a \"\\ No newline at end of file\" line is not chosen: it goes with the line it follows";
                    }
                    fate = before;
                    if (fate != _line_fate_t::dropped)
                    {
                        char side = fate == _line_fate_t::context ? ' ' : before_kind;
                        old_ended = old_ended || side == ' ' || side == '-';
                        new_ended = new_ended || side == ' ' || side == '+';
                    }
                }
                else
                {
                    if (kind == ' ' && chosen)
                    {
                        return "a context line is chosen: only '-' and '+' lines are";
                    }
                    if (kind == '-' && !taken.whole && !chosen)
                    {
                        fate = reverse ? _line_fate_t::dropped : _line_fate_t::context; // forward, it stays in the index
                    }
                    else if (kind == '+' && !taken.whole && !chosen)
                    {
                        fate = reverse ? _line_fate_t::context : _line_fate_t::dropped; // reversed, it stays staged
                    }
                    if (fate != _line_fate_t::dropped)
                    {
                        bool on_old = fate == _line_fate_t::context || kind == ' ' || kind == '-';
                        bool on_new = fate == _line_fate_t::context || kind == ' ' || kind == '+';
                        if ((on_old && old_ended) || (on_new && new_ended))
                        {
                            return "the last line's missing newline is staged with that line or not at all";
                        }
                        *old_count += on_old ? 1 : 0;
                        *new_count += on_new ? 1 : 0;
                    }
                    before = fate;
                    before_kind = kind;
                }
                if (text && fate != _line_fate_t::dropped)
                {
                    if (fate == _line_fate_t::context)
                    {
                        text[*at] = ' ';
                        memcpy(text + *at + 1, line.data + 1, line.length - 1);
                    }
                    else
                    {
                        memcpy(text + *at, line.data, line.length);
                    }
                    *at += line.length;
                }
                line_index++;
            }
            if (next < taken.line_count && !taken.whole)
            {
                return "a line chosen past its hunk's";
            }
            return nullptr;
        }

        // The patch apply_hunks and apply_lines hand git: the header without its mode lines, then each hunk taken, its
        // lines as the taking makes them and counted again, and the side git does not match moved by what every hunk
        // before it no longer changes - add-patch.c's reassembly. A side whose count a taking made 0, or no longer 0,
        // has its start moved by one, git's own rule for an empty side (the line before). Allocated - `*allocated`
        // bytes, its zero among them - or null with `*reason` said; a refused room is null with no reason.
        static string_t _patch_of(allocator_t *allocator, const hunks_t &hunks, const _hunk_taken_t *takings, uint32_t taking_count, uint32_t *allocated, const char **reason)
        {
            *reason = nullptr;
            *allocated = 0;
            bool reverse = hunks.side == side_t::staged;
            uint64_t bytes = hunks.header.length;
            for (uint32_t taking = 0; taking < taking_count; taking++)
            {
                uint32_t old_count = 0;
                uint32_t new_count = 0;
                uint32_t unused = 0;
                *reason = _hunk_taken(hunks.hunks[takings[taking].hunk], takings[taking], reverse, nullptr, &unused, &old_count, &new_count);
                if (*reason)
                {
                    return {};
                }
                bytes += 64 + (uint64_t)hunks.hunks[takings[taking].hunk].lines.length; // "@@ -a,b +c,d @@\n": at most 4 numbers of 10 digits
            }
            if (bytes >= UINT32_MAX)
            {
                *reason = "its hunks' numbers do not add up";
                return {};
            }
            char *text = (char *)allocate(allocator, (size_t)bytes + 1, 1);
            if (!text)
            {
                return {};
            }
            *allocated = (uint32_t)bytes + 1;
            uint32_t at = 0;
            for (uint32_t offset = 0; offset < hunks.header.length;)
            {
                const char *line = hunks.header.data + offset;
                const char *end = (const char *)memchr(line, '\n', hunks.header.length - offset);
                uint32_t length = end ? (uint32_t)(end - line) + 1 : hunks.header.length - offset;
                if (!_mode_line(line, length))
                {
                    memcpy(text + at, line, length);
                    at += length;
                }
                offset += length;
            }
            int64_t moved = 0; // what the hunks so far no longer change, on the side git does not match
            uint32_t next = 0;
            for (uint32_t hunk_index = 0; hunk_index < hunks.hunk_count; hunk_index++)
            {
                const hunk_t &hunk = hunks.hunks[hunk_index];
                int64_t was = reverse ? (int64_t)hunk.new_count - (int64_t)hunk.old_count : (int64_t)hunk.old_count - (int64_t)hunk.new_count;
                if (next >= taking_count || takings[next].hunk != hunk_index)
                {
                    moved += was; // left out whole
                    continue;
                }
                uint32_t header_at = at;
                at += 64; // the "@@" line's room, written once the lines are counted, then the lines moved up to it
                uint32_t old_count = 0;
                uint32_t new_count = 0;
                *reason = _hunk_taken(hunk, takings[next], reverse, text, &at, &old_count, &new_count);
                next++;
                int64_t old_start = hunk.old_start;
                int64_t new_start = hunk.new_start;
                if (reverse)
                {
                    old_start += moved; // reversed out of the index, the new side: the old side keeps what is left out
                    old_start += hunk.old_count == 0 && old_count > 0 ? 1 : hunk.old_count > 0 && old_count == 0 ? -1
                                                                                                                 : 0;
                }
                else
                {
                    new_start += moved; // applied to the index, the old side: the new side lacks what is left out
                    new_start += hunk.new_count == 0 && new_count > 0 ? 1 : hunk.new_count > 0 && new_count == 0 ? -1
                                                                                                                 : 0;
                }
                moved += was - (reverse ? (int64_t)new_count - (int64_t)old_count : (int64_t)old_count - (int64_t)new_count);
                if (*reason || old_start < 0 || new_start < 0 || old_start > UINT32_MAX || new_start > UINT32_MAX)
                {
                    *reason = *reason ? *reason : "its hunks' numbers do not add up";
                    free(allocator, text, (size_t)bytes + 1);
                    *allocated = 0;
                    return {};
                }
                char numbers[64];
                uint32_t numbers_length = (uint32_t)snprintf(numbers, sizeof(numbers), "@@ -%u,%u +%u,%u @@\n", (uint32_t)old_start, old_count, (uint32_t)new_start, new_count);
                uint32_t lines_length = at - header_at - 64;
                memcpy(text + header_at, numbers, numbers_length);
                memmove(text + header_at + numbers_length, text + header_at + 64, lines_length);
                at = header_at + numbers_length + lines_length;
            }
            text[at] = 0; // the room asked was the most each "@@" line can take: the patch is `at` bytes of it
            return {text, at};
        }

        // apply_hunks' and apply_lines' one tail: the index's write asked, the patch made from `takings`, and `git apply
        // --cached [--reverse]` started with it on its input. Invalid + error() under `who`'s name where any is refused.
        static request_t _patch_applied(git_context_t *state, repository_t repository, const hunks_t &hunks, const _hunk_taken_t *takings, uint32_t taking_count, bool *refused, const char *who)
        {
            const char *reason = nullptr;
            lock(state->mutex);
            handle_t handle = {};
            char *root = nullptr;
            _request_slot_t *slot = _index_write_request(state, repository, &handle, &root, &reason);
            unlock(state->mutex);
            if (!slot)
            {
                set_error("git::%s: %s", who, reason);
                return {};
            }
            uint32_t allocated = 0;
            string_t patch = _patch_of(state->allocator, hunks, takings, taking_count, &allocated, &reason);
            if (reason)
            {
                lock(state->mutex);
                _request_slot_t *made = _held(state, {handle});
                if (made)
                {
                    _request_free(state, {handle}, made);
                }
                unlock(state->mutex);
                if (root)
                {
                    free(state->allocator, root, strlen(root) + 1);
                }
                set_error("git::%s: %s", who, reason);
                return {};
            }
            // A staged answer's lines are taken back out of the index: the patch reversed.
            const char *forward[] = {"apply", "--cached", "--whitespace=nowarn", "--no-ignore-whitespace", "-"};
            const char *backward[] = {"apply", "--cached", "--reverse", "--whitespace=nowarn", "--no-ignore-whitespace", "-"};
            bool reverse = hunks.side == side_t::staged;
            request_t asked = _started(state, handle, root, patch.data != nullptr, refused, reverse ? backward : forward, reverse ? PYCO_COUNT_OF(backward) : PYCO_COUNT_OF(forward), who, patch, _command_t::write);
            if (patch.data)
            {
                free(state->allocator, (void *)patch.data, allocated);
            }
            return asked;
        }

        // What both doors refuse of an answer before anything is asked of it.
        static const char *_answer_refused(git_context_t *state, const hunks_t &hunks)
        {
            return !state                                 ? "no such context"
                   : hunks.whole_only || hunks.binary     ? "a hunk of this file cannot be staged alone: stage or unstage it whole"
                   : !hunks.header.length || !hunks.hunks ? "an answer with no hunks"
                                                          : nullptr;
        }

        request_t apply_hunks(context_t context, repository_t repository, const hunks_t &hunks, const uint32_t *chosen, uint32_t chosen_count, bool *refused)
        {
            _refused_none(refused);
            git_context_t *state = _context(context);
            const char *reason = !chosen_count || !chosen ? "no hunk chosen" : _answer_refused(state, hunks);
            for (uint32_t chosen_index = 0; !reason && chosen_index < chosen_count; chosen_index++)
            {
                if (chosen[chosen_index] >= hunks.hunk_count)
                {
                    reason = "a hunk chosen past the answer's";
                }
                else if (chosen_index && chosen[chosen_index] <= chosen[chosen_index - 1])
                {
                    reason = "hunks chosen out of order: ascending, each once";
                }
            }
            _hunk_taken_t *takings = reason ? nullptr : allocate_array<_hunk_taken_t>(state->allocator, chosen_count);
            if (!reason && !takings)
            {
                reason = "the room for its hunks was refused";
            }
            if (reason)
            {
                set_error("git::apply_hunks: %s", reason);
                return {};
            }
            for (uint32_t chosen_index = 0; chosen_index < chosen_count; chosen_index++)
            {
                takings[chosen_index] = {chosen[chosen_index], true, nullptr, 0};
            }
            request_t asked = _patch_applied(state, repository, hunks, takings, chosen_count, refused, "apply_hunks");
            free(state->allocator, takings, sizeof(_hunk_taken_t) * chosen_count);
            return asked;
        }

        request_t apply_lines(context_t context, repository_t repository, const hunks_t &hunks, const line_choice_t *choices, uint32_t choice_count, bool *refused)
        {
            _refused_none(refused);
            git_context_t *state = _context(context);
            const char *reason = _answer_refused(state, hunks);
            if (!reason && choice_count && !choices)
            {
                reason = "no line chosen";
            }
            if (!reason && choice_count > hunks.hunk_count)
            {
                reason = "more choices than the answer has hunks: each hunk once";
            }
            uint32_t taking_count = 0;
            for (uint32_t choice_index = 0; !reason && choice_index < choice_count; choice_index++)
            {
                const line_choice_t &choice = choices[choice_index];
                if (choice.hunk >= hunks.hunk_count)
                {
                    reason = "a hunk chosen past the answer's";
                }
                else if (choice_index && choice.hunk <= choices[choice_index - 1].hunk)
                {
                    reason = "hunks chosen out of order: ascending, each once";
                }
                else if (choice.line_count && !choice.lines)
                {
                    reason = "a choice with lines counted and none given";
                }
                for (uint32_t line_index = 1; !reason && line_index < choice.line_count; line_index++)
                {
                    if (choice.lines[line_index] <= choice.lines[line_index - 1])
                    {
                        reason = "lines chosen out of order: ascending, each once";
                    }
                }
                taking_count += choice.line_count ? 1 : 0; // a hunk with no line chosen is not in the patch
            }
            if (!reason && taking_count == 0)
            {
                reason = "no line chosen";
            }
            _hunk_taken_t *takings = reason ? nullptr : allocate_array<_hunk_taken_t>(state->allocator, taking_count);
            if (!reason && !takings)
            {
                reason = "the room for its hunks was refused";
            }
            if (reason)
            {
                set_error("git::apply_lines: %s", reason);
                return {};
            }
            uint32_t taking = 0;
            for (uint32_t choice_index = 0; choice_index < choice_count; choice_index++)
            {
                if (choices[choice_index].line_count)
                {
                    takings[taking++] = {choices[choice_index].hunk, false, choices[choice_index].lines, choices[choice_index].line_count};
                }
            }
            request_t asked = _patch_applied(state, repository, hunks, takings, taking_count, refused, "apply_lines");
            free(state->allocator, takings, sizeof(_hunk_taken_t) * taking_count);
            return asked;
        }

        request_t commit(context_t context, repository_t repository, string_t message, bool *refused)
        {
            _refused_none(refused);
            git_context_t *state = _context(context);
            const char *reason = !state ? "no such context" : !_carries(message) ? "a message with a zero byte in it, which no commit message holds"
                                                                                 : nullptr;
            if (reason)
            {
                set_error("git::commit: %s", reason);
                return {};
            }
            lock(state->mutex);
            handle_t handle = {};
            char *root = nullptr;
            _request_slot_t *slot = _index_write_request(state, repository, &handle, &root, &reason);
            if (slot)
            {
                slot->words_on_output = true;
            }
            unlock(state->mutex);
            if (!slot)
            {
                set_error("git::commit: %s", reason);
                return {};
            }
            // The message on its input, closed after it - an empty one too, which git refuses in its words. Untracked
            // files left out of the status a refusal shows: its last line is the refusal's, never a list's.
            const char *arguments[] = {"commit", "--file=-", "--untracked-files=no"};
            string_t input = message.data ? message : string_t{"", 0};
            return _started(state, handle, root, true, refused, arguments, PYCO_COUNT_OF(arguments), "commit", input, _command_t::write);
        }

        // ---- branches and the stash: the work tree's own writes ----

        // Why a name a person typed cannot be given to git, or null: none, past BRANCH_NAME_BYTES, or holding a zero byte.
        // git checks the rest itself, in its words.
        static const char *_name_refusal(string_t name, bool required)
        {
            if (!name.length)
            {
                return required ? "no name" : nullptr;
            }
            if (name.length > BRANCH_NAME_BYTES)
            {
                return "a name past BRANCH_NAME_BYTES";
            }
            return _carries(name) ? nullptr : "a name with a zero byte in it, which none can carry";
        }

        // **A work tree's write made under the lock** - trusted-only and whole, as every index write - its failure in
        // git's words (the error stream's first line, else the output's last), and `first` and `second` copied for its
        // arguments: allocated, a zero after each, let go with it.
        static _request_slot_t *_tree_write_request(git_context_t *state, repository_t repository, string_t first, string_t second, handle_t *handle, char **root, const char **reason)
        {
            _request_slot_t *slot = _index_write_request(state, repository, handle, root, reason);
            if (slot)
            {
                slot->words_on_output = true;
                slot->name = _copied(state->allocator, first.data ? first : string_t{"", 0});
                slot->branch = _copied(state->allocator, second.data ? second : string_t{"", 0});
            }
            return slot;
        }

        // ---- the work tree's writes that answer more than yes: a switch, a stash pushed, a stash applied ----

        // A stage's command into `arguments` (eight): -> how many; `*command` how it runs, `*environment` the one entry it
        // adds (LC_ALL=C for a switch, whose refusal is read from its words).
        static uint32_t _tree_arguments(const _request_slot_t *slot, const char **arguments, _command_t *command, const char **environment, char *entry, size_t entry_capacity)
        {
            const _tree_slot_t *tree = slot->tree;
            uint32_t count = 0;
            *command = _command_t::once;
            *environment = nullptr;
            snprintf(entry, entry_capacity, "stash@{%u}", tree->index); // made here: nothing the person typed
            if (slot->kind == _request_kind_t::switch_write)
            {
                *command = _command_t::write;
                *environment = "LC_ALL=C"; // the two sentences read are git's in one language
                const char *track = (tree->flags & BRANCH_TRACK) ? "--track=direct" : "--no-track";
                arguments[count++] = "switch";
                if (tree->create)
                {
                    // --create takes the next argument as its value, whatever it begins with; git refuses a name it cannot be.
                    arguments[count++] = track;
                    arguments[count++] = "--create";
                    arguments[count++] = slot->name.data;
                    if (tree->has_start)
                    {
                        arguments[count++] = "--end-of-options";
                        arguments[count++] = slot->branch.data;
                    }
                }
                else
                {
                    // A local branch alone - never one made silently from a remote's of that name - or with SWITCH_DETACH any
                    // commit-ish; "-" is git's own @{-1} either way.
                    arguments[count++] = (tree->flags & SWITCH_DETACH) ? "--detach" : "--no-guess";
                    arguments[count++] = "--end-of-options";
                    arguments[count++] = slot->name.data;
                }
                return count;
            }
            if (tree->stage != _tree_stage_t::act)
            {
                arguments[count++] = "--no-optional-locks";
                if (slot->kind == _request_kind_t::stash_apply_write && tree->stage == _tree_stage_t::after)
                {
                    arguments[count++] = "ls-files";
                    arguments[count++] = "-u";
                    arguments[count++] = "-z";
                    return count;
                }
                arguments[count++] = "rev-parse";
                arguments[count++] = "-q";
                arguments[count++] = "--verify";
                arguments[count++] = "--end-of-options";
                arguments[count++] = slot->kind == _request_kind_t::stash_push_write ? "refs/stash" : entry;
                return count;
            }
            *command = _command_t::write;
            arguments[count++] = "stash";
            if (slot->kind == _request_kind_t::stash_push_write)
            {
                arguments[count++] = "push";
                if (tree->flags & STASH_UNTRACKED)
                {
                    arguments[count++] = "--include-untracked";
                }
                if (slot->name.length)
                {
                    arguments[count++] = "--message"; // its value the next argument, whatever it begins with
                    arguments[count++] = slot->name.data;
                }
                return count;
            }
            arguments[count++] = (tree->flags & STASH_POP) ? "pop" : "apply";
            arguments[count++] = "--index";
            arguments[count++] = entry;
            return count;
        }

        // Under the lock: **the next stage started** in the request's root. A start that fails ends the request in words.
        static void _tree_start(git_context_t *state, _request_slot_t *slot, _tree_stage_t stage)
        {
            slot->tree->stage = stage;
            _ran_free(state, &slot->ran);
            list_clear(&slot->output);
            list_free(&slot->error);
            list_init(&slot->error, state->allocator, 256);
            slot->error_past = false;
            slot->whole = stage == _tree_stage_t::act;
            const char *arguments[8] = {};
            _command_t command = _command_t::once;
            const char *environment = nullptr;
            char entry[32];
            uint32_t count = _tree_arguments(slot, arguments, &command, &environment, entry, sizeof(entry));
            int32_t system_error = 0;
            if (!_start(state, slot->stops, slot->root.data, arguments, count, command, 0, &slot->child, &system_error, &slot->refused, environment))
            {
                slot->child = {};
                slot->whole = false;
                snprintf(slot->words, sizeof(slot->words), "%s%s", slot->refused ? "the room for its arguments was refused" : "git could not be started: ", slot->refused ? "" : strerror(system_error));
                slot->state = _request_state_t::failed;
            }
        }

        // rev-parse -q --verify's one line: an object name at the repository's length into `out` (65), "" for none or any
        // other form.
        static void _tree_object(const _request_slot_t *slot, char out[65])
        {
            out[0] = 0;
            uint32_t length = slot->output.length;
            while (length && (slot->output.data[length - 1] == '\n' || slot->output.data[length - 1] == '\r'))
            {
                length--;
            }
            if (slot->ran.code == 0 && slot->name_length <= 64 && _object_name_valid({slot->output.data, length}, slot->name_length))
            {
                memcpy(out, slot->output.data, slot->name_length);
                out[slot->name_length] = 0;
            }
        }

        // A failed write's words: the error stream's first line, else the output's last (a stash says its refusals there).
        static void _tree_words(_request_slot_t *slot, char *words, size_t capacity)
        {
            _ran_words(slot->ran, words, capacity);
            const char *said = slot->ran.error ? slot->ran.error : "";
            if (!strcspn(said, "\r\n") && slot->output.length)
            {
                slot->words[0] = 0;
                _output_words(slot);
                if (slot->words[0])
                {
                    snprintf(words, capacity, "%s", slot->words);
                }
            }
        }

        // Under the lock: a stage ended - `cut` a read past its bound - and the next decided.
        static void _tree_stage_ended(git_context_t *state, _request_slot_t *slot, bool cut)
        {
            _tree_slot_t *tree = slot->tree;
            int32_t code = slot->ran.code;
            if (slot->kind == _request_kind_t::switch_write)
            {
                slot->whole = false;
                tree->switched.refusal = code == 0 ? switch_refusal_t::none : _switch_refusal(slot->ran.error, slot->ran.error_length);
                if (code != 0)
                {
                    _tree_words(slot, tree->switched.words, sizeof(tree->switched.words));
                }
                slot->state = _request_state_t::parsed;
                return;
            }
            if (slot->kind == _request_kind_t::stash_push_write)
            {
                switch (tree->stage)
                {
                case _tree_stage_t::before:
                    if (cut || (code != 0 && code != 1))
                    {
                        slot->state = _request_state_t::failed; // rev-parse failed: `ran` says it
                        return;
                    }
                    _tree_object(slot, tree->before);
                    _tree_start(state, slot, _tree_stage_t::act);
                    return;
                case _tree_stage_t::act:
                    slot->whole = false;
                    if (code != 0)
                    {
                        _tree_words(slot, slot->words, sizeof(slot->words));
                        slot->ran.code = 0; // the words are said
                        slot->state = _request_state_t::failed;
                        return;
                    }
                    _tree_start(state, slot, _tree_stage_t::after);
                    return;
                case _tree_stage_t::after:
                    if (cut || (code != 0 && code != 1))
                    {
                        slot->state = _request_state_t::failed;
                        return;
                    }
                    _tree_object(slot, tree->made.object_name);
                    tree->made.made = tree->made.object_name[0] && strcmp(tree->made.object_name, tree->before) != 0;
                    if (!tree->made.made)
                    {
                        tree->made.object_name[0] = 0;
                    }
                    slot->state = _request_state_t::parsed;
                    return;
                }
                return;
            }
            // a stash applied
            switch (tree->stage)
            {
            case _tree_stage_t::before:
            {
                // rev-parse -q --verify of a stash@{n} past the last: exit 128 and nothing said (shown, git 2.50.1) - no
                // entry there, which is not the one expected
                if (cut || (code != 0 && code != 1 && code != 128))
                {
                    slot->state = _request_state_t::failed;
                    return;
                }
                char found[65];
                _tree_object(slot, found);
                if (strcmp(found, tree->expected) != 0)
                {
                    tree->applied.refusal = stash_apply_refusal_t::changed;
                    tree->applied.kept = found[0] != 0;
                    snprintf(tree->applied.words, sizeof(tree->applied.words), "stash@{%u} is not the entry asked for: the stash changed since it was listed, and nothing was done", tree->index);
                    slot->state = _request_state_t::parsed;
                    return;
                }
                _tree_start(state, slot, _tree_stage_t::act);
                return;
            }
            case _tree_stage_t::act:
                slot->whole = false;
                if (code == 0)
                {
                    tree->applied.refusal = stash_apply_refusal_t::none;
                    tree->applied.kept = !(tree->flags & STASH_POP);
                    slot->state = _request_state_t::parsed;
                    return;
                }
                _tree_words(slot, tree->act_words, sizeof(tree->act_words));
                _tree_start(state, slot, _tree_stage_t::after); // conflicted, or failed: the index says
                return;
            case _tree_stage_t::after:
                if (code != 0 && !cut)
                {
                    slot->state = _request_state_t::failed;
                    return;
                }
                tree->applied.refusal = cut || slot->output.length ? stash_apply_refusal_t::conflicted : stash_apply_refusal_t::failed;
                tree->applied.kept = true; // an apply keeps it always, a pop that did not apply cleanly keeps it too
                snprintf(tree->applied.words, sizeof(tree->applied.words), "%s", tree->act_words);
                slot->state = _request_state_t::parsed;
                return;
            }
        }

        // A tree write's request made: the slot held under the lock, its names copied, its stage chosen; the first stage
        // started. `who` names it.
        static request_t _tree_door(context_t context, repository_t repository, _request_kind_t kind, string_t first, string_t second, const _tree_slot_t &shape, bool *refused, const char *who)
        {
            git_context_t *state = _context(context);
            lock(state->mutex);
            handle_t handle = {};
            char *root = nullptr;
            const char *reason = nullptr;
            _request_slot_t *slot = _tree_write_request(state, repository, first, second, &handle, &root, &reason);
            bool held = false;
            if (slot)
            {
                slot->kind = kind;
                _tree_slot_t *tree = (_tree_slot_t *)allocate_zeroed(state->allocator, sizeof(_tree_slot_t));
                if (tree)
                {
                    *tree = shape;
                    slot->tree = tree;
                    slot->root = root ? _copied(state->allocator, string(root)) : string_t{};
                    held = slot->name.data && slot->branch.data && slot->root.data;
                    slot->whole = tree->stage == _tree_stage_t::act;
                }
            }
            unlock(state->mutex);
            if (!slot)
            {
                set_error("git::%s: %s", who, reason);
                return {};
            }
            const char *arguments[8] = {};
            _command_t command = _command_t::once;
            const char *environment = nullptr;
            char entry[32];
            uint32_t count = held ? _tree_arguments(slot, arguments, &command, &environment, entry, sizeof(entry)) : 0;
            return _started(state, handle, root, held, refused, arguments, count, who, {}, command, environment);
        }

        request_t switch_to(context_t context, repository_t repository, string_t target, uint32_t flags, bool *refused)
        {
            _refused_none(refused);
            git_context_t *state = _context(context);
            const char *reason = !state ? "no such context" : _name_refusal(target, true);
            if (reason)
            {
                set_error("git::switch_to: %s", reason);
                return {};
            }
            _tree_slot_t shape = {};
            shape.stage = _tree_stage_t::act;
            shape.flags = flags;
            return _tree_door(context, repository, _request_kind_t::switch_write, target, {}, shape, refused, "switch_to");
        }

        request_t create_branch(context_t context, repository_t repository, string_t name, string_t start, uint32_t flags, bool *refused)
        {
            _refused_none(refused);
            git_context_t *state = _context(context);
            const char *reason = !state ? "no such context" : _name_refusal(name, true);
            reason = reason ? reason : _name_refusal(start, false);
            if (reason)
            {
                set_error("git::create_branch: %s", reason);
                return {};
            }
            bool switching = (flags & BRANCH_SWITCH) != 0;
            if (switching)
            {
                _tree_slot_t shape = {};
                shape.stage = _tree_stage_t::act;
                shape.flags = flags;
                shape.create = true;
                shape.has_start = start.length != 0;
                return _tree_door(context, repository, _request_kind_t::switch_write, name, start, shape, refused, "create_branch"); // answered by a switch_t
            }
            lock(state->mutex);
            handle_t handle = {};
            char *root = nullptr;
            _request_slot_t *slot = _tree_write_request(state, repository, name, start, &handle, &root, &reason);
            unlock(state->mutex);
            if (!slot)
            {
                set_error("git::create_branch: %s", reason);
                return {};
            }
            const char *track = (flags & BRANCH_TRACK) ? "--track=direct" : "--no-track";
            const char *arguments[6] = {};
            uint32_t count = 0;
            if (switching)
            {
                // --create takes the next argument as its value, whatever it begins with; git refuses a name it cannot be.
                arguments[count++] = "switch";
                arguments[count++] = track;
                arguments[count++] = "--create";
                arguments[count++] = slot->name.data;
            }
            else
            {
                arguments[count++] = "branch";
                arguments[count++] = track;
                arguments[count++] = "--end-of-options";
                arguments[count++] = slot->name.data;
            }
            if (start.length)
            {
                if (switching)
                {
                    arguments[count++] = "--end-of-options";
                }
                arguments[count++] = slot->branch.data;
            }
            return _started(state, handle, root, slot->name.data && slot->branch.data, refused, arguments, count, "create_branch", {}, _command_t::write);
        }

        request_t stash_push(context_t context, repository_t repository, string_t message, uint32_t flags, bool *refused)
        {
            _refused_none(refused);
            git_context_t *state = _context(context);
            const char *reason = !state ? "no such context" : !_carries(message) ? "a message with a zero byte in it, which no argument can carry"
                                                                                 : nullptr;
            if (reason)
            {
                set_error("git::stash_push: %s", reason);
                return {};
            }
            _tree_slot_t shape = {};
            shape.stage = _tree_stage_t::before; // refs/stash read first
            shape.flags = flags;
            return _tree_door(context, repository, _request_kind_t::stash_push_write, message, {}, shape, refused, "stash_push");
        }

        request_t stash_apply(context_t context, repository_t repository, uint32_t index, uint32_t flags, string_t expected, bool *refused)
        {
            _refused_none(refused);
            git_context_t *state = _context(context);
            if (!state)
            {
                set_error("git::stash_apply: no such context");
                return {};
            }
            lock(state->mutex);
            _repository_slot_t *found = pool_get(&state->repositories, repository.handle);
            uint32_t name_length = found ? _name_length(found) : 0;
            unlock(state->mutex);
            if (expected.length && (!found || !_object_name_valid(expected, name_length)))
            {
                set_error("git::stash_apply: %s", !found ? "no such repository" : "an expected entry that is not an object name of this repository");
                return {};
            }
            _tree_slot_t shape = {};
            shape.stage = expected.length ? _tree_stage_t::before : _tree_stage_t::act; // the entry checked first, where asked
            shape.flags = flags;
            shape.index = index;
            if (expected.length)
            {
                memcpy(shape.expected, expected.data, expected.length);
            }
            return _tree_door(context, repository, _request_kind_t::stash_apply_write, {}, {}, shape, refused, "stash_apply");
        }

        request_t stash_list(context_t context, repository_t repository, bool *refused)
        {
            _refused_none(refused);
            git_context_t *state = _context(context);
            if (!state)
            {
                set_error("git::stash_list: no such context");
                return {};
            }
            lock(state->mutex);
            handle_t handle = {};
            char *root = nullptr;
            const char *reason = nullptr;
            _request_slot_t *slot = _repository_request(state, repository, _request_kind_t::stash_list, COMMAND_OUTPUT_BYTES, &handle, &root, &reason);
            unlock(state->mutex);
            if (!slot)
            {
                set_error("git::stash_list: %s", reason);
                return {};
            }
            // One past the maximum, so `more` is known; the separators a unit separator, the subject last - it may hold one.
            const char *arguments[] = {"--no-optional-locks", "stash", "list", "-z", "--max-count=1001", "--format=%gd%x1f%H%x1f%ct%x1f%gs"};
            static_assert(STASH_LIST_MAXIMUM == 1000, "--max-count is one past STASH_LIST_MAXIMUM");
            return _started(state, handle, root, true, refused, arguments, PYCO_COUNT_OF(arguments), "stash_list");
        }

        request_t ignore_sources(context_t context, repository_t repository, bool *refused)
        {
            _refused_none(refused);
            git_context_t *state = _context(context);
            if (!state)
            {
                set_error("git::ignore_sources: no such context");
                return {};
            }
            // git's default where core.excludesFile is unset, from the app's environment - the children's, less a
            // hook's variables - asked here, on the calling thread, not on a worker.
            char fallback[PATH_MAX];
            if (!_excludes_default(getenv("XDG_CONFIG_HOME"), getenv("HOME"), fallback, sizeof(fallback)))
            {
                fallback[0] = 0;
            }
            lock(state->mutex);
            handle_t handle = {};
            char *root = nullptr;
            const char *reason = nullptr;
            _request_slot_t *slot = _repository_request(state, repository, _request_kind_t::ignore_sources, COMMAND_OUTPUT_BYTES, &handle, &root, &reason);
            if (slot)
            {
                slot->name = _copied(state->allocator, string(fallback));
                slot->root = root ? _copied(state->allocator, string(root)) : string_t{};
            }
            unlock(state->mutex);
            if (!slot)
            {
                set_error("git::ignore_sources: %s", reason);
                return {};
            }
            const char *arguments[7] = {};
            uint32_t count = _ignore_stage(0, arguments);
            return _started(state, handle, root, slot->name.data && slot->root.data, refused, arguments, count, "ignore_sources");
        }

        // ---- sync: fetch, pull and push (slice 2) ----

        // Each stage's command, into `arguments` (eight): -> how many; `*command` how it runs. Read-only, each, but the
        // network part and pull's merge. -> 0 where push's refspec does not fit `refspec`: the branch's name and its
        // upstream's come from git's own output, held to no bound, and a push never goes by a cut name.
        static uint32_t _sync_arguments(const _sync_state_t *sync, _sync_stage_t stage, const char **arguments, _command_t *command, char *refspec, size_t refspec_capacity)
        {
            static const char *const BRANCH_FORMAT = "--format=%(refname)%00%(upstream)%00%(upstream:remotename)%00%(upstream:remoteref)%00%(upstream:track,nobracket)";
            uint32_t count = 0;
            *command = _command_t::once;
            switch (stage)
            {
            case _sync_stage_t::remotes:
                arguments[count++] = "remote";
                break;
            case _sync_stage_t::head:
            case _sync_stage_t::finish_head:
                arguments[count++] = "symbolic-ref";
                arguments[count++] = "-q";
                arguments[count++] = "HEAD";
                break;
            case _sync_stage_t::branch:
            case _sync_stage_t::counted:
            case _sync_stage_t::finish_branch:
                arguments[count++] = "--no-optional-locks";
                arguments[count++] = "for-each-ref";
                arguments[count++] = BRANCH_FORMAT;
                arguments[count++] = sync->head_ref.data;
                break;
            case _sync_stage_t::before:
            case _sync_stage_t::after:
                arguments[count++] = "--no-optional-locks";
                arguments[count++] = "for-each-ref";
                arguments[count++] = "--format=%(if)%(symref)%(then)%(else)%(objectname) %(refname)%(end)"; // a symbolic ref (origin/HEAD) is an empty line: it moves only as what it names does
                arguments[count++] = "refs/remotes";
                arguments[count++] = "refs/tags";
                break;
            case _sync_stage_t::network:
                *command = _command_t::sync;
                if (sync->kind == _sync_kind_t::push)
                {
                    arguments[count++] = "push";
                    arguments[count++] = "--porcelain";
                    arguments[count++] = "--progress";
                    if (!sync->upstream.length)
                    {
                        arguments[count++] = "--set-upstream"; // PUSH_PUBLISH: the branch's own name there, and its upstream set
                    }
                    arguments[count++] = "--end-of-options";
                    arguments[count++] = sync->remote.data;
                    int written = snprintf(refspec, refspec_capacity, "%s:%s", sync->head_ref.data, sync->upstream.length ? sync->upstream_merge.data : sync->head_ref.data);
                    if (written < 0 || (size_t)written >= refspec_capacity)
                    {
                        return 0;
                    }
                    arguments[count++] = refspec;
                    break;
                }
                arguments[count++] = "fetch";
                arguments[count++] = "--progress";
                if (sync->remote.length)
                {
                    arguments[count++] = "--end-of-options";
                    arguments[count++] = sync->remote.data;
                }
                break;
            case _sync_stage_t::merge:
                *command = _command_t::write;
                arguments[count++] = "merge";
                arguments[count++] = "--ff-only";
                arguments[count++] = "--no-edit";
                arguments[count++] = "@{upstream}";
                break;
            }
            return count;
        }

        // A sync's answer is had: a refusal among them, or done.
        static void _sync_refuse(_request_slot_t *slot, sync_refusal_t refusal, const char *words)
        {
            slot->sync->refusal = refusal;
            snprintf(slot->sync->refusal_words, sizeof(slot->sync->refusal_words), "%s", words ? words : "");
        }

        // Under the lock: **the next stage started** in the request's root, what the stage before said let go. Pull's merge
        // is whole from its start. A start that fails ends the request in words.
        static void _sync_start(git_context_t *state, _request_slot_t *slot, _sync_stage_t stage)
        {
            _sync_state_t *sync = slot->sync;
            sync->stage = stage;
            _ran_free(state, &slot->ran);
            list_clear(&slot->output);
            list_free(&slot->error);
            list_init(&slot->error, state->allocator, 256);
            slot->error_past = false;
            slot->whole = stage == _sync_stage_t::merge;
            const char *arguments[8] = {};
            char refspec[2 * BRANCH_NAME_BYTES + 64];
            _command_t command = _command_t::once;
            uint32_t count = _sync_arguments(sync, stage, arguments, &command, refspec, sizeof(refspec));
            if (!count)
            {
                // push's refspec past its room: refused in words, nothing started, the remote untouched
                char words[192];
                snprintf(words, sizeof(words), "the branch's name and its upstream's pass the refspec's room of %u bytes: a push never goes by a cut name", (uint32_t)sizeof(refspec) - 1);
                _sync_refuse(slot, sync_refusal_t::failed, words);
                slot->whole = false;
                slot->state = _request_state_t::parsed;
                return;
            }
            int32_t system_error = 0;
            if (!_start(state, slot->stops, slot->root.data, arguments, count, command, 0, &slot->child, &system_error, &slot->refused))
            {
                slot->child = {};
                slot->whole = false;
                snprintf(slot->words, sizeof(slot->words), "%s%s", slot->refused ? "the room for its arguments was refused" : "git could not be started: ", slot->refused ? "" : strerror(system_error));
                slot->state = _request_state_t::failed;
            }
        }

        // The branch line of `head_ref` among for-each-ref's: its upstream, the upstream's remote and ref, ahead and behind
        // read into the state. -> false where the output is not that form (a request failure, in words).
        static bool _sync_branch_read(git_context_t *state, _request_slot_t *slot)
        {
            _sync_state_t *sync = slot->sync;
            uint32_t at = 0;
            const char *text = slot->output.data;
            uint32_t length = slot->output.length;
            while (at < length)
            {
                const char *end = (const char *)memchr(text + at, '\n', length - at);
                uint32_t stop = end ? (uint32_t)(end - text) : length;
                string_t ref = {};
                string_t upstream = {};
                string_t remote = {};
                string_t merge = {};
                string_t track = {};
                if (!_branch_line_parse({text + at, stop - at}, &ref, &upstream, &remote, &merge, &track))
                {
                    snprintf(slot->words, sizeof(slot->words), "for-each-ref's line of the branch is not its form");
                    return false;
                }
                at = stop + 1;
                if (ref.length != sync->head_ref.length || memcmp(ref.data, sync->head_ref.data, ref.length) != 0)
                {
                    continue; // refs/heads/<b>/... beside it: a pattern matches what is under it too
                }
                ref_t tracked = {};
                if (!_track_parse(track, &tracked))
                {
                    snprintf(slot->words, sizeof(slot->words), "for-each-ref's track of the branch is not its form");
                    return false;
                }
                _copied_free(state->allocator, &sync->upstream);
                _copied_free(state->allocator, &sync->upstream_remote);
                _copied_free(state->allocator, &sync->upstream_merge);
                sync->upstream = _copied(state->allocator, upstream);
                sync->upstream_remote = _copied(state->allocator, remote);
                sync->upstream_merge = _copied(state->allocator, merge);
                if (!sync->upstream.data || !sync->upstream_remote.data || !sync->upstream_merge.data)
                {
                    snprintf(slot->words, sizeof(slot->words), "the room for the branch's upstream was refused");
                    slot->refused = true;
                    return false;
                }
                sync->gone = tracked.gone;
                sync->tracked = upstream.length && !tracked.gone;
                sync->ahead = tracked.ahead;
                sync->behind = tracked.behind;
                return true;
            }
            snprintf(slot->words, sizeof(slot->words), "for-each-ref named no line for %s", sync->head_ref.data);
            return false;
        }

        // `git remote`'s lines: is `name` one of them, exactly?
        static bool _remote_listed(const char *text, uint32_t length, string_t name)
        {
            uint32_t at = 0;
            while (at < length)
            {
                const char *end = (const char *)memchr(text + at, '\n', length - at);
                uint32_t stop = end ? (uint32_t)(end - text) : length;
                if (stop - at == name.length && memcmp(text + at, name.data, name.length) == 0)
                {
                    return true;
                }
                at = stop + 1;
            }
            return false;
        }

        // The network part's failure: stalled, or what the two marker lists read in its words.
        static void _sync_network_refused(_request_slot_t *slot, const process::exit_t &ending)
        {
            _sync_state_t *sync = slot->sync;
            char words[SYNC_WORDS_BYTES];
            _sync_words(sync->ring, sync->ring_length, words, sizeof(words));
            if (ending.stalled)
            {
                _sync_refuse(slot, sync_refusal_t::stalled, words[0] ? words : "it said nothing for SYNC_STALL_SECONDS and was stopped");
                return;
            }
            _sync_refuse(slot, _sync_words_refusal(sync->ring, sync->ring_length), words[0] ? words : "git failed and said nothing");
        }

        // Under the lock: **a stage ended**, `ending` how - and `cut` where its output passed its bound (a refs read: no
        // changes, `more`). The next stage started, or the answer had.
        static void _sync_stage_ended(git_context_t *state, _request_slot_t *slot, const process::exit_t &ending, bool cut)
        {
            _sync_state_t *sync = slot->sync;
            int32_t code = slot->ran.code;
            bool push = sync->kind == _sync_kind_t::push;
            bool pull = sync->kind == _sync_kind_t::pull;
            switch (sync->stage)
            {
            case _sync_stage_t::remotes:
            {
                if (code != 0)
                {
                    slot->state = _request_state_t::failed;
                    return;
                }
                if (!_remote_listed(slot->output.data, slot->output.length, sync->remote))
                {
                    char quoted[4 * 64 + 1];
                    char words[320];
                    snprintf(words, sizeof(words), "this repository has no remote named '%s': a remote is one of its own, by name", _quoted(quoted, sizeof(quoted), sync->remote.data, sync->remote.length, 64));
                    _sync_refuse(slot, sync_refusal_t::failed, words);
                    _sync_start(state, slot, _sync_stage_t::finish_head);
                    return;
                }
                sync->remote_checked = true;
                _sync_start(state, slot, push ? _sync_stage_t::network : _sync_stage_t::before);
                return;
            }
            case _sync_stage_t::head:
            case _sync_stage_t::finish_head:
            {
                bool finishing = sync->stage == _sync_stage_t::finish_head;
                if (code != 0 && code != 1)
                {
                    slot->state = _request_state_t::failed;
                    return;
                }
                _copied_free(state->allocator, &sync->head_ref);
                string_t named = {slot->output.data, slot->output.length};
                while (named.length && (named.data[named.length - 1] == '\n' || named.data[named.length - 1] == '\r'))
                {
                    named.length--;
                }
                if (code == 0)
                {
                    sync->head_ref = _copied(state->allocator, named);
                    if (!sync->head_ref.data)
                    {
                        snprintf(slot->words, sizeof(slot->words), "the room for the branch's name was refused");
                        slot->refused = true;
                        slot->state = _request_state_t::failed;
                        return;
                    }
                }
                bool detached = code == 1 || !sync->head_ref.length || memcmp(sync->head_ref.data, "refs/heads/", strlen("refs/heads/")) != 0;
                if (detached)
                {
                    _copied_free(state->allocator, &sync->head_ref);
                    sync->tracked = false;
                    sync->ahead = sync->behind = 0;
                    if (!finishing && (pull || push))
                    {
                        _sync_refuse(slot, sync_refusal_t::detached, "HEAD is on no branch");
                    }
                    slot->state = _request_state_t::parsed; // the answer: nothing more to read of a branch there is not
                    return;
                }
                _sync_start(state, slot, finishing ? _sync_stage_t::finish_branch : _sync_stage_t::branch);
                return;
            }
            case _sync_stage_t::branch:
            {
                if (code != 0 || !_sync_branch_read(state, slot))
                {
                    slot->state = _request_state_t::failed;
                    return;
                }
                if (pull)
                {
                    if (!sync->upstream.length || sync->gone)
                    {
                        _sync_refuse(slot, sync_refusal_t::no_upstream, sync->gone ? "the branch's upstream is gone" : "the branch has no upstream");
                        slot->state = _request_state_t::parsed;
                        return;
                    }
                    _copied_free(state->allocator, &sync->remote);
                    sync->remote = _copied(state->allocator, sync->upstream_remote);
                    if (!sync->remote.data)
                    {
                        snprintf(slot->words, sizeof(slot->words), "the room for the remote's name was refused");
                        slot->refused = true;
                        slot->state = _request_state_t::failed;
                        return;
                    }
                    _sync_start(state, slot, _sync_stage_t::before);
                    return;
                }
                // push
                if (!sync->upstream.length || sync->gone)
                {
                    if (!(sync->flags & PUSH_PUBLISH))
                    {
                        _sync_refuse(slot, sync_refusal_t::no_upstream, sync->gone ? "the branch's upstream is gone" : "the branch has no upstream: publish it");
                        slot->state = _request_state_t::parsed;
                        return;
                    }
                    _copied_free(state->allocator, &sync->upstream); // gone: published anew
                    sync->upstream = _copied(state->allocator, {"", 0});
                    if (!sync->remote.length)
                    {
                        _copied_free(state->allocator, &sync->remote);
                        sync->remote = _copied(state->allocator, string("origin"));
                    }
                    if (!sync->upstream.data || !sync->remote.data)
                    {
                        snprintf(slot->words, sizeof(slot->words), "the room for the remote's name was refused");
                        slot->refused = true;
                        slot->state = _request_state_t::failed;
                        return;
                    }
                    _sync_start(state, slot, _sync_stage_t::remotes);
                    return;
                }
                if (sync->remote.length && (sync->remote.length != sync->upstream_remote.length || memcmp(sync->remote.data, sync->upstream_remote.data, sync->remote.length) != 0))
                {
                    char quoted[4 * 64 + 1];
                    char words[320];
                    snprintf(words, sizeof(words), "the branch's upstream is on '%s', not on the remote named", _quoted(quoted, sizeof(quoted), sync->upstream_remote.data, sync->upstream_remote.length, 64));
                    _sync_refuse(slot, sync_refusal_t::failed, words);
                    slot->state = _request_state_t::parsed;
                    return;
                }
                _copied_free(state->allocator, &sync->remote);
                sync->remote = _copied(state->allocator, sync->upstream_remote);
                if (!sync->remote.data)
                {
                    snprintf(slot->words, sizeof(slot->words), "the room for the remote's name was refused");
                    slot->refused = true;
                    slot->state = _request_state_t::failed;
                    return;
                }
                _sync_start(state, slot, _sync_stage_t::network);
                return;
            }
            case _sync_stage_t::before:
            {
                if (cut)
                {
                    sync->cut = true;
                }
                else if (code != 0)
                {
                    slot->state = _request_state_t::failed;
                    return;
                }
                else
                {
                    list_clear(&sync->before);
                    if (slot->output.length && (!list_resize(&sync->before, slot->output.length)))
                    {
                        snprintf(slot->words, sizeof(slot->words), "the room for the refs before was refused");
                        slot->refused = true;
                        slot->state = _request_state_t::failed;
                        return;
                    }
                    if (slot->output.length)
                    {
                        memcpy(sync->before.data, slot->output.data, slot->output.length);
                    }
                }
                _sync_start(state, slot, _sync_stage_t::network);
                return;
            }
            case _sync_stage_t::network:
            {
                _sync_error_read(sync, "\n", 1); // a last line with no end of its own
                if (push)
                {
                    sync_refusal_t refusal = sync_refusal_t::failed;
                    ref_change_t change = ref_change_t::moved;
                    bool changed = false;
                    char reason[512];
                    string_t to = sync->upstream.length ? sync->upstream_merge : sync->head_ref;
                    if (!ending.stalled && _push_porcelain_parse(slot->output.data, slot->output.length, to, &refusal, &change, &changed, reason, sizeof(reason)))
                    {
                        if (refusal == sync_refusal_t::none)
                        {
                            if (changed)
                            {
                                _sync_change_span_t span = {};
                                span.change = change;
                                span.name_length = to.length;
                                span.name = sync->change_text.length;
                                bool put = list_resize(&sync->change_text, sync->change_text.length + to.length + 1);
                                if (put)
                                {
                                    memcpy(sync->change_text.data + span.name, to.data, to.length);
                                    sync->change_text.data[span.name + to.length] = 0;
                                    span.old_name = span.new_name = span.name + to.length; // empty: the zero after the name
                                    put = list_push(&sync->changes, span);
                                }
                                if (!put)
                                {
                                    snprintf(slot->words, sizeof(slot->words), "the room for what moved was refused");
                                    slot->refused = true;
                                    slot->state = _request_state_t::failed;
                                    return;
                                }
                            }
                        }
                        else
                        {
                            char words[SYNC_WORDS_BYTES];
                            _sync_words(sync->ring, sync->ring_length, words, sizeof(words));
                            if (refusal == sync_refusal_t::remote_rejected)
                            {
                                // the remote's reason, and the last line its side said ("remote: ...") where there is one
                                const char *remote_line = nullptr;
                                for (uint32_t at = 0; at + 8 <= sync->ring_length; at++)
                                {
                                    if ((at == 0 || sync->ring[at - 1] == '\n') && memcmp(sync->ring + at, "remote: ", 8) == 0)
                                    {
                                        remote_line = sync->ring + at;
                                    }
                                }
                                char said[SYNC_WORDS_BYTES];
                                said[0] = 0;
                                if (remote_line)
                                {
                                    size_t line_length = strcspn(remote_line, "\n");
                                    snprintf(said, sizeof(said), " - %.*s", (int)line_length, remote_line);
                                }
                                snprintf(words, sizeof(words), "%s%s", reason[0] ? reason : "the remote refused it", said);
                            }
                            else if (reason[0])
                            {
                                snprintf(words, sizeof(words), "%s", reason);
                            }
                            _sync_refuse(slot, refusal, words);
                        }
                        _sync_start(state, slot, _sync_stage_t::finish_head);
                        return;
                    }
                    _sync_network_refused(slot, ending); // nothing pushed: git failed before it got there
                    _sync_start(state, slot, _sync_stage_t::finish_head);
                    return;
                }
                if (code != 0)
                {
                    _sync_network_refused(slot, ending);
                    _sync_start(state, slot, _sync_stage_t::finish_head);
                    return;
                }
                _sync_start(state, slot, _sync_stage_t::after);
                return;
            }
            case _sync_stage_t::after:
            {
                if (cut)
                {
                    sync->cut = true;
                }
                else if (code != 0)
                {
                    slot->state = _request_state_t::failed;
                    return;
                }
                if (sync->cut)
                {
                    list_clear(&sync->changes);
                    list_clear(&sync->change_text);
                    sync->more = true; // never a comparison of half a list
                }
                else
                {
                    bool room_refused = false;
                    if (!_refs_diff(sync->before.data, sync->before.length, slot->output.data, slot->output.length, &sync->changes, &sync->change_text, &sync->more, &room_refused))
                    {
                        snprintf(slot->words, sizeof(slot->words), "%s", room_refused ? "the room for what moved was refused" : "for-each-ref's refs are not its form");
                        slot->refused = room_refused;
                        slot->state = _request_state_t::failed;
                        return;
                    }
                }
                list_free(&sync->before);
                _sync_start(state, slot, pull ? _sync_stage_t::counted : _sync_stage_t::finish_head);
                return;
            }
            case _sync_stage_t::counted:
            {
                if (code != 0 || !_sync_branch_read(state, slot))
                {
                    slot->state = _request_state_t::failed;
                    return;
                }
                if (!sync->upstream.length || sync->gone)
                {
                    _sync_refuse(slot, sync_refusal_t::no_upstream, "the branch's upstream is gone");
                    slot->state = _request_state_t::parsed;
                    return;
                }
                if (!sync->behind)
                {
                    slot->state = _request_state_t::parsed; // level, or only ahead: nothing to bring in
                    return;
                }
                if (sync->ahead)
                {
                    char words[128];
                    snprintf(words, sizeof(words), "the branch and its upstream have diverged: %u ahead, %u behind", sync->ahead, sync->behind);
                    _sync_refuse(slot, sync_refusal_t::diverged, words);
                    slot->state = _request_state_t::parsed;
                    return;
                }
                _sync_start(state, slot, _sync_stage_t::merge);
                return;
            }
            case _sync_stage_t::merge:
            {
                slot->whole = false; // ended: nothing of it is running
                if (code != 0)
                {
                    char words[320];
                    _ran_words(slot->ran, words, sizeof(words));
                    _sync_refuse(slot, sync_refusal_t::failed, words);
                }
                _sync_start(state, slot, _sync_stage_t::finish_branch);
                return;
            }
            case _sync_stage_t::finish_branch:
            {
                if (code != 0 || !_sync_branch_read(state, slot))
                {
                    slot->state = _request_state_t::failed;
                    return;
                }
                slot->state = _request_state_t::parsed;
                return;
            }
            }
        }

        static void _sync_advance(git_context_t *state, _request_slot_t *slot)
        {
            _sync_state_t *sync = slot->sync;
            if (slot->state != _request_state_t::running || !sync || !handle_is_valid(slot->child.handle))
            {
                return;
            }
            bool network = sync->stage == _sync_stage_t::network;
            bool past = false;
            _drain(state->processes, slot->child, process::stream_t::output, &slot->output, slot->output_bound, &past, &slot->refused);
            if (network)
            {
                char chunk[4096];
                for (uint32_t got = process::read(state->processes, slot->child, process::stream_t::error, chunk, sizeof(chunk)); got; got = process::read(state->processes, slot->child, process::stream_t::error, chunk, sizeof(chunk)))
                {
                    _sync_error_read(sync, chunk, got); // as it comes: progress apart, the rest the ring's last
                }
                slot->refused = slot->refused || process::refused(state->processes, slot->child, process::stream_t::error);
            }
            else
            {
                _drain(state->processes, slot->child, process::stream_t::error, &slot->error, COMMAND_ERROR_BYTES, &slot->error_past, &slot->refused);
            }
            if (slot->refused && !slot->whole)
            {
                process::release(state->processes, slot->child); // its words' room refused: no answer beside them
                slot->child = {};
                snprintf(slot->words, sizeof(slot->words), "the room for what git said was refused");
                slot->state = _request_state_t::failed;
                return;
            }
            process::exit_t ending = {};
            bool ended = process::at_end(state->processes, slot->child, process::stream_t::output) && process::at_end(state->processes, slot->child, process::stream_t::error) &&
                         process::exited(state->processes, slot->child, &ending);
            // Past its bound: a refs read is cut - no changes, `more` - and any other read fails; the network part and the
            // merge only have their words cut.
            bool readable_cut = past && (sync->stage == _sync_stage_t::before || sync->stage == _sync_stage_t::after);
            bool cut = past && !slot->whole && !network;
            if (!cut && !ended)
            {
                return;
            }
            process::release(state->processes, slot->child);
            slot->child = {};
            slot->ran.started = true;
            slot->ran.too_much = cut && !readable_cut;
            slot->ran.timed_out = ending.timed_out;
            slot->ran.stalled = ending.stalled;
            slot->ran.seconds = state->command_seconds;
            slot->ran.code = ended && !cut && !ending.signal && !ending.timed_out && !ending.stalled ? ending.code : -1;
            slot->ran.error = _terminated(slot->allocator, slot->error);
            slot->ran.error_length = slot->error.length;
            list_free(&slot->error);
            if (!slot->ran.error)
            {
                slot->refused = true;
                slot->ran.refused = true;
                slot->state = _request_state_t::failed;
                return;
            }
            if (slot->orphaned || sync->stopped)
            {
                slot->whole = false;
                slot->state = _request_state_t::failed; // cancelled: nothing after it is started, and no one takes it
                return;
            }
            if (cut && !readable_cut)
            {
                slot->state = _request_state_t::failed; // a read past COMMAND_OUTPUT_BYTES: `ran` says it
                return;
            }
            _sync_stage_ended(state, slot, ending, readable_cut);
        }

        // Under the lock: **a sync's network part stopped and waited for, at most the grace** - close's and destroy's.
        // SIGTERM to its group, on which git lets its locks go; a kill once the grace has passed. The lock is let go while
        // it waits.
        static void _sync_stop_awaited(git_context_t *state, _request_slot_t *slot)
        {
            process::process_t child = slot->child;
            process::stop(state->processes, child, SYNC_STOP_GRACE_SECONDS);
            unlock(state->mutex);
            process::wait(state->processes, child, SYNC_STOP_GRACE_SECONDS + 1.0);
            lock(state->mutex);
        }

        static bool _sync_network_running(const _request_slot_t *slot) { return slot->kind == _request_kind_t::sync && slot->sync && slot->sync->stage == _sync_stage_t::network && slot->state == _request_state_t::running && handle_is_valid(slot->child.handle); }

        static request_t _sync_door(context_t context, repository_t repository, _sync_kind_t kind, string_t remote, uint32_t flags, bool *refused, const char *who)
        {
            _refused_none(refused);
            git_context_t *state = _context(context);
            const char *reason = !state ? "no such context" : _name_refusal(remote, false);
            if (reason)
            {
                set_error("git::%s: %s", who, reason);
                return {};
            }
            lock(state->mutex);
            handle_t handle = {};
            char *root = nullptr;
            _request_slot_t *slot = nullptr;
            _repository_slot_t *found = pool_get(&state->repositories, repository.handle);
            if (found && !(found->stops && found->stops->trusted))
            {
                reason = "this repository is not trusted: a sync runs what its config names, and waits for its trust";
            }
            else
            {
                slot = _repository_request(state, repository, _request_kind_t::sync, COMMAND_OUTPUT_BYTES, &handle, &root, &reason);
            }
            bool held = false;
            _sync_stage_t first = _sync_stage_t::head;
            if (slot)
            {
                _sync_state_t *sync = (_sync_state_t *)allocate_zeroed(state->allocator, sizeof(_sync_state_t));
                if (sync)
                {
                    slot->sync = sync;
                    sync->kind = kind;
                    sync->flags = flags;
                    list_init(&sync->before, state->allocator, 4096);
                    list_init(&sync->changes, state->allocator, 16);
                    list_init(&sync->change_text, state->allocator, 256);
                    sync->remote = _copied(state->allocator, remote.data ? remote : string_t{"", 0});
                    slot->root = root ? _copied(state->allocator, string(root)) : string_t{};
                    first = kind == _sync_kind_t::fetch ? (remote.length ? _sync_stage_t::remotes : _sync_stage_t::before) : _sync_stage_t::head;
                    sync->stage = first;
                    held = sync->remote.data && slot->root.data;
                }
            }
            unlock(state->mutex);
            if (!slot)
            {
                set_error("git::%s: %s", who, reason);
                return {};
            }
            const char *arguments[8] = {};
            char refspec[2 * BRANCH_NAME_BYTES + 64]; // never a push's network part first: a read always comes before it
            _command_t command = _command_t::once;
            uint32_t count = held ? _sync_arguments(slot->sync, first, arguments, &command, refspec, sizeof(refspec)) : 0;
            return _started(state, handle, root, held, refused, arguments, count, who, {}, command);
        }

        request_t fetch(context_t context, repository_t repository, string_t remote, bool *refused) { return _sync_door(context, repository, _sync_kind_t::fetch, remote, 0, refused, "fetch"); }

        request_t pull(context_t context, repository_t repository, bool *refused) { return _sync_door(context, repository, _sync_kind_t::pull, {}, 0, refused, "pull"); }

        request_t push(context_t context, repository_t repository, string_t remote, uint32_t flags, bool *refused) { return _sync_door(context, repository, _sync_kind_t::push, remote, flags, refused, "push"); }

        // The answer built from the state: one allocation for the strings, one for the changes.
        static bool _sync_answer(_request_slot_t *slot, sync_t *sync_answer)
        {
            const _sync_state_t *sync = slot->sync;
            *sync_answer = {};
            sync_answer->refusal = sync->refusal;
            sync_answer->tracked = sync->tracked;
            sync_answer->ahead = sync->ahead;
            sync_answer->behind = sync->behind;
            sync_answer->more = sync->more;
            uint32_t words = sync->refusal == sync_refusal_t::none ? 0 : (uint32_t)strlen(sync->refusal_words);
            size_t bytes = (size_t)words + 1 + sync->head_ref.length + 1 + sync->upstream.length + 1 + sync->change_text.length + 1;
            char *text = allocate_array<char>(slot->allocator, bytes);
            sync_change_t *changes = sync->changes.length ? allocate_array<sync_change_t>(slot->allocator, sync->changes.length) : nullptr;
            if (!text || (sync->changes.length && !changes))
            {
                if (text)
                {
                    free(slot->allocator, text, bytes);
                }
                return false;
            }
            char *at = text;
            memcpy(at, sync->refusal_words, words);
            at[words] = 0;
            sync_answer->words = {at, words};
            at += words + 1;
            if (sync->head_ref.length)
            {
                memcpy(at, sync->head_ref.data, sync->head_ref.length);
            }
            at[sync->head_ref.length] = 0;
            sync_answer->branch = {at, sync->head_ref.length};
            at += sync->head_ref.length + 1;
            if (sync->upstream.length)
            {
                memcpy(at, sync->upstream.data, sync->upstream.length);
            }
            at[sync->upstream.length] = 0;
            sync_answer->upstream = {at, sync->upstream.length};
            at += sync->upstream.length + 1;
            if (sync->change_text.length)
            {
                memcpy(at, sync->change_text.data, sync->change_text.length);
            }
            at[sync->change_text.length] = 0;
            for (uint32_t index = 0; index < sync->changes.length; index++)
            {
                const _sync_change_span_t &span = sync->changes.data[index];
                changes[index] = {{at + span.name, span.name_length}, span.change, {at + span.old_name, span.old_length}, {at + span.new_name, span.new_length}};
            }
            sync_answer->changes = changes;
            sync_answer->change_count = sync->changes.length;
            sync_answer->_allocator = slot->allocator;
            sync_answer->_text = text;
            sync_answer->_text_bytes = (uint32_t)bytes;
            sync_answer->_change_capacity = sync->changes.length;
            return true;
        }

        void close(sync_t *sync)
        {
            if (sync->_allocator)
            {
                if (sync->_text)
                {
                    free(sync->_allocator, sync->_text, sync->_text_bytes);
                }
                if (sync->changes)
                {
                    free(sync->_allocator, sync->changes, sizeof(sync_change_t) * sync->_change_capacity);
                }
            }
            *sync = {};
        }

        // A sync's stage as an app is told it: the reads before, the network part, the merge, the reads after.
        static sync_stage_t _sync_public_stage(_sync_stage_t stage)
        {
            switch (stage)
            {
            case _sync_stage_t::remotes:
            case _sync_stage_t::head:
            case _sync_stage_t::branch:
            case _sync_stage_t::before:
                return sync_stage_t::checking;
            case _sync_stage_t::network:
                return sync_stage_t::network;
            case _sync_stage_t::merge:
                return sync_stage_t::merging;
            case _sync_stage_t::after:
            case _sync_stage_t::counted:
            case _sync_stage_t::finish_head:
            case _sync_stage_t::finish_branch:
                return sync_stage_t::finishing;
            }
            return sync_stage_t::checking;
        }

        bool progress(context_t context, request_t request, sync_progress_t *out)
        {
            *out = {};
            out->percent = -1;
            git_context_t *state = _context(context);
            if (!state)
            {
                return false;
            }
            lock(state->mutex);
            _request_slot_t *slot = _held(state, request);
            if (!slot || slot->kind != _request_kind_t::sync || !slot->sync)
            {
                unlock(state->mutex);
                return false;
            }
            _advance(state, slot);
            memcpy(out->line, slot->sync->progress, sizeof(out->line));
            out->stage = _sync_public_stage(slot->sync->stage);
            unlock(state->mutex);
            out->line[sizeof(out->line) - 1] = 0;
            // "Receiving objects:  45% (450/1000)": the digits before the first '%'
            const char *percent = strchr(out->line, '%');
            if (percent)
            {
                const char *digits = percent;
                while (digits > out->line && digits[-1] >= '0' && digits[-1] <= '9' && percent - digits < 3)
                {
                    digits--;
                }
                if (digits < percent)
                {
                    out->percent = atoi(digits);
                }
            }
            return out->line[0] != 0;
        }

        // ---- the operation in progress: abort, continue and skip ----

        static const char *const _OPERATION_COMMANDS[] = {"", "merge", "rebase", "cherry-pick", "revert", "am"};                 // by operation_t
        static const char *const _OPERATION_WORDS[] = {"nothing", "a merge", "a rebase", "a cherry-pick", "a revert", "git am"}; // ... and how it is said
        static const char *const _OPERATION_VERBS[] = {"--abort", "--continue", "--skip"};                                       // by _operation_verb_t
        static_assert(PYCO_COUNT_OF(_OPERATION_COMMANDS) == (uint32_t)operation_t::apply_mailbox + 1 && PYCO_COUNT_OF(_OPERATION_WORDS) == PYCO_COUNT_OF(_OPERATION_COMMANDS), "a command and words for every operation");

        // A stage's command into `arguments` (eight): -> how many; `*command` how it runs. The reads take no lock; the
        // act is whole, and its environment starts no editor (_command_t::operation).
        static uint32_t _operation_arguments(const _operation_slot_t *operation, const char **arguments, _command_t *command)
        {
            uint32_t count = 0;
            *command = _command_t::once;
            switch (operation->stage)
            {
            case _operation_stage_t::unmerged:
                arguments[count++] = "--no-optional-locks";
                arguments[count++] = "ls-files";
                arguments[count++] = "-u";
                arguments[count++] = "-z";
                break;
            case _operation_stage_t::staged:
                arguments[count++] = "--no-optional-locks";
                arguments[count++] = "diff";
                arguments[count++] = "--cached";
                arguments[count++] = "--quiet"; // its exit code alone: 0 no difference, 1 a difference
                arguments[count++] = "--no-ext-diff";
                arguments[count++] = "--no-textconv";
                arguments[count++] = "HEAD";
                arguments[count++] = "--";
                break;
            case _operation_stage_t::act:
                *command = _command_t::operation;
                arguments[count++] = _OPERATION_COMMANDS[(uint32_t)operation->named];
                arguments[count++] = _OPERATION_VERBS[(uint32_t)operation->verb];
                break;
            }
            return count;
        }

        // Under the lock: **the next stage started** in the request's root. A start that fails ends the request in words.
        static void _operation_start(git_context_t *state, _request_slot_t *slot, _operation_stage_t stage)
        {
            slot->operation->stage = stage;
            _ran_free(state, &slot->ran);
            list_clear(&slot->output);
            list_free(&slot->error);
            list_init(&slot->error, state->allocator, 256);
            slot->error_past = false;
            slot->whole = stage == _operation_stage_t::act;
            const char *arguments[8] = {};
            _command_t command = _command_t::once;
            uint32_t count = _operation_arguments(slot->operation, arguments, &command);
            int32_t system_error = 0;
            if (!_start(state, slot->stops, slot->root.data, arguments, count, command, 0, &slot->child, &system_error, &slot->refused))
            {
                slot->child = {};
                slot->whole = false;
                snprintf(slot->words, sizeof(slot->words), "%s%s", slot->refused ? "the room for its arguments was refused" : "git could not be started: ", slot->refused ? "" : strerror(system_error));
                slot->state = _request_state_t::failed;
            }
        }

        // The answer is had: a refusal among them, or done.
        static void _operation_answered(_request_slot_t *slot, operation_refusal_t refusal, const char *words)
        {
            slot->operation->answer.refusal = refusal;
            snprintf(slot->operation->answer.words, sizeof(slot->operation->answer.words), "%s", words ? words : "");
            slot->state = _request_state_t::parsed;
        }

        // Under the lock: a stage ended - `cut` a read past its bound - and the next decided.
        static void _operation_stage_ended(git_context_t *state, _request_slot_t *slot, bool cut)
        {
            _operation_slot_t *operation = slot->operation;
            int32_t code = slot->ran.code;
            char words[sizeof(operation->answer.words)];
            switch (operation->stage)
            {
            case _operation_stage_t::unmerged:
            {
                // **The state read again**: the operation the person saw, or nothing runs.
                if (!_operation_read(slot->allocator, slot->git_directory, slot->name_length, &operation->answer.after, slot->words, sizeof(slot->words), &slot->refused))
                {
                    slot->state = _request_state_t::failed; // a fault, no state: nothing runs
                    return;
                }
                operation_t found = operation->answer.after.operation;
                if (found != operation->named)
                {
                    snprintf(words, sizeof(words), "%s is in progress, not %s: nothing was done", _OPERATION_WORDS[(uint32_t)found], _OPERATION_WORDS[(uint32_t)operation->named]);
                    _operation_answered(slot, operation_refusal_t::changed, words);
                    return;
                }
                if (operation->verb == _operation_verb_t::skip && operation->named == operation_t::merge)
                {
                    _operation_answered(slot, operation_refusal_t::no_skip, "a merge has no step to skip: abort it, or continue once its files are resolved");
                    return;
                }
                if (operation->verb != _operation_verb_t::proceed)
                {
                    _operation_start(state, slot, _operation_stage_t::act);
                    return;
                }
                if (!cut && code != 0)
                {
                    slot->state = _request_state_t::failed; // ls-files failed: `ran` says it
                    return;
                }
                if (cut || slot->output.length)
                {
                    _operation_answered(slot, operation_refusal_t::unmerged, "files are still unmerged: resolve each and stage it, then continue");
                    return;
                }
                bool emptiable = operation->named == operation_t::cherry_pick || operation->named == operation_t::revert || operation->named == operation_t::apply_mailbox;
                _operation_start(state, slot, emptiable ? _operation_stage_t::staged : _operation_stage_t::act);
                return;
            }
            case _operation_stage_t::staged:
                if (code == 0)
                {
                    _operation_answered(slot, operation_refusal_t::empty, "the resolution changed nothing: skip this step, or commit it empty");
                    return;
                }
                if (code != 1)
                {
                    slot->state = _request_state_t::failed;
                    return;
                }
                _operation_start(state, slot, _operation_stage_t::act);
                return;
            case _operation_stage_t::act:
            {
                slot->whole = false;
                operation_state_t before = operation->answer.after;
                if (!_operation_read(slot->allocator, slot->git_directory, slot->name_length, &operation->answer.after, slot->words, sizeof(slot->words), &slot->refused))
                {
                    slot->state = _request_state_t::failed; // the write ran; its state after could not be read
                    return;
                }
                if (code == 0)
                {
                    _operation_answered(slot, operation_refusal_t::none, nullptr);
                    return;
                }
                // Gone on and stopped at a later step: the same operation, another commit stopped at.
                const operation_state_t &after = operation->answer.after;
                bool stopped = operation->verb != _operation_verb_t::abort && after.operation == operation->named && after.incoming[0] && strcmp(after.incoming, before.incoming) != 0;
                _ran_words(slot->ran, words, sizeof(words));
                _operation_answered(slot, stopped ? operation_refusal_t::stopped : operation_refusal_t::failed, words);
                return;
            }
            }
        }

        // Under the lock: **an operation's request moved on**, as a sync's: its bytes gathered, and at a stage's end the
        // next started. A read is killable; the act is whole, and run on by a cancel.
        static void _checkout_stage_ended(git_context_t *state, _request_slot_t *slot, bool cut); // below
        static void _tree_stage_ended(git_context_t *state, _request_slot_t *slot, bool cut);     // ... and the tree writes'

        static void _operation_advance(git_context_t *state, _request_slot_t *slot)
        {
            if (slot->state != _request_state_t::running || !(slot->operation || slot->checkout || slot->tree) || !handle_is_valid(slot->child.handle))
            {
                return;
            }
            bool past = false;
            _drain(state->processes, slot->child, process::stream_t::output, &slot->output, slot->output_bound, &past, &slot->refused);
            _drain(state->processes, slot->child, process::stream_t::error, &slot->error, COMMAND_ERROR_BYTES, &slot->error_past, &slot->refused);
            if (slot->refused && !slot->whole)
            {
                process::release(state->processes, slot->child); // its words' room refused: no answer beside them
                slot->child = {};
                snprintf(slot->words, sizeof(slot->words), "the room for what git said was refused");
                slot->state = _request_state_t::failed;
                return;
            }
            process::exit_t ending = {};
            bool ended = process::at_end(state->processes, slot->child, process::stream_t::output) && process::at_end(state->processes, slot->child, process::stream_t::error) &&
                         process::exited(state->processes, slot->child, &ending);
            bool cut = past && !slot->whole; // ls-files past its bound has lines, which is all it is asked; the act only has its words cut
            if (!cut && !ended)
            {
                return;
            }
            process::release(state->processes, slot->child);
            slot->child = {};
            slot->ran.started = true;
            slot->ran.timed_out = ending.timed_out;
            slot->ran.stalled = ending.stalled;
            slot->ran.seconds = state->command_seconds;
            slot->ran.code = ended && !cut && !ending.signal && !ending.timed_out && !ending.stalled ? ending.code : -1;
            slot->ran.error = _terminated(slot->allocator, slot->error);
            slot->ran.error_length = slot->error.length;
            list_free(&slot->error);
            if (!slot->ran.error)
            {
                slot->refused = true;
                slot->ran.refused = true;
                slot->state = _request_state_t::failed;
                return;
            }
            if (slot->orphaned)
            {
                slot->whole = false;
                slot->state = _request_state_t::failed; // cancelled: nothing after it is started, and no one takes it
                return;
            }
            if (slot->kind == _request_kind_t::conflict_checkout)
            {
                _checkout_stage_ended(state, slot, cut);
                return;
            }
            if (slot->tree)
            {
                _tree_stage_ended(state, slot, cut);
                return;
            }
            _operation_stage_ended(state, slot, cut);
        }

        static request_t _operation_door(context_t context, repository_t repository, operation_t named, _operation_verb_t verb, bool *refused, const char *who)
        {
            _refused_none(refused);
            git_context_t *state = _context(context);
            const char *reason = !state                                                   ? "no such context"
                                 : named == operation_t::none                             ? "no operation named: status's `operation` says which is in progress"
                                 : (uint32_t)named > (uint32_t)operation_t::apply_mailbox ? "an operation that is no enumerator"
                                                                                          : nullptr;
            if (reason)
            {
                set_error("git::%s: %s", who, reason);
                return {};
            }
            lock(state->mutex);
            handle_t handle = {};
            char *root = nullptr;
            _request_slot_t *slot = nullptr;
            _repository_slot_t *found = pool_get(&state->repositories, repository.handle);
            if (found && !(found->stops && found->stops->trusted))
            {
                reason = "this repository is not trusted: an operation's write runs its hooks, and waits for its trust";
            }
            else
            {
                slot = _repository_request(state, repository, _request_kind_t::operation, COMMAND_OUTPUT_BYTES, &handle, &root, &reason);
            }
            bool held = false;
            if (slot)
            {
                _operation_slot_t *operation = (_operation_slot_t *)allocate_zeroed(state->allocator, sizeof(_operation_slot_t));
                if (operation)
                {
                    slot->operation = operation;
                    operation->verb = verb;
                    operation->named = named;
                    operation->stage = _operation_stage_t::unmerged;
                    slot->root = root ? _copied(state->allocator, string(root)) : string_t{};
                    slot->git_directory = string_duplicate(state->allocator, found->git_directory);
                    held = slot->root.data && slot->git_directory;
                }
            }
            unlock(state->mutex);
            if (!slot)
            {
                set_error("git::%s: %s", who, reason);
                return {};
            }
            const char *arguments[8] = {};
            _command_t command = _command_t::once;
            uint32_t count = held ? _operation_arguments(slot->operation, arguments, &command) : 0;
            return _started(state, handle, root, held, refused, arguments, count, who, {}, command);
        }

        request_t operation_abort(context_t context, repository_t repository, operation_t operation, bool *refused) { return _operation_door(context, repository, operation, _operation_verb_t::abort, refused, "operation_abort"); }

        request_t operation_continue(context_t context, repository_t repository, operation_t operation, bool *refused) { return _operation_door(context, repository, operation, _operation_verb_t::proceed, refused, "operation_continue"); }

        request_t operation_skip(context_t context, repository_t repository, operation_t operation, bool *refused) { return _operation_door(context, repository, operation, _operation_verb_t::skip, refused, "operation_skip"); }

        // ---- a conflicted file's side taken whole, or its markers made again ----

        static const char *const _CHECKOUT_SIDES[] = {"--ours", "--theirs", "-m"}; // by conflict_side_t

        // A stage's command into `arguments` (eight): -> how many; `*command` how it runs.
        static uint32_t _checkout_arguments(const _checkout_slot_t *checkout, const char **arguments, _command_t *command)
        {
            uint32_t count = 0;
            *command = _command_t::once;
            switch (checkout->stage)
            {
            case _checkout_stage_t::unmerged:
                arguments[count++] = "--no-optional-locks";
                arguments[count++] = "ls-files";
                arguments[count++] = "-u";
                arguments[count++] = "-z";
                break;
            case _checkout_stage_t::resolved:
                arguments[count++] = "--no-optional-locks";
                arguments[count++] = "ls-files";
                arguments[count++] = "--resolve-undo";
                arguments[count++] = "-z";
                break;
            case _checkout_stage_t::act:
                *command = _command_t::write;
                arguments[count++] = "--literal-pathspecs";
                arguments[count++] = "checkout";
                arguments[count++] = _CHECKOUT_SIDES[(uint32_t)checkout->side];
                arguments[count++] = "--pathspec-from-file=-";
                arguments[count++] = "--pathspec-file-nul";
                break;
            }
            return count;
        }

        // Under the lock: **the next stage started** in the request's root - the act with the paths on its input. A start
        // that fails ends the request in words.
        static void _checkout_start(git_context_t *state, _request_slot_t *slot, _checkout_stage_t stage)
        {
            _checkout_slot_t *checkout = slot->checkout;
            checkout->stage = stage;
            _ran_free(state, &slot->ran);
            list_clear(&slot->output);
            list_free(&slot->error);
            list_init(&slot->error, state->allocator, 256);
            slot->error_past = false;
            slot->whole = stage == _checkout_stage_t::act;
            const char *arguments[8] = {};
            _command_t command = _command_t::once;
            uint32_t count = _checkout_arguments(checkout, arguments, &command);
            uint32_t input_bytes = slot->whole ? checkout->paths.length : 0;
            int32_t system_error = 0;
            bool started = _start(state, slot->stops, slot->root.data, arguments, count, command, input_bytes, &slot->child, &system_error, &slot->refused);
            if (started && slot->whole)
            {
                // The paths, held whole by the process thread as git reads them: the input's bound is their length.
                bool write_refused = false;
                if (!process::write(state->processes, slot->child, checkout->paths, &write_refused))
                {
                    process::release(state->processes, slot->child); // nothing written yet: git has read no path
                    started = false;
                    system_error = EPIPE;
                    slot->refused = slot->refused || write_refused;
                }
                else
                {
                    process::close_input(state->processes, slot->child);
                }
            }
            if (!started)
            {
                slot->child = {};
                slot->whole = false;
                snprintf(slot->words, sizeof(slot->words), "%s%s", slot->refused ? "the room for its arguments was refused" : "git could not be started: ", slot->refused ? "" : strerror(system_error));
                slot->state = _request_state_t::failed;
            }
        }

        static void _checkout_answered(_request_slot_t *slot, checkout_refusal_t refusal, const char *words)
        {
            slot->checkout->answer.refusal = refusal;
            snprintf(slot->checkout->answer.words, sizeof(slot->checkout->answer.words), "%s", words ? words : "");
            slot->state = _request_state_t::parsed;
        }

        // Under the lock: a stage ended - `cut` a read past its bound - and the next decided. Every path is checked
        // before the write: never left to git, which replaces a path in no conflict from the index, exit 0.
        static void _checkout_stage_ended(git_context_t *state, _request_slot_t *slot, bool cut)
        {
            _checkout_slot_t *checkout = slot->checkout;
            int32_t code = slot->ran.code;
            if (checkout->stage != _checkout_stage_t::act && (cut || code != 0))
            {
                if (cut)
                {
                    snprintf(slot->words, sizeof(slot->words), "ls-files' records passed COMMAND_OUTPUT_BYTES (%u): nothing was checked, and nothing done", COMMAND_OUTPUT_BYTES);
                }
                slot->state = _request_state_t::failed; // a read past its bound or failed: no path can be shown in conflict
                return;
            }
            char words[sizeof(checkout->answer.words)];
            switch (checkout->stage)
            {
            case _checkout_stage_t::unmerged:
                if (checkout->side == conflict_side_t::markers)
                {
                    // ls-files -u's records kept while the resolve-undo read runs
                    list_clear(&checkout->unmerged);
                    if (slot->output.length && !list_resize(&checkout->unmerged, slot->output.length))
                    {
                        snprintf(slot->words, sizeof(slot->words), "the room for ls-files' records was refused");
                        slot->refused = true;
                        slot->state = _request_state_t::failed;
                        return;
                    }
                    if (slot->output.length)
                    {
                        memcpy(checkout->unmerged.data, slot->output.data, slot->output.length);
                    }
                    _checkout_start(state, slot, _checkout_stage_t::resolved);
                    return;
                }
                [[fallthrough]];
            case _checkout_stage_t::resolved:
            {
                bool markers = checkout->side == conflict_side_t::markers;
                string_t unmerged = markers ? string_t{checkout->unmerged.data, checkout->unmerged.length} : string_t{slot->output.data, slot->output.length};
                string_t resolved = markers ? string_t{slot->output.data, slot->output.length} : string_t{};
                checkout_refusal_t refusal = _checkout_check(unmerged, resolved, checkout->paths, checkout->path_count, checkout->side, words, sizeof(words));
                if (refusal != checkout_refusal_t::none)
                {
                    _checkout_answered(slot, refusal, words);
                    return;
                }
                _checkout_start(state, slot, _checkout_stage_t::act);
                return;
            }
            case _checkout_stage_t::act:
                slot->whole = false;
                if (code == 0)
                {
                    _checkout_answered(slot, checkout_refusal_t::none, nullptr);
                    return;
                }
                _ran_words(slot->ran, words, sizeof(words)); // the check and the write are two moments: git's answer
                _checkout_answered(slot, checkout_refusal_t::failed, words);
                return;
            }
        }

        request_t conflict_checkout(context_t context, repository_t repository, const string_t *paths, uint32_t path_count, conflict_side_t side, bool *refused)
        {
            _refused_none(refused);
            git_context_t *state = _context(context);
            const char *reason = !state                                                ? "no such context"
                                 : (uint32_t)side > (uint32_t)conflict_side_t::markers ? "a side that is no enumerator"
                                                                                       : nullptr;
            string_t input = {};
            if (!reason && !_pathspec_input(state, paths, path_count, &input, &reason))
            {
                input = {};
            }
            if (reason)
            {
                set_error("git::conflict_checkout: %s", reason);
                return {};
            }
            if (!input.data)
            {
                set_error("git::conflict_checkout: the room for its paths was refused");
                if (refused)
                {
                    *refused = true;
                }
                return {};
            }
            lock(state->mutex);
            handle_t handle = {};
            char *root = nullptr;
            _request_slot_t *slot = nullptr;
            _repository_slot_t *found = pool_get(&state->repositories, repository.handle);
            if (found && !(found->stops && found->stops->trusted))
            {
                reason = "this repository is not trusted: a checkout runs its filters and hooks, and waits for its trust";
            }
            else
            {
                slot = _repository_request(state, repository, _request_kind_t::conflict_checkout, COMMAND_OUTPUT_BYTES, &handle, &root, &reason);
            }
            bool held = false;
            if (slot)
            {
                _checkout_slot_t *checkout = (_checkout_slot_t *)allocate_zeroed(state->allocator, sizeof(_checkout_slot_t));
                if (checkout)
                {
                    slot->checkout = checkout;
                    checkout->side = side;
                    checkout->stage = _checkout_stage_t::unmerged;
                    checkout->paths = input; // the request's now
                    checkout->path_count = path_count;
                    list_init(&checkout->unmerged, state->allocator, 256);
                    input = {};
                    slot->root = root ? _copied(state->allocator, string(root)) : string_t{};
                    held = slot->root.data != nullptr;
                }
            }
            unlock(state->mutex);
            if (input.data)
            {
                free(state->allocator, (void *)input.data, input.length);
            }
            if (!slot)
            {
                set_error("git::conflict_checkout: %s", reason);
                return {};
            }
            const char *arguments[8] = {};
            _command_t command = _command_t::once;
            uint32_t count = held ? _checkout_arguments(slot->checkout, arguments, &command) : 0;
            return _started(state, handle, root, held, refused, arguments, count, "conflict_checkout", {}, command);
        }

        bool done(context_t context, request_t request)
        {
            git_context_t *state = _context(context);
            if (!state)
            {
                return false;
            }
            lock(state->mutex);
            _orphans_advance(state);
            _request_slot_t *slot = _held(state, request);
            if (slot)
            {
                _advance(state, slot);
            }
            bool answered = slot && (slot->state == _request_state_t::collected || slot->state == _request_state_t::parsed || slot->state == _request_state_t::failed);
            unlock(state->mutex);
            return answered;
        }

        bool wait(context_t context, request_t request, float64_t seconds)
        {
            git_context_t *state = _context(context);
            if (!state)
            {
                return false;
            }
            float64_t until = now() + seconds;
            for (;;)
            {
                lock(state->mutex);
                _orphans_advance(state);
                _request_slot_t *slot = _held(state, request);
                if (slot)
                {
                    _advance(state, slot);
                }
                _request_state_t where = slot ? slot->state : _request_state_t::failed;
                // What its answer waits on: its own command, or its repository's cat-file.
                process::process_t child = slot ? slot->child : process::process_t{};
                if (slot && slot->kind == _request_kind_t::blob)
                {
                    _repository_slot_t *repository = pool_get(&state->repositories, slot->repository.handle);
                    child = repository ? repository->batch.child : process::process_t{};
                }
                jobs::wait_group_t *group = slot ? &slot->group : nullptr;
                // A log whose unread commits fill its bound goes on only as parts are taken: waiting cannot end it.
                bool held = slot && slot->kind == _request_kind_t::log && slot->state == _request_state_t::running && slot->output.length >= slot->output_bound;
                unlock(state->mutex);
                if (!slot || held)
                {
                    return false;
                }
                if (where != _request_state_t::running && where != _request_state_t::parsing)
                {
                    return true;
                }
                float64_t left = until - now();
                if (left <= 0.0 || (where == _request_state_t::running && !handle_is_valid(child.handle)))
                {
                    return false;
                }
                if (where == _request_state_t::parsing)
                {
                    jobs::wait(state->jobs, group); // a parse is bounded by its output: this thread helps with it
                }
                else if (process::at_end(state->processes, child, process::stream_t::output) && process::at_end(state->processes, child, process::stream_t::error))
                {
                    process::wait(state->processes, child, left); // both streams over: its exit is next
                }
                else
                {
                    process::wait_output(state->processes, child, left); // a stall limit's kill ends its streams too
                }
            }
        }

        // **The answer taken**, of the kind asked: moved into `result` and the request let go, or false + error() in
        // words - and `*refused` where a room of its own was refused, the next ask whole. A request still
        // running stays.
        static bool _take(context_t context, request_t request, _request_kind_t kind, void *result, bool *refused)
        {
            _refused_none(refused);
            const char *who = _KIND_NAMES[(uint32_t)kind];
            git_context_t *state = _context(context);
            if (!state)
            {
                set_error("git::take: no such context");
                return false;
            }
            lock(state->mutex);
            _request_slot_t *slot = _held(state, request);
            if (slot)
            {
                _advance(state, slot);
            }
            bool kind_matches = slot && (slot->kind == kind || (kind == _request_kind_t::blob && slot->kind == _request_kind_t::checkout) || (kind == _request_kind_t::write && slot->tree)); // a tree write's yes
            if (!slot || !kind_matches || slot->state == _request_state_t::running || slot->state == _request_state_t::parsing)
            {
                const char *asked = slot ? _KIND_WORDS[(uint32_t)slot->kind] : "";
                unlock(state->mutex);
                if (!slot)
                {
                    set_error("git::take: no such request");
                }
                else if (!kind_matches)
                {
                    set_error("git::take: it asked for %s, not %s", asked, _KIND_WORDS[(uint32_t)kind]);
                }
                else
                {
                    set_error("git::take: its answer has not come yet");
                }
                return false;
            }
            if (slot->state == _request_state_t::collected)
            {
                slot->parsed = _parse(slot); // no jobs context: parsed here, on the caller's thread
                slot->state = slot->parsed ? _request_state_t::parsed : _request_state_t::failed;
            }
            bool answered = slot->state == _request_state_t::parsed;
            bool part_refused = false;
            char words[320];
            if (answered)
            {
                switch (kind)
                {
                case _request_kind_t::status:
                    *(status_t *)result = slot->status;
                    slot->status = {}; // the caller's now
                    break;
                case _request_kind_t::blob:
                case _request_kind_t::checkout:
                    *(blob_t *)result = slot->blob;
                    slot->blob = {};
                    break;
                case _request_kind_t::entry:
                    *(entry_t *)result = slot->entry;
                    slot->entry = {};
                    break;
                case _request_kind_t::changes:
                    *(changes_t *)result = slot->changes;
                    slot->changes = {};
                    break;
                case _request_kind_t::blame:
                    answered = _blame_part(&slot->blame, slot->output.data, slot->allocator, (blame_t *)result, slot->words, sizeof(slot->words), &part_refused); // the rest
                    ((blame_t *)result)->missing = slot->unborn;                                                                                                  // HEAD with no commit: nothing to blame
                    snprintf(words, sizeof(words), "%s", slot->words);
                    break;
                case _request_kind_t::log:
                    answered = _log_part(&slot->log, &slot->output, slot->allocator, 0, (log_t *)result, &part_refused); // the rest, however many
                    snprintf(words, sizeof(words), "%s", part_refused ? "the room for a part was refused" : "a part past what one allocation holds");
                    break;
                case _request_kind_t::refs:
                    *(refs_t *)result = slot->refs;
                    slot->refs = {};
                    break;
                case _request_kind_t::worktrees:
                    *(worktrees_t *)result = slot->worktrees;
                    slot->worktrees = {};
                    break;
                case _request_kind_t::write:
                    if (slot->tree)
                    {
                        // a tree write asked as a plain write: true for none, false and its words for any refusal
                        const _tree_slot_t *tree = slot->tree;
                        const char *refusal = slot->kind == _request_kind_t::switch_write && tree->switched.refusal != switch_refusal_t::none            ? tree->switched.words
                                              : slot->kind == _request_kind_t::stash_apply_write && tree->applied.refusal != stash_apply_refusal_t::none ? tree->applied.words
                                                                                                                                                         : nullptr;
                        if (refusal)
                        {
                            answered = false;
                            snprintf(words, sizeof(words), "%s", refusal[0] ? refusal : "git refused it");
                        }
                    }
                    break; // its answer is that it was done
                case _request_kind_t::switch_write:
                    *(switch_t *)result = slot->tree->switched;
                    break;
                case _request_kind_t::stash_push_write:
                    *(stash_made_t *)result = slot->tree->made;
                    break;
                case _request_kind_t::stash_apply_write:
                    *(stash_apply_t *)result = slot->tree->applied;
                    break;
                case _request_kind_t::ignore_sources:
                    *(ignore_sources_t *)result = slot->sources;
                    slot->sources = {};
                    break;
                case _request_kind_t::hunks:
                    *(hunks_t *)result = slot->hunks;
                    slot->hunks = {};
                    break;
                case _request_kind_t::stash_list:
                    *(stash_list_t *)result = slot->stashes;
                    slot->stashes = {};
                    break;
                case _request_kind_t::sync:
                    answered = _sync_answer(slot, (sync_t *)result);
                    part_refused = !answered;
                    snprintf(words, sizeof(words), "the room for its answer was refused");
                    break;
                case _request_kind_t::operation:
                    *(operation_answer_t *)result = slot->operation->answer;
                    break;
                case _request_kind_t::conflict_checkout:
                    *(conflict_checkout_t *)result = slot->checkout->answer;
                    break;
                case _request_kind_t::line_counts:
                    *(line_counts_t *)result = slot->counts;
                    slot->counts = {}; // the caller's now
                    break;
                case _request_kind_t::marker_sizes:
                    *(marker_sizes_t *)result = slot->markers;
                    slot->markers = {}; // the caller's now
                    break;
                }
            }
            else if (slot->refused)
            {
                snprintf(words, sizeof(words), "%s", slot->words[0] ? slot->words : "a room of its own was refused");
            }
            else if (slot->kind == _request_kind_t::checkout && slot->ran.too_much)
            {
                snprintf(words, sizeof(words), "%s passes blob_bytes (%u) as checkout writes it", slot->name.data, state->blob_bytes);
            }
            else if (slot->ran.code != 0)
            {
                _ran_words(slot->ran, words, sizeof(words));
            }
            else
            {
                snprintf(words, sizeof(words), "%s", slot->words);
            }
            bool room_refused = !answered && (slot->refused || part_refused);
            _request_free(state, request, slot);
            unlock(state->mutex);
            if (!answered)
            {
                set_error("git::%s: %s", who, words);
            }
            if (refused)
            {
                *refused = room_refused;
            }
            return answered;
        }

        bool take(context_t context, request_t request, status_t *status, bool *refused)
        {
            *status = {};
            return _take(context, request, _request_kind_t::status, status, refused);
        }

        bool take(context_t context, request_t request, blob_t *blob, bool *refused)
        {
            *blob = {};
            return _take(context, request, _request_kind_t::blob, blob, refused);
        }

        bool take(context_t context, request_t request, blame_t *blame, bool *refused)
        {
            *blame = {};
            return _take(context, request, _request_kind_t::blame, blame, refused);
        }

        // **A part of a streamed request's answer**: what has been read since the last part - a log's bytes let go once
        // its commits are copied out, so git can go on past the bound.
        static bool _take_part(context_t context, request_t request, _request_kind_t kind, void *result, bool *refused)
        {
            _refused_none(refused);
            git_context_t *state = _context(context);
            if (!state)
            {
                set_error("git::take_part: no such context");
                return false;
            }
            lock(state->mutex);
            _request_slot_t *slot = _held(state, request);
            if (slot)
            {
                _advance(state, slot);
            }
            char words[320] = {};
            bool given = false;
            bool room_refused = false;
            if (!slot || slot->kind != kind)
            {
                snprintf(words, sizeof(words), "%s", !slot ? "no such request" : kind == _request_kind_t::blame ? "it asked for no blame"
                                                                                                                : "it asked for no log");
            }
            else if (slot->state == _request_state_t::failed)
            {
                room_refused = slot->refused;
                if (slot->refused)
                {
                    snprintf(words, sizeof(words), "%s", slot->words[0] ? slot->words : "a room of its own was refused");
                }
                else if (slot->ran.code != 0)
                {
                    _ran_words(slot->ran, words, sizeof(words));
                }
                else
                {
                    snprintf(words, sizeof(words), "%s", slot->words);
                }
            }
            else if (kind == _request_kind_t::blame)
            {
                given = _blame_part(&slot->blame, slot->output.data, slot->allocator, (blame_t *)result, slot->words, sizeof(slot->words), &room_refused); // what has come since the last part
                snprintf(words, sizeof(words), "%s", slot->words);
            }
            else
            {
                // At most LOG_PART_COMMITS, their bytes let go as they are copied out: what is left waits for the next.
                given = _log_part(&slot->log, &slot->output, slot->allocator, LOG_PART_COMMITS, (log_t *)result, &room_refused);
                snprintf(words, sizeof(words), "%s", room_refused ? "the room for a part was refused" : "a part past what one allocation holds");
            }
            unlock(state->mutex);
            if (!given)
            {
                set_error("git::%s: %s", kind == _request_kind_t::blame ? "blame" : "log", words);
            }
            if (refused)
            {
                *refused = !given && room_refused;
            }
            return given;
        }

        bool take_part(context_t context, request_t request, blame_t *blame, bool *refused)
        {
            *blame = {};
            return _take_part(context, request, _request_kind_t::blame, blame, refused);
        }

        bool take_part(context_t context, request_t request, log_t *log, bool *refused)
        {
            *log = {};
            return _take_part(context, request, _request_kind_t::log, log, refused);
        }

        bool take(context_t context, request_t request, log_t *log, bool *refused)
        {
            *log = {};
            return _take(context, request, _request_kind_t::log, log, refused);
        }

        bool take(context_t context, request_t request, refs_t *refs, bool *refused)
        {
            *refs = {};
            return _take(context, request, _request_kind_t::refs, refs, refused);
        }

        bool take(context_t context, request_t request, worktrees_t *worktrees, bool *refused)
        {
            *worktrees = {};
            return _take(context, request, _request_kind_t::worktrees, worktrees, refused);
        }

        bool take(context_t context, request_t request, bool *refused) { return _take(context, request, _request_kind_t::write, nullptr, refused); }

        bool take(context_t context, request_t request, switch_t *answer, bool *refused)
        {
            *answer = {};
            return _take(context, request, _request_kind_t::switch_write, answer, refused);
        }

        bool take(context_t context, request_t request, stash_made_t *answer, bool *refused)
        {
            *answer = {};
            return _take(context, request, _request_kind_t::stash_push_write, answer, refused);
        }

        bool take(context_t context, request_t request, stash_apply_t *answer, bool *refused)
        {
            *answer = {};
            return _take(context, request, _request_kind_t::stash_apply_write, answer, refused);
        }

        bool take(context_t context, request_t request, ignore_sources_t *sources, bool *refused)
        {
            *sources = {};
            return _take(context, request, _request_kind_t::ignore_sources, sources, refused);
        }

        void close(ignore_sources_t *sources)
        {
            filesystem::free(&sources->exclude);
            filesystem::free(&sources->excludes_file);
            if (sources->_allocator && sources->_text)
            {
                free(sources->_allocator, sources->_text, sources->_text_bytes);
            }
            *sources = {};
        }

        uint32_t list_ignore_extras(const ignore_sources_t &sources, const filesystem::ignore_rules_t **extras)
        {
            extras[0] = &sources.exclude;       // info/exclude: git adds it last, and its last added outranks its first
            extras[1] = &sources.excludes_file; // core.excludesFile
            return 2;
        }

        bool take(context_t context, request_t request, hunks_t *hunks, bool *refused)
        {
            *hunks = {};
            return _take(context, request, _request_kind_t::hunks, hunks, refused);
        }

        bool take(context_t context, request_t request, sync_t *sync, bool *refused)
        {
            *sync = {};
            return _take(context, request, _request_kind_t::sync, sync, refused);
        }

        bool take(context_t context, request_t request, conflict_checkout_t *answer, bool *refused)
        {
            *answer = {};
            return _take(context, request, _request_kind_t::conflict_checkout, answer, refused);
        }

        bool take(context_t context, request_t request, operation_answer_t *answer, bool *refused)
        {
            *answer = {};
            return _take(context, request, _request_kind_t::operation, answer, refused);
        }

        bool take(context_t context, request_t request, stash_list_t *stashes, bool *refused)
        {
            *stashes = {};
            return _take(context, request, _request_kind_t::stash_list, stashes, refused);
        }

        bool take(context_t context, request_t request, changes_t *changes, bool *refused)
        {
            *changes = {};
            return _take(context, request, _request_kind_t::changes, changes, refused);
        }

        bool take(context_t context, request_t request, entry_t *entry, bool *refused)
        {
            *entry = {};
            return _take(context, request, _request_kind_t::entry, entry, refused);
        }

        void cancel(context_t context, request_t request)
        {
            git_context_t *state = _context(context);
            if (!state)
            {
                return;
            }
            lock(state->mutex);
            _request_slot_t *slot = _held(state, request);
            if (slot && slot->state == _request_state_t::parsing)
            {
                unlock(state->mutex);
                jobs::wait(state->jobs, &slot->group); // a worker writes its answer: let it finish first
                lock(state->mutex);
                slot = _held(state, request);
                if (slot)
                {
                    slot->state = slot->parsed ? _request_state_t::parsed : _request_state_t::failed;
                }
            }
            if (slot && _sync_network_running(slot))
            {
                // **The network part stopped, never killed half-way**: SIGTERM, on which git lets its locks and its
                // temporary pack go; a kill past the grace. Read on by done, wait and unfinished until it ends, then let go.
                slot->sync->stopped = true;
                process::stop(state->processes, slot->child, SYNC_STOP_GRACE_SECONDS);
                slot->orphaned = true;
                _orphans_advance(state);
            }
            else if (slot && slot->whole && slot->state == _request_state_t::running)
            {
                slot->orphaned = true; // never killed half-way: its answer dropped, git run on to its end and let go then
                _orphans_advance(state);
            }
            else if (slot)
            {
                _request_free(state, request, slot);
            }
            unlock(state->mutex);
        }

        uint32_t unfinished(context_t context, repository_t repository)
        {
            git_context_t *state = _context(context);
            if (!state)
            {
                return 0;
            }
            lock(state->mutex);
            _orphans_advance(state);
            uint32_t count = 0;
            for (uint32_t index = 0; index < state->requests.capacity; index++)
            {
                _request_slot_t *slot = &state->requests.items[index];
                if (slot->allocator && slot->whole && slot->state == _request_state_t::running && handle_equals(slot->owner.handle, repository.handle))
                {
                    _advance(state, slot); // read on, as done would: an unfinished one never blocks on its pipe
                    count += slot->state == _request_state_t::running ? 1u : 0u;
                }
            }
            unlock(state->mutex);
            return count;
        }

        uint32_t unfinished(context_t context)
        {
            git_context_t *state = _context(context);
            if (!state)
            {
                return 0;
            }
            lock(state->mutex);
            _orphans_advance(state);
            uint32_t count = 0;
            for (uint32_t index = 0; index < state->requests.capacity; index++)
            {
                _request_slot_t *slot = &state->requests.items[index];
                if (slot->allocator && slot->whole && slot->state == _request_state_t::running)
                {
                    _advance(state, slot); // read on, as done would: an unfinished one never blocks on its pipe
                    count += slot->state == _request_state_t::running ? 1u : 0u;
                }
            }
            unlock(state->mutex);
            return count;
        }

        void _requests_closed(git_context_t *state, repository_t repository)
        {
            for (uint32_t index = 0; index < state->requests.capacity; index++)
            {
                _request_slot_t *slot = &state->requests.items[index];
                // A blob through the cat-file is the batch's: _batch_free fails it with the same words.
                if (!slot->allocator || !handle_equals(slot->owner.handle, repository.handle) || slot->kind == _request_kind_t::blob || slot->state == _request_state_t::failed)
                {
                    continue;
                }
                handle_t handle = handle_make(index, state->requests.type, (uint32_t)atomic_load(&state->requests.generations[index]));
                if (slot->whole)
                {
                    // Never killed half-way: waited for to its end, with no bound; then its answer goes as any other's.
                    _whole_awaited(state, {handle});
                    slot = pool_get(&state->requests, handle);
                    if (!slot)
                    {
                        continue; // let go meanwhile
                    }
                    if (slot->orphaned)
                    {
                        _request_free(state, {handle}, slot); // no one holds its handle: nothing to fail in words
                        continue;
                    }
                }
                if (_sync_network_running(slot))
                {
                    // A sync's network part: stopped, and waited for at most the grace - never on the network unbounded.
                    _sync_stop_awaited(state, slot);
                    slot = pool_get(&state->requests, handle);
                    if (!slot)
                    {
                        continue; // let go meanwhile
                    }
                    if (slot->orphaned)
                    {
                        _request_free(state, {handle}, slot);
                        continue;
                    }
                }
                if (slot->state == _request_state_t::parsing)
                {
                    unlock(state->mutex);
                    jobs::wait(state->jobs, &slot->group); // a worker writes its answer: let it finish first, as cancel does
                    lock(state->mutex);
                    slot = _held(state, {handle});
                    if (!slot)
                    {
                        continue; // let go meanwhile
                    }
                }
                if (handle_is_valid(slot->child.handle))
                {
                    process::release(state->processes, slot->child); // killed with its group, and reaped
                    slot->child = {};
                }
                snprintf(slot->words, sizeof(slot->words), "its repository was closed");
                slot->refused = false;
                slot->ran.code = 0;                     // the words are the closing's, not git's
                slot->state = _request_state_t::failed; // an answer had and not taken is dropped with the request
            }
        }

        // Every request still held, let go - destroy's, its thread the only one left.
        void _requests_free(git_context_t *state)
        {
            // A whole write first waited for to its end, with no bound - never killed half-way (pyco_git.h's `unfinished`).
            lock(state->mutex);
            for (uint32_t index = 0; index < state->requests.capacity; index++)
            {
                if (state->requests.items[index].allocator && state->requests.items[index].whole)
                {
                    _whole_awaited(state, _slot_handle(state, index));
                }
            }
            // A sync's network part, cancelled or not: stopped and waited for at most the grace.
            for (uint32_t index = 0; index < state->requests.capacity; index++)
            {
                _request_slot_t *slot = &state->requests.items[index];
                if (slot->allocator && _sync_network_running(slot))
                {
                    _sync_stop_awaited(state, slot);
                }
            }
            unlock(state->mutex);
            for (uint32_t index = 0; index < state->requests.capacity; index++)
            {
                _request_slot_t *slot = &state->requests.items[index];
                if (!slot->allocator)
                {
                    continue;
                }
                if (slot->state == _request_state_t::parsing)
                {
                    jobs::wait(state->jobs, &slot->group);
                    slot->state = slot->parsed ? _request_state_t::parsed : _request_state_t::failed;
                }
                handle_t handle = handle_make(index, state->requests.type, (uint32_t)atomic_load(&state->requests.generations[index]));
                _request_free(state, {handle}, slot);
            }
        }

        void close(status_t *status)
        {
            if (status->_allocator)
            {
                free(status->_allocator, status->entries, sizeof(status_entry_t) * status->_entry_capacity);
                free(status->_allocator, status->_text, status->_text_bytes);
            }
            *status = {};
        }

        void close(blob_t *blob)
        {
            if (blob->_allocator && blob->_text)
            {
                free(blob->_allocator, blob->_text, blob->_text_bytes);
            }
            *blob = {};
        }

        void close(log_t *log)
        {
            if (log->_allocator && log->_text)
            {
                free(log->_allocator, log->_text, log->_text_bytes);
            }
            *log = {};
        }

        void close(refs_t *refs)
        {
            if (refs->_allocator)
            {
                free(refs->_allocator, refs->refs, sizeof(ref_t) * refs->_ref_capacity);
                free(refs->_allocator, refs->_text, refs->_text_bytes);
            }
            *refs = {};
        }

        void close(stash_list_t *stashes)
        {
            if (stashes->_allocator)
            {
                free(stashes->_allocator, stashes->entries, sizeof(stash_entry_t) * stashes->_entry_capacity);
                free(stashes->_allocator, stashes->_text, stashes->_text_bytes);
            }
            *stashes = {};
        }

        void close(hunks_t *hunks)
        {
            if (hunks->_allocator)
            {
                free(hunks->_allocator, hunks->hunks, sizeof(hunk_t) * hunks->_hunk_capacity);
                free(hunks->_allocator, hunks->_text, hunks->_text_bytes);
            }
            *hunks = {};
        }

        void close(worktrees_t *worktrees)
        {
            if (worktrees->_allocator)
            {
                free(worktrees->_allocator, worktrees->worktrees, sizeof(worktree_t) * worktrees->_worktree_capacity);
                free(worktrees->_allocator, worktrees->_text, worktrees->_text_bytes);
            }
            *worktrees = {};
        }

        void close(blame_t *blame)
        {
            if (blame->_allocator && blame->_text)
            {
                free(blame->_allocator, blame->_text, blame->_text_bytes);
            }
            *blame = {};
        }

        void close(line_counts_t *counts)
        {
            if (counts->_allocator)
            {
                free(counts->_allocator, counts->files, sizeof(line_count_t) * counts->_file_capacity);
                free(counts->_allocator, counts->_text, counts->_text_bytes);
            }
            *counts = {};
        }

        bool take(context_t context, request_t request, line_counts_t *counts, bool *refused)
        {
            *counts = {};
            return _take(context, request, _request_kind_t::line_counts, counts, refused);
        }

        void close(marker_sizes_t *sizes)
        {
            if (sizes->_allocator)
            {
                free(sizes->_allocator, sizes->sizes, sizeof(marker_size_t) * sizes->size_count);
                free(sizes->_allocator, sizes->_text, sizes->_text_bytes);
            }
            *sizes = {};
        }

        bool take(context_t context, request_t request, marker_sizes_t *sizes, bool *refused)
        {
            *sizes = {};
            return _take(context, request, _request_kind_t::marker_sizes, sizes, refused);
        }

        void close(changes_t *changes)
        {
            if (changes->_allocator)
            {
                free(changes->_allocator, changes->entries, sizeof(change_entry_t) * changes->_entry_capacity);
                free(changes->_allocator, changes->_text, changes->_text_bytes);
            }
            *changes = {};
        }

        void close(entry_t *entry)
        {
            if (entry->_allocator && entry->_text)
            {
                free(entry->_allocator, entry->_text, entry->_text_bytes);
            }
            *entry = {};
        }
    } // namespace git
} // namespace pyco
