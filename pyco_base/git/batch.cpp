// batch.cpp - a repository's long-lived `git cat-file --batch-command`: started at its first blob,
// asked `contents <name>` for each, its answers framed as they come - in the order asked, git's contract - into the
// requests that asked. Everything here runs under the context's lock, on whichever thread polls.

#include "internal.h"
#include <stdio.h>
#include <string.h>

namespace pyco
{
    namespace git
    {
        static _request_slot_t *_front(git_context_t *state, const _batch_t *batch) { return pool_get(&state->requests, batch->asks[batch->front].request.handle); }

        // The front ask let go of, its answer whole: its request answered - or failed with the words already written,
        // when `refused` - unless it was cancelled. The stall limit cleared once nothing is asked.
        static void _pop(git_context_t *state, _batch_t *batch, bool refused)
        {
            _request_slot_t *slot = _front(state, batch);
            if (slot)
            {
                slot->state = refused ? _request_state_t::failed : _request_state_t::parsed;
            }
            batch->front = (batch->front + 1) % MAXIMUM_REQUESTS;
            batch->count--;
            batch->frame = _frame_t::header;
            batch->header_length = 0;
            batch->body_left = 0;
            batch->keep = false;
            batch->refused = false;
            if (batch->count == 0)
            {
                process::set_stall_limit(state->processes, batch->child, 0.0);
            }
        }

        // The front request failed in `words`, now - its answer still to be read through or not - and as refused where
        // `room_refused`.
        static void _refuse_front(git_context_t *state, _batch_t *batch, const char *words, bool room_refused = false)
        {
            _request_slot_t *slot = _front(state, batch);
            if (slot)
            {
                snprintf(slot->words, sizeof(slot->words), "%s", words);
                slot->refused = slot->refused || room_refused;
            }
            batch->refused = true;
        }

        // An ask written to the child: -> false, with `*refused` set where the room for its line was refused.
        static bool _write_ask(git_context_t *state, _batch_t *batch, const char *name, bool *refused)
        {
            char line[80];
            int length = snprintf(line, sizeof(line), "contents %s\n", name);
            bool room_refused = false;
            bool written = process::write(state->processes, batch->child, {line, (uint32_t)length}, &room_refused);
            *refused = *refused || room_refused;
            return written;
        }

        // Why an ask was not written, in `words`.
        static void _ask_unwritten(bool refused, char *words, size_t capacity) { snprintf(words, capacity, "%s", refused ? "the room for an ask to git cat-file was refused" : "git cat-file took no ask"); }

        // A child started, its error gathered afresh, and every ask still in the ring written to it in order. -> false
        // with the reason in `words`, and `*refused` set where its arguments' room was refused.
        static bool _batch_start(git_context_t *state, _repository_slot_t *repository, char *words, size_t capacity, bool *refused)
        {
            _batch_t *batch = &repository->batch;
            const char *arguments[] = {"--no-optional-locks", "cat-file", "--batch-command"};
            int32_t system_error = 0;
            if (!_start(state, repository->stops, repository->root, arguments, PYCO_COUNT_OF(arguments), _command_t::batch, 0, &batch->child, &system_error, refused))
            {
                batch->child = {};
                if (*refused)
                {
                    snprintf(words, capacity, "the room for git cat-file's arguments was refused");
                }
                else
                {
                    snprintf(words, capacity, "git cat-file could not be started: %s", strerror(system_error));
                }
                return false;
            }
            list_free(&batch->error);
            list_init(&batch->error, state->allocator, 256);
            batch->error_past = false;
            batch->frame = _frame_t::header;
            batch->header_length = 0;
            batch->body_left = 0;
            batch->keep = false;
            batch->refused = false;
            for (uint32_t index = 0; index < batch->count; index++)
            {
                if (!_write_ask(state, batch, batch->asks[(batch->front + index) % MAXIMUM_REQUESTS].name, refused))
                {
                    _ask_unwritten(*refused, words, capacity);
                    return false;
                }
            }
            if (batch->count)
            {
                process::set_stall_limit(state->processes, batch->child, state->command_seconds);
            }
            return true;
        }

