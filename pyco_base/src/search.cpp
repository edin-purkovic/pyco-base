// search.cpp - find in files (pyco_base.h, filesystem::search_*): every file a walk reaches, searched on a jobs pool,
// its matches handed to the thread that opened the search in batches it polls.
//
// **A search is as fast as its pool, never its polls.** The opening thread pulls the walk without waiting and puts each
// file it takes on a shared queue; a slot - two a worker - is a runner job that takes the next file itself, searches it
// and puts its result on a shared finished ring, then takes the next, until the queue is empty, the bytes in flight or
// the finished results waiting are at their bound, or the search stops. The opening thread starts a runner for each
// idle slot when it polls, drains the finished ring and hands results over in batches. **The shared part** - the queue,
// the finished ring, `reserved`, the counts and the slots' `running` - is under one mutex, held only for a pop or a
// push: both rings are made at open, so nothing is allocated under it. A runner reads one file and searches it: sniffed
// through no link, read whole (at most `file_bytes`), decoded, and searched a window at a time so the cancel flag is
// read between windows and between matches. A result is the runner's until it is on the ring, the opening thread's
// after; it is freed after the batch that named it has been replaced.
//
// Every bound is said where it is reached: `file_count` stops the pull, `match_count` stops every job at its next
// match (an atomic count reserves each one), a refused room anywhere stops the search as `refused`. A search that
// stops closes its walk at once, so no reader goes on in a tree no one will be shown.

#include "internal.h"
#include <stdlib.h> // qsort: the overrides, by path
#include <string.h>

namespace pyco
{
    namespace filesystem
    {
        // A match as a job records it: offsets into the file's text, and its excerpt's bytes in the result's own list.
        struct _search_hit_t
        {
            uint32_t line, column, begin, end;
            uint32_t excerpt_at, excerpt_length; // in the result's `excerpts`
            uint32_t excerpt_begin, excerpt_end;
            bool cut_before, cut_after;
        };

        // One file's outcome: made by the opening thread when the file is handed out (or skipped there), filled by its
        // job, handed over in one batch or several, and freed after the batch that named it last.
        struct _search_result_t
        {
            char *path;
            uint32_t path_length;
            search_skip_t skipped;
            bool converted;
            bool searched; // its text was searched: what files_searched counts
            uint64_t size;
            list_t<_search_hit_t> hits;
            list_t<char> excerpts;
            uint32_t handed; // hits in batches so far
        };

        struct _search_slot_t
        {
            _search_state_t *state;
            bool running; // under the state's mutex: a runner job holds the slot - one at a time
            // The runner's, for the file it searches now.
            const char *path; // the result's, '\0'-terminated
            const search_override_t *override;
            _search_result_t *result;
            // A pattern's scratch: the slot's, made on the opening thread before the slot's first runner starts - a runner
            // is one job and holds its slot, so one scratch is never two jobs' - and freed at close.
            text::regex_scratch_t scratch;
            bool scratch_made;
        };

        // A file walked and waiting for a slot.
        struct _search_pending_t
        {
            char *path;
            uint32_t length;
            uint64_t size;
            const search_override_t *override;
        };

        struct _search_state_t
        {
            allocator_t *allocator;
            jobs::context_t jobs;
            jobs::wait_group_t group;
            char *root;
            size_t root_bytes; // its allocation: kept, since a root refused later is still zeros
            char *query;
            uint32_t query_length;
            bool ignore_case, whole_word;
            const text::regex_t *regex; // the caller's, read-only on every worker until close returns
            search_words_t words;
            text::word_query_t word_query; // its terms in `query`, read-only on every worker
            uint64_t file_steps;
            search_override_t *overrides; // sorted by path; each path and text in `override_block`
            uint32_t override_count;
            char *override_block;
            size_t override_block_bytes;
            uint64_t file_bytes;
            uint32_t file_count, match_count, excerpt_bytes;
            ignore_rules_t includes; // the description's lists, each one rule file of its own (directory "")
            ignore_rules_t excludes; // ... the walk's `excludes`, alive until close has closed the walk
            uint32_t include_count, exclude_count;

            walk_t walk;
            bool walk_open, walk_done;

            _search_slot_t *slots;
            uint32_t slot_count;
            uint64_t in_flight_limit; // SEARCH_IN_FLIGHT_BYTES, or a case's
            _search_hook_t hook;

            // **The shared part, under `mutex`**: each a fixed array of SEARCH_PENDING_FILES made at open.
            mutex_t mutex;
            _search_pending_t *queue; // walked files waiting for a runner, a ring: the opening thread pushes, a runner pops
            uint32_t queue_head, queue_count;
            _search_result_t **finished; // results with matches or a skip, a ring: a runner pushes, the opening thread drains
            uint32_t finished_head, finished_count;
            uint32_t reserved;        // files taken and their results not yet drained: a runner takes one only below the ring's size
            uint32_t running;         // runners running
            uint32_t in_flight_files; // files being searched, and their bytes reserved
            uint64_t in_flight_bytes;
            uint64_t most_in_flight; // for a case: the most reserved at once
            uint32_t files_searched, matches_total;

            _search_result_t **drained;       // the opening thread's: the finished ring copied out under the mutex
            list_t<_search_result_t *> ready; // finished, not yet handed over whole
            uint32_t ready_at;
            list_t<_search_result_t *> handed; // named by the last batch, whole: freed at the next call
            list_t<search_file_t> batch_files;
            list_t<search_match_t> batch_matches;

            atomic_int32_t cancelled;        // close's word to the jobs
            atomic_int32_t matches_reserved; // matches recorded or about to be, against `match_count`
            atomic_int32_t matches_reached;  // a job found one past `match_count`
            atomic_int32_t failed;           // a job's room refused: `failure` written before it is set
            atomic_int32_t halted;           // the opening thread stopped it short (matches, refused): no runner takes another file
            char failure[256];

            uint32_t files_walked;   // the opening thread's
            uint32_t files_left_out; // walked and selected by no include: not counted against file_count
            search_stop_t stopped;
            bool done_said;
        };

        // ---- on a worker --------------------------------------------------------------------------

        // A room refused on a worker: its words kept once - error() is the worker's own - and the search stopped.
        static void _search_fail(_search_state_t *state, const char *what)
        {
            if (atomic_compare_exchange(&state->failed, 0, 2))
            {
                snprintf(state->failure, sizeof(state->failure), "search: the room for %s was refused", what);
                atomic_store(&state->failed, 1); // the words written: the opening thread may read them
            }
        }

        static bool _search_stopping(_search_state_t *state)
        {
            return atomic_load(&state->cancelled) || atomic_load(&state->matches_reached) || atomic_load(&state->failed) || atomic_load(&state->halted);
        }