        void _batch_stop(git_context_t *state, _repository_slot_t *repository, const char *reason, bool refused)
        {
            _batch_t *batch = &repository->batch;
            if (handle_is_valid(batch->child.handle))
            {
                process::release(state->processes, batch->child); // killed with its group, reaped by the process thread
                batch->child = {};
            }
            while (batch->count)
            {
                _refuse_front(state, batch, reason, refused);
                _pop(state, batch, true);
            }
            batch->frame = _frame_t::header;
            batch->header_length = 0;
        }

        void _batch_free(git_context_t *state, _repository_slot_t *repository)
        {
            _batch_stop(state, repository, "its repository was closed");
            _batch_t *batch = &repository->batch;
            if (batch->asks)
            {
                free(state->allocator, batch->asks, sizeof(_batch_ask_t) * MAXIMUM_REQUESTS);
            }
            list_free(&batch->error);
            *batch = {};
        }

        // **Too large to read**: the child let go before git reads the object, the front ask failed naming its size,
        // and the asks behind it written again to a new child - nothing went wrong for them.
        static void _too_large(git_context_t *state, _repository_slot_t *repository, uint64_t size)
        {
            _batch_t *batch = &repository->batch;
            char words[256];
            snprintf(words, sizeof(words), "%s is %llu bytes, past blob_bytes (%u)", batch->asks[batch->front].name, (unsigned long long)size, state->blob_bytes);
            _refuse_front(state, batch, words);
            process::release(state->processes, batch->child);
            batch->child = {};
            _pop(state, batch, true);
            bool refused = false;
            if (batch->count && !_batch_start(state, repository, words, sizeof(words), &refused))
            {
                _batch_stop(state, repository, words, refused);
            }
        }

        // **A run of the child's output framed** into the front asks' requests: a header to its newline, a body by its
        // size, the newline after it - and the next answer.
        _framed_t _frame(git_context_t *state, _repository_slot_t *repository, const char *bytes, uint32_t length, uint64_t *size, char *words, size_t capacity)
        {
            _batch_t *batch = &repository->batch;
            uint32_t name_length = repository->object_format == object_format_t::sha256 ? 64 : 40;
            uint32_t at = 0;
            while (at < length)
            {
                if (batch->count == 0)
                {
                    char quoted[_QUOTED_BYTES];
                    snprintf(words, capacity, "git cat-file said something nobody asked for: \"%s\"", _quoted(quoted, sizeof(quoted), bytes + at, length - at, 40));
                    return _framed_t::lost;
                }
                if (batch->frame == _frame_t::header)
                {
                    const char *newline = (const char *)memchr(bytes + at, '\n', length - at);
                    uint32_t take = newline ? (uint32_t)(newline - (bytes + at)) : length - at;
                    if (batch->header_length + take >= sizeof(batch->header))
                    {
                        // What came of this header, then what came now, joined and quoted once: a
                        // sequence across the two is read whole, and the cut at 40 backs off to its start - three bytes
                        // past it held for that.
                        char joined[40 + 3];
                        uint32_t held = minimum((uint32_t)batch->header_length, (uint32_t)sizeof(joined));
                        memcpy(joined, batch->header, held);
                        uint32_t taken = minimum(take, (uint32_t)sizeof(joined) - held);
                        memcpy(joined + held, bytes + at, taken);
                        char quoted[_QUOTED_BYTES];
                        snprintf(words, capacity, "git cat-file's answer has no header line: \"%s\"", _quoted(quoted, sizeof(quoted), joined, held + taken, 40));
                        return _framed_t::lost;
                    }
                    memcpy(batch->header + batch->header_length, bytes + at, take);
                    batch->header_length += take;
                    at += take;
                    if (!newline)
                    {
                        break;
                    }
                    at++; // the newline
                    _batch_header_t header = {};
                    if (!_batch_header_parse({batch->header, batch->header_length}, name_length, &header))
                    {
                        char quoted[_QUOTED_BYTES];
                        snprintf(words, capacity, "git cat-file's answer is not one it gives: \"%s\"", _quoted(quoted, sizeof(quoted), batch->header, batch->header_length, 60));
                        return _framed_t::lost;
                    }
                    _request_slot_t *slot = _front(state, batch);
                    const char *name = batch->asks[batch->front].name;
                    uint32_t asked = (uint32_t)strlen(name);
                    if (header.missing)
                    {
                        char *text = slot ? (char *)allocate(state->allocator, asked + 1, 1) : nullptr; // written whole below
                        if (slot && !text)
                        {
                            _refuse_front(state, batch, "the room for its name was refused", true); // its answer is no answer
                        }
                        else if (slot)
                        {
                            slot->blob._allocator = state->allocator;
                            slot->blob._text_bytes = asked + 1;
                            slot->blob._text = text;
                            memcpy(slot->blob._text, name, asked + 1);
                            slot->blob.missing = true;
                            slot->blob.object_name = {slot->blob._text, asked};
                            slot->blob.bytes = {slot->blob._text + asked, 0};
                        }
                        _pop(state, batch, batch->refused);
                        continue;
                    }
                    if (header.size > state->blob_bytes)
                    {
                        *size = header.size;
                        return _framed_t::too_large;
                    }
                    batch->frame = _frame_t::body;
                    batch->body_left = header.size;
                    batch->keep = slot != nullptr && header.type.length == 4 && memcmp(header.type.data, "blob", 4) == 0;
                    if (slot && !batch->keep)
                    {
                        char refusal[256];
                        snprintf(refusal, sizeof(refusal), "%s is a %.*s, not a blob", name, (int)header.type.length, header.type.data);
                        _refuse_front(state, batch, refusal);
                    }
                    char *text = batch->keep ? (char *)allocate(state->allocator, asked + 1 + (size_t)header.size + 1, 1) : nullptr;
                    if (batch->keep && !text)
                    {
                        // Refused: the request fails as refused, and its bytes are read through, never kept.
                        batch->keep = false;
                        _refuse_front(state, batch, "the room for its bytes was refused", true);
                    }
                    if (batch->keep)
                    {
                        // One allocation: the name, a zero, the bytes, a zero. **Not zeroed**: every byte is written -
                        // the name and the zeros here, the bytes as the body comes - before the request is answered, and
                        // a request that fails or is cancelled is never handed back. Zeroing a 64 MiB blob was the
                        // largest done() call; the suite's scribble shows a byte left unwritten.
                        slot->blob._allocator = state->allocator;
                        slot->blob._text_bytes = asked + 1 + (uint32_t)header.size + 1;
                        slot->blob._text = text;
                        memcpy(slot->blob._text, name, asked + 1);
                        slot->blob._text[slot->blob._text_bytes - 1] = 0;
                        slot->blob.object_name = {slot->blob._text, asked};
                        slot->blob.bytes = {slot->blob._text + asked + 1, (uint32_t)header.size};
                    }
                    if (batch->body_left == 0)
                    {
                        batch->frame = _frame_t::end;
                    }
                    continue;
                }
                if (batch->frame == _frame_t::body)
                {
                    uint32_t take = (uint32_t)minimum((uint64_t)(length - at), batch->body_left);
                    _request_slot_t *slot = batch->keep ? _front(state, batch) : nullptr; // cancelled since: dropped from here on
                    if (slot)
                    {
                        uint32_t offset = slot->blob.bytes.length - (uint32_t)batch->body_left;
                        memcpy(slot->blob._text + (slot->blob.object_name.length + 1) + offset, bytes + at, take);
                    }
                    batch->body_left -= take;
                    at += take;
                    if (batch->body_left == 0)
                    {
                        batch->frame = _frame_t::end;
                    }
                    continue;
                }
                if (bytes[at] != '\n')
                {
                    snprintf(words, capacity, "git cat-file's answer is longer than its size said");
                    return _framed_t::lost;
                }
                at++;
                _pop(state, batch, batch->refused);
            }
            return _framed_t::going;
        }