        static bool _continuation(uint8_t byte) { return (byte & 0xc0) == 0x80; }

        // The lines before `begin`, counted from where the last match left off, and the line's start: one pass over the
        // file's text whatever the matches.
        static void _search_lines_to(string_t text, uint32_t begin, uint32_t *line, uint32_t *line_start, uint32_t *counted_to)
        {
            uint32_t at = *counted_to;
            while (at < begin)
            {
                const char *newline = (const char *)memchr(text.data + at, '\n', begin - at);
                if (!newline)
                {
                    break;
                }
                at = (uint32_t)(newline - text.data) + 1;
                (*line)++;
                *line_start = at;
            }
            *counted_to = begin;
        }

        // One match recorded: reserved against `match_count` first, then its line, its column and its excerpt - the
        // line around it, at most `excerpt_bytes`, cut at code points. False where the search must stop: a cap reached
        // or a room refused.
        static bool _search_hit(_search_state_t *state, _search_result_t *result, string_t text, uint32_t begin, uint32_t end, uint32_t *line, uint32_t *line_start, uint32_t *counted_to)
        {
            if ((uint32_t)atomic_add(&state->matches_reserved, 1) >= state->match_count)
            {
                atomic_store(&state->matches_reached, 1);
                return false;
            }
            _search_lines_to(text, begin, line, line_start, counted_to);
            _search_hit_t hit = {};
            hit.line = *line;
            hit.column = begin - *line_start;
            hit.begin = begin;
            hit.end = end;
            // The excerpt: up to half its room before the match on its line, then on to the line's end or the room's.
            uint32_t room = state->excerpt_bytes;
            uint32_t match_length = end - begin;
            uint32_t before = match_length >= room ? 0 : (room - match_length) / 2;
            uint32_t excerpt_start = begin - minimum(begin - *line_start, before);
            while (excerpt_start < begin && _continuation((uint8_t)text.data[excerpt_start]))
            {
                excerpt_start++; // never half a sequence at its start
            }
            uint32_t limit = (uint32_t)minimum((uint64_t)text.length, (uint64_t)excerpt_start + room);
            const char *newline = (const char *)memchr(text.data + begin, '\n', limit - begin); // limit > begin: the room is past half before it
            uint32_t excerpt_end = newline ? (uint32_t)(newline - text.data) : limit;
            bool line_ends = newline || excerpt_end == text.length || text.data[excerpt_end] == '\n' ||
                             (text.data[excerpt_end] == '\r' && excerpt_end + 1 < text.length && text.data[excerpt_end + 1] == '\n');
            if (newline && excerpt_end > begin && text.data[excerpt_end - 1] == '\r')
            {
                excerpt_end--; // a "\r\n" line's ending is no part of it - never cut below the match's start
            }
            // **excerpt_begin <= excerpt_end <= the excerpt's length, always**: the excerpt ends at the match's first line's
            // end, at or past its start, so a match that begins on a line break lights nothing past the excerpt.
            if (!line_ends && _continuation((uint8_t)text.data[excerpt_end]))
            {
                // Never half a sequence at its end: the continuations kept and their lead let go too. Bytes that are no
                // UTF-8 stay as they are.
                uint32_t back = 0;
                while (back < 3 && excerpt_end - back > begin && _continuation((uint8_t)text.data[excerpt_end - back - 1]))
                {
                    back++;
                }
                if (excerpt_end - back > begin && (uint8_t)text.data[excerpt_end - back - 1] >= 0xc0)
                {
                    excerpt_end -= back + 1;
                }
            }
            hit.cut_before = excerpt_start > *line_start;
            hit.cut_after = !line_ends;
            hit.excerpt_at = result->excerpts.length;
            hit.excerpt_length = excerpt_end - excerpt_start;
            hit.excerpt_begin = begin - excerpt_start;
            hit.excerpt_end = minimum(end, excerpt_end) - excerpt_start;
            if (!list_reserve(&result->excerpts, result->excerpts.length + hit.excerpt_length) || !list_push(&result->hits, hit))
            {
                _search_fail(state, "a match");
                return false;
            }
            memcpy(result->excerpts.data + result->excerpts.length, text.data + excerpt_start, hit.excerpt_length);
            result->excerpts.length += hit.excerpt_length;
            return true;
        }

        // A literal through the text a window at a time - `text::find` with `to` a needle short of the next window, so a
        // match that begins inside it is its own, the editor's walk - the cancel and the caps read between windows and
        // between matches.
        static void _search_literal(_search_state_t *state, _search_result_t *result, string_t text)
        {
            string_t needle = {state->query, state->query_length};
            text::find_options_t options = {};
            options.ignore_case = state->ignore_case;
            options.whole_word = state->whole_word;
            uint32_t line = 0;
            uint32_t line_start = 0;
            uint32_t counted_to = 0;
            uint32_t from = 0;
            for (uint64_t window = 0; window < text.length && !_search_stopping(state); window += SEARCH_WINDOW_BYTES)
            {
                uint32_t window_end = (uint32_t)minimum((uint64_t)text.length, window + SEARCH_WINDOW_BYTES);
                options.starts_before = window_end;
                options.to = (uint32_t)minimum((uint64_t)text.length, (uint64_t)window_end + needle.length - 1);
                uint32_t at = 0;
                while (from < window_end && !_search_stopping(state) && text::find(text, needle, from, options, &at))
                {
                    if (!_search_hit(state, result, text, at, at + needle.length, &line, &line_start, &counted_to))
                    {
                        return;
                    }
                    from = at + needle.length;
                }
                from = maximum(from, window_end);
            }
        }

        // Where the next code point after `offset` begins, at most the text's end + 1: what an empty match steps over.
        static uint32_t _search_after(string_t text, uint32_t offset)
        {
            if (offset >= text.length)
            {
                return offset + 1;
            }
            uint8_t lead = (uint8_t)text.data[offset];
            uint32_t length = lead < 0xc0 ? 1 : (lead < 0xe0 ? 2 : (lead < 0xf0 ? 3 : 4));
            uint32_t end = offset + 1;
            while (end < text.length && end < offset + length && _continuation((uint8_t)text.data[end]))
            {
                end++; // a sequence cut short is a code point of its bytes, as `decode` reads it
            }
            return end;
        }