        void _batch_advance(git_context_t *state, _repository_slot_t *repository)
        {
            _batch_t *batch = &repository->batch;
            if (!handle_is_valid(batch->child.handle))
            {
                return;
            }
            // What has come, framed - at most _BATCH_OUTPUT_BYTES a call, so a poll never copies more.
            char chunk[16384];
            char words[256];
            uint32_t framed = 0;
            while (framed < _BATCH_OUTPUT_BYTES)
            {
                uint32_t got = process::read(state->processes, batch->child, process::stream_t::output, chunk, minimum((uint32_t)sizeof(chunk), _BATCH_OUTPUT_BYTES - framed));
                if (!got)
                {
                    break;
                }
                framed += got;
                uint64_t size = 0;
                _framed_t result = _frame(state, repository, chunk, got, &size, words, sizeof(words));
                if (result == _framed_t::lost)
                {
                    _batch_stop(state, repository, words);
                    return;
                }
                if (result == _framed_t::too_large)
                {
                    _too_large(state, repository, size);
                    return;
                }
            }
            // What it says on its error stream is only ever shown: a growth refused keeps what was had.
            bool error_refused = false;
            _drain(state->processes, batch->child, process::stream_t::error, &batch->error, COMMAND_ERROR_BYTES, &batch->error_past, &error_refused);

            // Its output closed for want of room: every ask in flight fails as refused, never as cat-file's
            // own end.
            if (process::refused(state->processes, batch->child, process::stream_t::output))
            {
                _batch_stop(state, repository, "the room for git cat-file's answer was refused", true);
                return;
            }
            // Its end: judged once all it said is framed and its exit is heard - an answer it finished before it died
            // is answered.
            process::exit_t ending = {};
            if (!process::at_end(state->processes, batch->child, process::stream_t::output) || !process::exited(state->processes, batch->child, &ending))
            {
                return;
            }
            if (ending.stalled)
            {
                snprintf(words, sizeof(words), "git cat-file said nothing for command_seconds (%g s) while asked, and was killed", state->command_seconds);
            }
            else
            {
                char *said = _terminated(state->allocator, batch->error); // null where refused: no line of it shown
                size_t line = said ? strcspn(said, "\r\n") : 0;
                if (line)
                {
                    snprintf(words, sizeof(words), "git cat-file ended before it answered: %.*s", (int)line, said);
                }
                else if (ending.signal)
                {
                    snprintf(words, sizeof(words), "git cat-file ended before it answered: signal %d", ending.signal);
                }
                else
                {
                    snprintf(words, sizeof(words), "git cat-file ended before it answered: exit %d", ending.code);
                }
                if (said)
                {
                    free(state->allocator, said, (size_t)batch->error.length + 1);
                }
            }
            _batch_stop(state, repository, words); // with nothing in flight, let go quietly: the next blob starts another
        }

        bool _batch_ask(git_context_t *state, _repository_slot_t *repository, request_t request, const char *name, char *words, size_t capacity, bool *refused)
        {
            _batch_t *batch = &repository->batch;
            _batch_advance(state, repository); // a child that died while idle is let go here, and another started below
            if (!batch->asks)
            {
                batch->asks = allocate_array<_batch_ask_t>(state->allocator, MAXIMUM_REQUESTS);
                if (!batch->asks)
                {
                    snprintf(words, capacity, "the room for its asks was refused"); // nothing asked, nothing in flight
                    *refused = true;
                    return false;
                }
            }
            if (batch->count == MAXIMUM_REQUESTS)
            {
                snprintf(words, capacity, "MAXIMUM_REQUESTS blobs are in flight on this repository, cancelled ones among them");
                return false;
            }
            _batch_ask_t *ask = &batch->asks[(batch->front + batch->count) % MAXIMUM_REQUESTS];
            ask->request = request;
            snprintf(ask->name, sizeof(ask->name), "%s", name);
            batch->count++;
            if (!handle_is_valid(batch->child.handle))
            {
                if (_batch_start(state, repository, words, capacity, refused)) // writes the ring, this ask with it
                {
                    return true;
                }
            }
            else if (_write_ask(state, batch, name, refused))
            {
                if (batch->count == 1)
                {
                    process::set_stall_limit(state->processes, batch->child, state->command_seconds);
                }
                return true;
            }
            else
            {
                _ask_unwritten(*refused, words, capacity);
            }
            // Nothing reached a child: this ask is taken back, and what was in flight fails with the same words.
            batch->count--;
            _batch_stop(state, repository, words, *refused);
            return false;
        }
    } // namespace git
} // namespace pyco