        // **A pattern through the text, in steps**: one paused search a match - `regex_search_begin`, then
        // `regex_search_step` with SEARCH_STEP_ALLOWANCE until it answers - so the file is read once whatever the
        // pattern, and the cancel and the caps are read between steps: close waits for one step, never a file's work.
        // The steps a file takes are added up against `file_steps`; past it the file is `too_slow`, its matches so far
        // listed. A match found, the next search begins at its end, a code point on from an empty one. **An empty match
        // is not listed** - it shows nothing - but it moves the search on as one does.
        static void _search_pattern(_search_state_t *state, _search_slot_t *slot, _search_result_t *result, string_t text)
        {
            const text::regex_t &regex = *state->regex;
            text::find_options_t options = {};
            uint32_t line = 0;
            uint32_t line_start = 0;
            uint32_t counted_to = 0;
            uint32_t from = 0;
            uint64_t steps = 0;
            while (from <= text.length && !_search_stopping(state))
            {
                if (!text::regex_search_begin(regex, &slot->scratch, from, options))
                {
                    _search_fail(state, "a pattern's search"); // begin refuses only what the search never asks
                    return;
                }
                text::regex_match_t match = {};
                text::regex_search_state_t answer = text::regex_search_state_t::paused;
                while (answer == text::regex_search_state_t::paused)
                {
                    if (_search_stopping(state))
                    {
                        return;
                    }
                    bool cancelled_before = atomic_load(&state->cancelled) != 0;
                    answer = text::regex_search_step(regex, &slot->scratch, text, SEARCH_STEP_ALLOWANCE, &match);
                    if (state->hook.step)
                    {
                        state->hook.step(state->hook.user_data, slot->scratch.steps, cancelled_before, atomic_load(&state->cancelled) != 0);
                    }
                    steps += slot->scratch.steps;
                    if (steps > state->file_steps)
                    {
                        result->skipped = search_skip_t::too_slow; // its matches so far listed with it
                        return;
                    }
                }
                if (answer == text::regex_search_state_t::none)
                {
                    return;
                }
                if (match.end > match.begin && !_search_hit(state, result, text, match.begin, match.end, &line, &line_start, &counted_to))
                {
                    return;
                }
                from = match.end > match.begin ? match.end : _search_after(text, match.end);
            }
        }

        // **The query's terms in words, in steps** (text::word_search_step): the search passes the file once, its steps
        // added up against `file_steps` as a pattern's are - past it the file is `too_slow`, its matches so far listed -
        // and the cancel and the caps read between steps.
        static void _search_words(_search_state_t *state, _search_result_t *result, string_t text)
        {
            text::word_search_t search = {};
            text::word_search_begin(&search, state->words == search_words_t::line ? text::word_scope_t::line : text::word_scope_t::identifier, 0);
            uint32_t line = 0;
            uint32_t line_start = 0;
            uint32_t counted_to = 0;
            while (!_search_stopping(state))
            {
                bool cancelled_before = atomic_load(&state->cancelled) != 0;
                uint64_t before = search.steps;
                uint32_t begin = 0;
                uint32_t end = 0;
                text::word_search_state_t answer = text::word_search_step(state->word_query, &search, text, SEARCH_STEP_ALLOWANCE, &begin, &end);
                if (state->hook.step)
                {
                    state->hook.step(state->hook.user_data, search.steps - before, cancelled_before, atomic_load(&state->cancelled) != 0);
                }
                if (search.steps > state->file_steps)
                {
                    result->skipped = search_skip_t::too_slow; // its matches so far listed with it
                    return;
                }
                if (answer == text::word_search_state_t::none)
                {
                    return;
                }
                if (answer == text::word_search_state_t::found && !_search_hit(state, result, text, begin, end, &line, &line_start, &counted_to))
                {
                    return;
                }
            }
        }

        // A file's text, by what the search looks for.
        static void _search_text(_search_state_t *state, _search_slot_t *slot, _search_result_t *result, string_t text)
        {
            if (state->regex)
            {
                _search_pattern(state, slot, result, text);
            }
            else if (state->words != search_words_t::off)
            {
                _search_words(state, result, text);
            }
            else
            {
                _search_literal(state, result, text);
            }
        }

        // Why a read did not read, as a skip: a fact of the tree is listed, a refused room stops the search.
        static void _search_unread(_search_state_t *state, _search_result_t *result, read_failure_t failure, bool whole)
        {
            switch (failure)
            {
            case read_failure_t::link:
                result->skipped = search_skip_t::link;
                return;
            case read_failure_t::too_large:
                result->skipped = whole ? search_skip_t::changed : search_skip_t::too_large; // the whole read's maximum is the size the head saw
                return;
            case read_failure_t::refused_room:
                result->skipped = search_skip_t::unreadable;
                _search_fail(state, "a file's bytes");
                return;
            case read_failure_t::none:
            case read_failure_t::missing:
            case read_failure_t::not_regular:
            case read_failure_t::denied:
            case read_failure_t::bad_name:
            case read_failure_t::failed:
                result->skipped = search_skip_t::unreadable;
                return;
            }
            result->skipped = search_skip_t::unreadable;
        }

        // One file: an override's text, or the file sniffed through no link, read whole and decoded - then searched.
        static void _search_file(_search_state_t *state, _search_slot_t *slot)
        {
            _search_result_t *result = slot->result;
            if (_search_stopping(state))
            {
                return;
            }
            if (slot->override)
            {
                result->size = slot->override->text.length;
                result->searched = true;
                _search_text(state, slot, result, slot->override->text);
                return;
            }
            void *head = nullptr;
            size_t head_size = 0;
            uint64_t file_size = 0;
            read_failure_t failure = read_failure_t::none;
            if (!read_beneath_head(state->allocator, state->root, slot->path, text::TEXT_SNIFF_BYTES, &head, &head_size, &file_size, &failure))
            {
                _search_unread(state, result, failure, false);
                return;
            }
            void *data = head;
            size_t size = head_size;
            bool binary = text::detect_encoding(head, head_size) == text::text_encoding_t::binary;
            if (binary || file_size > state->file_bytes)
            {
                result->skipped = binary ? search_skip_t::binary : search_skip_t::too_large;
                result->size = file_size;
                free(state->allocator, head, head_size + 1);
                return;
            }
            if (file_size > head_size)
            {
                free(state->allocator, head, head_size + 1); // the head was cut: the whole file, at most the size it had
                data = nullptr;
                size = 0;
                if (!read_beneath(state->allocator, state->root, slot->path, &data, &size, file_size, &failure))
                {
                    _search_unread(state, result, failure, true);
                    return;
                }
            }
            text::decoded_text_t decoded = {};
            if (!text::decode_text(data, size, state->allocator, &decoded))
            {
                free(state->allocator, data, size + 1);
                _search_fail(state, "a file's text"); // its UTF-8 past what a string holds, or its room
                return;
            }
            if (decoded.encoding == text::text_encoding_t::binary)
            {
                result->skipped = search_skip_t::binary;
                result->size = size;
            }
            else
            {
                result->converted = decoded.converted;
                result->size = decoded.text.length;
                result->searched = true;
                _search_text(state, slot, result, decoded.text);
            }
            text::decoded_text_free(&decoded);
            free(state->allocator, data, size + 1);
        }

        static void _search_result_free(_search_state_t *state, _search_result_t *result);

        // A walked file's result, taking its path as its own: null where its room was refused (the path then still the
        // caller's).
        static _search_result_t *_search_result_adopt(_search_state_t *state, char *path, uint32_t length)
        {
            _search_result_t *result = allocate_array<_search_result_t>(state->allocator, 1);
            if (!result)
            {
                return nullptr;
            }
            result->path = path;
            result->path_length = length;
            list_init(&result->hits, state->allocator);
            list_init(&result->excerpts, state->allocator);
            return result;
        }

        // **A runner: one slot's job** (a slot, not a worker: worker_index 0 is every thread outside the pool). It takes the
        // next waiting file, searches it and puts its result where the opening thread drains it, then takes the next -
        // never waiting for a poll - until the queue is empty, the next file's bytes do not fit beside those in flight
        // (the first always fits), the results waiting reach the ring's size, or the search stops. The mutex is held for
        // a pop or a push alone; nothing is allocated or read under it.
        static void _search_runner(void *user_data, uint32_t worker_index)
        {
            PYCO_UNUSED(worker_index); // a slot is the job's state, never a worker's
            _search_slot_t *slot = (_search_slot_t *)user_data;
            _search_state_t *state = slot->state;
            lock(state->mutex);
            while (!_search_stopping(state) && state->queue_count && state->reserved < SEARCH_PENDING_FILES)
            {
                _search_pending_t *next = &state->queue[state->queue_head];
                uint64_t reserve = next->override ? 0 : minimum(next->size, state->file_bytes) * 5 / 2;
                if (state->in_flight_files && state->in_flight_bytes + reserve > state->in_flight_limit)
                {
                    break; // the bytes in flight at their bound: a runner holding some goes on; this one waits for a poll
                }
                _search_pending_t pending = *next;
                *next = {};
                state->queue_head = (state->queue_head + 1) % SEARCH_PENDING_FILES;
                state->queue_count--;
                state->in_flight_files++;
                state->in_flight_bytes += reserve;
                state->most_in_flight = maximum(state->most_in_flight, state->in_flight_bytes);
                state->reserved++;
                unlock(state->mutex);

                _search_result_t *result = _search_result_adopt(state, pending.path, pending.length);
                if (!result)
                {
                    free(state->allocator, pending.path, (size_t)pending.length + 1);
                    _search_fail(state, "a file's result");
                }
                else
                {
                    slot->path = result->path;
                    slot->override = pending.override;
                    slot->result = result;
                    _search_file(state, slot);
                    slot->result = nullptr;
                }
                bool keep = result && (result->hits.length || result->skipped != search_skip_t::none);

                lock(state->mutex);
                state->in_flight_files--;
                state->in_flight_bytes -= reserve;
                if (result)
                {
                    state->files_searched += result->searched && result->skipped == search_skip_t::none ? 1 : 0; // a file a stop reached before its read is not counted
                    state->matches_total += result->hits.length;
                }
                if (keep)
                {
                    state->finished[(state->finished_head + state->finished_count) % SEARCH_PENDING_FILES] = result; // its place reserved when it was taken
                    state->finished_count++;
                }
                else
                {
                    state->reserved--;
                    if (result)
                    {
                        unlock(state->mutex);
                        _search_result_free(state, result); // a file searched with nothing to show: let go here
                        lock(state->mutex);
                    }
                }
            }
            slot->running = false;
            state->running--;
            unlock(state->mutex);
        }

        // ---- on the opening thread ------------------------------------------------------------------

        static void _search_result_free(_search_state_t *state, _search_result_t *result)
        {
            if (!result)
            {
                return;
            }
            list_free(&result->hits);
            list_free(&result->excerpts);
            free(state->allocator, result->path, result->path_length + 1);
            free(state->allocator, result, sizeof(*result));
        }

        static _search_result_t *_search_result_make(_search_state_t *state, string_t path)
        {
            _search_result_t *result = allocate_array<_search_result_t>(state->allocator, 1);
            char *copy = result ? allocate_array<char>(state->allocator, (size_t)path.length + 1) : nullptr;
            if (!result || !copy)
            {
                if (result)
                {
                    free(state->allocator, result, sizeof(*result));
                }
                return nullptr;
            }
            memcpy(copy, path.data, path.length);
            result->path = copy;
            result->path_length = path.length;
            list_init(&result->hits, state->allocator);
            list_init(&result->excerpts, state->allocator);
            return result;
        }

        // The search ends short of the tree: said once, and its walk closed now - the opening thread waits for the
        // directories being read, at most WALK_DIRECTORIES_IN_FLIGHT - so nothing reads on behind a search that stopped.
        static void _search_stop(_search_state_t *state, search_stop_t why, const char *words)
        {
            if (state->stopped == search_stop_t::none)
            {
                state->stopped = why;
                set_error("%s", words);
            }
            if (why == search_stop_t::matches || why == search_stop_t::refused)
            {
                atomic_store(&state->halted, 1); // no runner takes another file; `files` lets those walked be searched
            }
            if (state->walk_open)
            {
                close(&state->walk);
                state->walk_open = false;
            }
        }

        static int _search_override_compare(const void *first, const void *second)
        {
            string_t a = ((const search_override_t *)first)->path;
            string_t b = ((const search_override_t *)second)->path;
            int order = memcmp(a.data, b.data, minimum(a.length, b.length));
            return order ? order : (a.length < b.length ? -1 : (a.length > b.length ? 1 : 0));
        }

        static const search_override_t *_search_override_of(const _search_state_t *state, string_t path)
        {
            uint32_t low = 0;
            uint32_t high = state->override_count;
            while (low < high)
            {
                uint32_t middle = low + (high - low) / 2;
                search_override_t key = {path, {}};
                int order = _search_override_compare(&state->overrides[middle], &key);
                if (order == 0)
                {
                    return &state->overrides[middle];
                }
                low = order < 0 ? middle + 1 : low;
                high = order < 0 ? high : middle;
            }
            return nullptr;
        }

        // A file the walk gave: skipped here past `file_bytes` by its size - no job, no read - or waiting for a slot.
        static bool _search_walked(_search_state_t *state, const walk_entry_t &entry)
        {
            const search_override_t *override = _search_override_of(state, entry.path);
            uint64_t size = override ? override->text.length : entry.size;
            if (size > state->file_bytes)
            {
                _search_result_t *result = _search_result_make(state, entry.path);
                if (!result || !list_push(&state->ready, result))
                {
                    _search_result_free(state, result);
                    return false;
                }
                result->skipped = search_skip_t::too_large;
                result->size = size;
                return true;
            }
            _search_pending_t pending = {};
            pending.path = allocate_array<char>(state->allocator, (size_t)entry.path.length + 1);
            if (!pending.path)
            {
                return false;
            }
            memcpy(pending.path, entry.path.data, entry.path.length);
            pending.length = entry.path.length;
            pending.size = size;
            pending.override = override;
            lock(state->mutex);
            state->queue[(state->queue_head + state->queue_count) % SEARCH_PENDING_FILES] = pending; // its place counted by the pull
            state->queue_count++;
            unlock(state->mutex);
            return true;
        }

        // The walk pulled without waiting: at most SEARCH_BATCH_ENTRIES a call, and none while SEARCH_PENDING_FILES wait. The
        // queue's room is counted once: only this thread pushes, so it can only grow while the pull goes on.
        static void _search_pull(_search_state_t *state)
        {
            lock(state->mutex);
            uint32_t room = SEARCH_PENDING_FILES - state->queue_count;
            unlock(state->mutex);
            for (uint32_t pulled = 0; state->walk_open && !state->walk_done && pulled < SEARCH_BATCH_ENTRIES && room; pulled++)
            {
                walk_entry_t entry = {};
                walk_state_t answer = next(&state->walk, &entry, false);
                if (answer == walk_state_t::pending)
                {
                    return;
                }
                if (answer == walk_state_t::done)
                {
                    state->walk_done = true;
                    return;
                }
                if (answer == walk_state_t::failed)
                {
                    char words[256];
                    snprintf(words, sizeof(words), "search: the walk stopped: %s", error());
                    _search_stop(state, search_stop_t::refused, words);
                    return;
                }
                if (entry.kind != path_kind_t::file || entry.is_link)
                {
                    continue; // a directory is the walk's; a link is never read through
                }
                if (state->include_count)
                {
                    // Asked as the walk asks its rules - every directory above first, so a directory selected takes all
                    // under it - of the composed path. A file no include selects is left out, before the cap: file_count
                    // counts the files taken.
                    const ignore_rules_t *const includes[] = {&state->includes};
                    ignore_match_t selected = match(includes, 1, entry.composed.length ? entry.composed : entry.path, false);
                    if (selected.refused)
                    {
                        _search_stop(state, search_stop_t::refused, "search: the room to ask the includes was refused");
                        return;
                    }
                    if (selected.verdict != ignore_verdict_t::ignored)
                    {
                        state->files_left_out += state->files_left_out < UINT32_MAX ? 1 : 0;
                        continue;
                    }
                }
                if (state->files_walked >= state->file_count)
                {
                    char words[128];
                    snprintf(words, sizeof(words), "search: stopped at %u files walked (file_count)", state->file_count);
                    _search_stop(state, search_stop_t::files, words);
                    return;
                }
                state->files_walked++;
                const search_override_t *override = _search_override_of(state, entry.path);
                room -= (override ? override->text.length : entry.size) > state->file_bytes ? 0 : 1; // a file past file_bytes is listed here, never queued
                if (!_search_walked(state, entry))
                {
                    _search_stop(state, search_stop_t::refused, "search: the room for a walked file was refused");
                    return;
                }
            }
        }

        // **A runner started for each idle slot** while files wait - a pattern's scratch made first, on this thread. One that
        // ended for an empty queue is started again here, the one place files are added: both are asked under the mutex, so
        // no file waits with no runner to take it. A full pool queue is tried again at the next call.
        static void _search_dispatch(_search_state_t *state)
        {
            for (uint32_t index = 0; index < state->slot_count && !_search_stopping(state); index++)
            {
                _search_slot_t *slot = &state->slots[index];
                lock(state->mutex);
                bool start = !slot->running && state->queue_count > state->running && state->reserved < SEARCH_PENDING_FILES;
                unlock(state->mutex);
                if (!start)
                {
                    continue;
                }
                if (state->regex && !slot->scratch_made)
                {
                    if (!text::regex_scratch_make(*state->regex, state->allocator, &slot->scratch))
                    {
                        _search_stop(state, search_stop_t::refused, "search: the room for a pattern's scratch was refused"); // never a job run without one
                        return;
                    }
                    slot->scratch_made = true;
                }
                slot->state = state;
                lock(state->mutex);
                slot->running = true;
                state->running++;
                unlock(state->mutex);
                if (!jobs::run(state->jobs, {_search_runner, slot}, &state->group))
                {
                    lock(state->mutex);
                    slot->running = false;
                    state->running--;
                    unlock(state->mutex);
                    return; // the pool's queue is full: tried again at the next call
                }
            }
        }

        // The finished ring drained: each result waits in `ready` to be handed over. The ring's places are given back.
        static void _search_collect(_search_state_t *state)
        {
            lock(state->mutex);
            uint32_t count = state->finished_count;
            for (uint32_t index = 0; index < count; index++)
            {
                state->drained[index] = state->finished[(state->finished_head + index) % SEARCH_PENDING_FILES];
            }
            state->finished_head = (state->finished_head + count) % SEARCH_PENDING_FILES;
            state->finished_count = 0;
            state->reserved -= count;
            unlock(state->mutex);
            for (uint32_t index = 0; index < count; index++)
            {
                _search_result_t *result = state->drained[index];
                if (!list_push(&state->ready, result))
                {
                    _search_result_free(state, result);
                    _search_stop(state, search_stop_t::refused, "search: the room for a finished file was refused");
                }
            }
            if (atomic_load(&state->failed) == 1)
            {
                _search_stop(state, search_stop_t::refused, state->failure);
            }
            if (atomic_load(&state->matches_reached))
            {
                char words[128];
                snprintf(words, sizeof(words), "search: stopped at %u matches (match_count)", state->match_count);
                _search_stop(state, search_stop_t::matches, words);
            }
        }

        // What finished, handed over: whole files while the batch has room, a file with more matches than it has split
        // across batches. False where the batch's own room was refused.
        static bool _search_hand_over(_search_state_t *state)
        {
            while (state->ready_at < state->ready.length && state->batch_files.length < SEARCH_BATCH_FILES)
            {
                _search_result_t *result = state->ready.data[state->ready_at];
                uint32_t room = SEARCH_BATCH_MATCHES - state->batch_matches.length;
                uint32_t taken = minimum(result->hits.length - result->handed, room);
                if (taken == 0 && result->handed < result->hits.length)
                {
                    break; // the batch's matches are full: the file's rest - a too_slow one's too - in the next
                }
                search_file_t file = {};
                file.path = {result->path, result->path_length};
                file.match_count = taken;
                file.skipped = result->skipped;
                file.converted = result->converted;
                file.size = result->size;
                // Every room the file needs asked first - its file entry, its matches, and its place among the handed - so a
                // refusal leaves it whole at `ready_at`, never taken with nothing left to hand over.
                if (!list_reserve(&state->handed, state->handed.length + 1) || !list_push(&state->batch_files, file) || !list_reserve(&state->batch_matches, state->batch_matches.length + taken))
                {
                    return false;
                }
                for (uint32_t index = 0; index < taken; index++)
                {
                    const _search_hit_t &hit = result->hits.data[result->handed + index];
                    search_match_t &match = list_push_reserved(&state->batch_matches);
                    match = {};
                    match.file = state->batch_files.length - 1;
                    match.line = hit.line;
                    match.column = hit.column;
                    match.begin = hit.begin;
                    match.end = hit.end;
                    match.excerpt = {result->excerpts.data + hit.excerpt_at, hit.excerpt_length};
                    match.excerpt_begin = hit.excerpt_begin;
                    match.excerpt_end = hit.excerpt_end;
                    match.cut_before = hit.cut_before;
                    match.cut_after = hit.cut_after;
                }
                result->handed += taken;
                if (result->handed < result->hits.length)
                {
                    break; // the rest in the next batch: the result stays, named by this one
                }
                list_push_reserved(&state->handed) = result; // its room asked above
                state->ready_at++;
            }
            if (state->ready_at == state->ready.length)
            {
                list_clear(&state->ready);
                state->ready_at = 0;
            }
            return true;
        }

        static void _search_free(_search_state_t *state)
        {
            for (uint32_t index = 0; state->queue && index < state->queue_count; index++)
            {
                const _search_pending_t &pending = state->queue[(state->queue_head + index) % SEARCH_PENDING_FILES];
                free(state->allocator, pending.path, (size_t)pending.length + 1);
            }
            for (uint32_t index = 0; state->finished && index < state->finished_count; index++)
            {
                _search_result_free(state, state->finished[(state->finished_head + index) % SEARCH_PENDING_FILES]);
            }
            if (state->queue)
            {
                free(state->allocator, state->queue, sizeof(_search_pending_t) * SEARCH_PENDING_FILES);
            }
            if (state->finished)
            {
                free(state->allocator, state->finished, sizeof(_search_result_t *) * SEARCH_PENDING_FILES);
            }
            if (state->drained)
            {
                free(state->allocator, state->drained, sizeof(_search_result_t *) * SEARCH_PENDING_FILES);
            }
            if (state->mutex._sdl)
            {
                destroy(state->mutex);
            }
            for (uint32_t index = state->ready_at; index < state->ready.length; index++)
            {
                _search_result_free(state, state->ready.data[index]);
            }
            list_free(&state->ready);
            for (uint32_t index = 0; index < state->handed.length; index++)
            {
                _search_result_free(state, state->handed.data[index]);
            }
            list_free(&state->handed);
            list_free(&state->batch_files);
            list_free(&state->batch_matches);
            for (uint32_t index = 0; state->slots && index < state->slot_count; index++)
            {
                if (state->slots[index].scratch_made)
                {
                    text::regex_scratch_free(&state->slots[index].scratch);
                }
            }
            if (state->slots)
            {
                free(state->allocator, state->slots, sizeof(_search_slot_t) * state->slot_count);
            }
            if (state->override_block)
            {
                free(state->allocator, state->override_block, state->override_block_bytes);
            }
            free(&state->includes); // the walk that asked the excludes is closed by now
            free(&state->excludes);
            if (state->query)
            {
                free(state->allocator, state->query, (size_t)state->query_length + 1);
            }
            if (state->root)
            {
                free(state->allocator, state->root, state->root_bytes);
            }
            free(state->allocator, state, sizeof(*state));
        }

        // ---- the globs --------------------------------------------------------------------------

        static_assert(SEARCH_GLOB_BYTES < IGNORE_MAXIMUM_BYTES, "a glob list must be read as a rule file");

        // Why a list cannot be taken as it is given, or null: its bounds, and each entry one rule that can match a walked
        // path - no line break (it would be two rules), not empty or a comment, no `.`, `..` or empty component (a walked
        // path holds none: `./src` would find nothing). What the matcher alone knows is asked after the parse.
        static const char *_search_glob_reason(const string_t *list, uint32_t count, uint32_t *at)
        {
            *at = 0;
            if (count && !list)
            {
                return "counted and none given";
            }
            if (count > SEARCH_GLOB_PATTERNS)
            {
                return "past SEARCH_GLOB_PATTERNS entries";
            }
            uint64_t bytes = 0;
            for (uint32_t index = 0; index < count; index++)
            {
                *at = index;
                string_t pattern = list[index];
                bytes += (uint64_t)pattern.length + 1;
                if (bytes > SEARCH_GLOB_BYTES)
                {
                    return "past SEARCH_GLOB_BYTES with its line breaks";
                }
                if (!pattern.length)
                {
                    return "empty: no rule";
                }
                if (pattern.data[0] == '#')
                {
                    return "a comment, no rule (`\\#` for a name that starts with one)";
                }
                if (memchr(pattern.data, '\n', pattern.length) || memchr(pattern.data, '\r', pattern.length) || memchr(pattern.data, 0, pattern.length))
                {
                    return "a line break or a NUL inside it";
                }
                // its components, past a leading '!', one leading '/' (anchored) and one trailing '/' (a directory's)
                uint32_t begin = pattern.data[0] == '!' ? 1 : 0;
                uint32_t end = pattern.length;
                begin += begin < end && pattern.data[begin] == '/' ? 1 : 0;
                end -= end > begin && pattern.data[end - 1] == '/' ? 1 : 0;
                for (uint32_t component = begin; component <= end;)
                {
                    uint32_t stop = component;
                    while (stop < end && pattern.data[stop] != '/')
                    {
                        stop++;
                    }
                    uint32_t length = stop - component;
                    if (length == 0 || (length == 1 && pattern.data[component] == '.') || (length == 2 && pattern.data[component] == '.' && pattern.data[component + 1] == '.'))
                    {
                        return "can never match a walked path: a '.', '..' or empty component";
                    }
                    component = stop + 1;
                }
            }
            return nullptr;
        }

        // A checked list parsed as one rule file: each entry its line, so rule k is entry k. False + error() where a rule
        // is not one that can match (the matcher's word) or a room was refused; `rules` is freed by the caller either way.
        static bool _search_globs_parse(allocator_t *allocator, const string_t *list, uint32_t count, bool ignore_case, const char *name, ignore_rules_t *rules)
        {
            if (!count)
            {
                return true;
            }
            size_t bytes = 0;
            for (uint32_t index = 0; index < count; index++)
            {
                bytes += (size_t)list[index].length + 1;
            }
            char *text = allocate_array<char>(allocator, bytes);
            if (!text)
            {
                set_error("search_open: the room for the %s was refused", name);
                return false;
            }
            size_t at = 0;
            for (uint32_t index = 0; index < count; index++)
            {
                memcpy(text + at, list[index].data, list[index].length);
                at += list[index].length;
                text[at++] = '\n';
            }
            ignore_options_t options = {};
            options.case_insensitive = ignore_case;
            bool parsed = parse(allocator, text, bytes, string(""), string(name), rules, options);
            free(allocator, text, bytes);
            if (!parsed)
            {
                set_error("search_open: the room for the %s' rules was refused", name);
                return false;
            }
            if (rules->too_large)
            {
                set_error("search_open: the %s are past the ignore rules' bounds", name); // held below them by SEARCH_GLOB_*
                return false;
            }
            for (uint32_t index = 0; index < count; index++)
            {
                if (index >= rules->rule_count || rules->rules[index].line != index + 1)
                {
                    set_error("search_open: %s[%u] is no rule (nothing left of it once its trailing spaces are trimmed)", name, index);
                    return false;
                }
                if (rules->rules[index].never_matches)
                {
                    set_error("search_open: %s[%u] can never match: an unclosed '[', an unknown class, a trailing lone '\\' or nothing left of it", name, index);
                    return false;
                }
            }
            return true;
        }

        bool _search_open_hooked(allocator_t *allocator, const search_description_t &description, _walk_hook_t walk_hook, search_t *search, const _search_hook_t *hook)
        {
            *search = {};
            allocator = allocator ? allocator : allocator_default();
            const char *reason = !description.walk.root || !description.walk.root[0]                        ? "no root"
                                 : !jobs::is_valid(description.jobs)                                        ? "no jobs: the walk and the files are the pool's"
                                 : description.regex && !description.regex->_block                          ? "a pattern not compiled"
                                 : description.regex && (description.ignore_case || description.whole_word) ? "ignore_case or whole_word with a pattern: they are its compile's flags"
                                 : !description.regex && !description.query.length                          ? "an empty query"
                                 : description.file_bytes > SEARCH_FILE_BYTES                               ? "file_bytes past SEARCH_FILE_BYTES: a description lowers a cap, never raises it"
                                 : description.file_count > SEARCH_FILES                                    ? "file_count past SEARCH_FILES: a description lowers a cap, never raises it"
                                 : description.match_count > SEARCH_MATCHES                                 ? "match_count past SEARCH_MATCHES: a description lowers a cap, never raises it"
                                 : description.excerpt_bytes > SEARCH_EXCERPT_BYTES                         ? "excerpt_bytes past SEARCH_EXCERPT_BYTES: a description lowers a cap, never raises it"
                                 : description.file_steps > SEARCH_FILE_STEPS                               ? "file_steps past SEARCH_FILE_STEPS: a description lowers a cap, never raises it"
                                 : description.override_count && !description.overrides                     ? "overrides counted and none given"
                                 : description.words > search_words_t::line                                 ? "an unknown words mode"
                                 : description.words != search_words_t::off && description.regex            ? "words with a pattern: a pattern is matched as it stands"
                                 : description.words != search_words_t::off && description.whole_word       ? "words with whole_word: a term matches inside a word, so a whole word means nothing there"
                                                                                                            : nullptr;
            for (uint32_t index = 0; !reason && index < description.override_count; index++)
            {
                reason = description.overrides[index].path.length ? nullptr : "an override with no path";
            }
            text::word_query_t word_query = {};
            if (!reason && description.words != search_words_t::off)
            {
                text::word_query_parse(description.query, description.ignore_case, &word_query, &reason); // its offsets kept: the query is copied whole
            }
            if (reason)
            {
                set_error("search_open: %s", reason);
                return false;
            }
            uint32_t glob_at = 0;
            const char *glob_reason = _search_glob_reason(description.includes, description.include_count, &glob_at);
            const char *glob_list = "includes";
            if (!glob_reason)
            {
                glob_reason = _search_glob_reason(description.excludes, description.exclude_count, &glob_at);
                glob_list = "excludes";
            }
            if (glob_reason)
            {
                set_error("search_open: %s[%u]: %s", glob_list, glob_at, glob_reason);
                return false;
            }
            _search_state_t *state = allocate_array<_search_state_t>(allocator, 1);
            if (!state)
            {
                set_error("search_open: the room for a search was refused");
                return false;
            }
            state->allocator = allocator;
            state->jobs = description.jobs;
            state->ignore_case = description.ignore_case;
            state->whole_word = description.whole_word;
            state->regex = description.regex;
            state->words = description.words;
            state->hook = hook ? *hook : _search_hook_t{};
            state->in_flight_limit = state->hook.in_flight_bytes ? state->hook.in_flight_bytes : SEARCH_IN_FLIGHT_BYTES;
            state->file_steps = description.file_steps ? description.file_steps : SEARCH_FILE_STEPS;
            state->file_bytes = description.file_bytes ? description.file_bytes : SEARCH_FILE_BYTES;
            state->file_count = description.file_count ? description.file_count : SEARCH_FILES;
            state->match_count = description.match_count ? description.match_count : SEARCH_MATCHES;
            state->excerpt_bytes = description.excerpt_bytes ? description.excerpt_bytes : SEARCH_EXCERPT_BYTES;
            state->include_count = description.include_count;
            state->exclude_count = description.exclude_count;
            list_init(&state->ready, allocator);
            list_init(&state->handed, allocator);
            list_init(&state->batch_files, allocator);
            list_init(&state->batch_matches, allocator);
            if (!_search_globs_parse(allocator, description.includes, description.include_count, description.globs_ignore_case, "includes", &state->includes) ||
                !_search_globs_parse(allocator, description.excludes, description.exclude_count, description.globs_ignore_case, "excludes", &state->excludes))
            {
                _search_free(state);
                return false;
            }
            state->slot_count = 2 * maximum(jobs::worker_count(description.jobs), 1u);
            size_t root_length = strlen(description.walk.root);
            state->root = allocate_array<char>(allocator, root_length + 1);
            state->root_bytes = state->root ? root_length + 1 : 0;
            state->query = allocate_array<char>(allocator, (size_t)description.query.length + 1);
            state->query_length = description.query.length;
            state->slots = allocate_array<_search_slot_t>(allocator, state->slot_count);
            state->queue = allocate_array<_search_pending_t>(allocator, SEARCH_PENDING_FILES);
            state->finished = allocate_array<_search_result_t *>(allocator, SEARCH_PENDING_FILES);
            state->drained = allocate_array<_search_result_t *>(allocator, SEARCH_PENDING_FILES);
            state->mutex = mutex_create();
            size_t override_bytes = sizeof(search_override_t) * description.override_count;
            for (uint32_t index = 0; index < description.override_count; index++)
            {
                override_bytes += (size_t)description.overrides[index].path.length + description.overrides[index].text.length;
            }
            state->override_block_bytes = override_bytes;
            state->override_block = override_bytes ? allocate_array<char>(allocator, override_bytes) : nullptr;
            if (!state->root || !state->query || !state->slots || !state->queue || !state->finished || !state->drained || !state->mutex._sdl || (override_bytes && !state->override_block))
            {
                _search_free(state);
                set_error("search_open: the room for a search was refused");
                return false;
            }
            memcpy(state->root, description.walk.root, root_length);
            memcpy(state->query, description.query.data, description.query.length);
            state->word_query = word_query;
            state->word_query.query = {state->query, state->query_length};
            if (description.override_count)
            {
                // Copied into one block - the records, then each path and text - and sorted by path for the walk's lookups.
                state->overrides = (search_override_t *)state->override_block;
                state->override_count = description.override_count;
                char *at = state->override_block + sizeof(search_override_t) * description.override_count;
                for (uint32_t index = 0; index < description.override_count; index++)
                {
                    const search_override_t &given = description.overrides[index];
                    memcpy(at, given.path.data, given.path.length);
                    state->overrides[index].path = {at, given.path.length};
                    at += given.path.length;
                    if (given.text.length)
                    {
                        memcpy(at, given.text.data, given.text.length);
                    }
                    state->overrides[index].text = {at, given.text.length};
                    at += given.text.length;
                }
                qsort(state->overrides, state->override_count, sizeof(search_override_t), _search_override_compare);
            }
            walk_description_t walk = description.walk;
            walk.root = state->root;
            walk.jobs = description.jobs;
            walk.with_details = true;    // a file past file_bytes is skipped by its size, never opened
            walk.report_ignored = false; // an ignored file handed back would be searched
            walk.excludes = state->exclude_count ? &state->excludes : nullptr;
            bool room_refused = false;
            if (!_walk_open_hooked(allocator, walk, walk_hook, &state->walk, &room_refused))
            {
                char words[256];
                snprintf(words, sizeof(words), "search_open: %s", error());
                _search_free(state);
                set_error("%s", words);
                return false;
            }
            state->walk_open = true;
            search->_state = state;
            return true;
        }

        bool search_open(allocator_t *allocator, const search_description_t &description, search_t *search) { return _search_open_hooked(allocator, description, {}, search); }

        uint64_t _search_most_in_flight_bytes(const search_t *search) { return search && search->_state ? search->_state->most_in_flight : 0; }

        bool _search_waiting(const search_t *search)
        {
            const _search_state_t *state = search ? search->_state : nullptr;
            if (!state)
            {
                return true;
            }
            lock(state->mutex);
            uint32_t running = state->running;
            unlock(state->mutex);
            return running == 0 && (!state->walk_open || _walk_reading(&state->walk) == 0);
        }

        search_state_t search_next(search_t *search, search_batch_t *batch)
        {
            *batch = {};
            _search_state_t *state = search ? search->_state : nullptr;
            if (!state)
            {
                batch->done = true;
                return search_state_t::done;
            }
            // The last batch's results let go: nothing names them now.
            for (uint32_t index = 0; index < state->handed.length; index++)
            {
                _search_result_free(state, state->handed.data[index]);
            }
            list_clear(&state->handed);
            list_clear(&state->batch_files);
            list_clear(&state->batch_matches);
            if (state->done_said)
            {
                lock(state->mutex);
                batch->files_searched = state->files_searched;
                batch->matches_total = state->matches_total;
                unlock(state->mutex);
                batch->done = true;
                batch->stopped = state->stopped;
                batch->files_walked = state->files_walked;
                batch->files_left_out = state->files_left_out;
                return search_state_t::done;
            }
            _search_collect(state);
            if (state->stopped == search_stop_t::none)
            {
                _search_pull(state);
            }
            if (state->stopped != search_stop_t::matches && state->stopped != search_stop_t::refused)
            {
                _search_dispatch(state); // stopped at `file_count`, the files already walked are still searched
            }
            if (!_search_hand_over(state))
            {
                list_clear(&state->batch_files);
                list_clear(&state->batch_matches);
                _search_stop(state, search_stop_t::refused, "search: the room for a batch was refused");
            }
            bool stopped_short = state->stopped == search_stop_t::matches || state->stopped == search_stop_t::refused;
            bool walked = state->walk_done || state->stopped != search_stop_t::none;
            lock(state->mutex);
            bool waiting = !stopped_short && state->queue_count;
            bool working = state->running || state->finished_count;
            batch->files_searched = state->files_searched;
            batch->matches_total = state->matches_total;
            unlock(state->mutex);
            // A refused search ends once its runners have: what it could not hand over stays unhanded (freed at close), so
            // a room that stays refused never keeps the app polling - the last batch says `refused`.
            bool handed_all = state->ready_at == state->ready.length || state->stopped == search_stop_t::refused;
            bool finished = walked && !waiting && !working && handed_all;
            batch->files = state->batch_files.data;
            batch->file_count = state->batch_files.length;
            batch->matches = state->batch_matches.data;
            batch->match_count = state->batch_matches.length;
            batch->files_walked = state->files_walked;
            batch->files_left_out = state->files_left_out;
            if (finished)
            {
                state->done_said = true;
                batch->done = true;
                batch->stopped = state->stopped;
                return search_state_t::batch;
            }
            return batch->file_count ? search_state_t::batch : search_state_t::pending;
        }

        void search_close(search_t *search)
        {
            _search_state_t *state = search ? search->_state : nullptr;
            if (!state)
            {
                return;
            }
            atomic_store(&state->cancelled, 1);
            if (state->walk_open)
            {
                close(&state->walk);
                state->walk_open = false;
            }
            jobs::wait(state->jobs, &state->group); // each job reads the flag between windows and between matches
            _search_free(state);
            search->_state = nullptr;
        }
    } // namespace filesystem
} // namespace pyco
