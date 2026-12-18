// command.cpp - git started: every command's arguments and environment, and run once to its end
// - what create and open block on. A one-shot is the process module's child: its own group, killed at
// command_seconds, its pipes read here until both end. A repository's cat-file is started here too (batch.cpp).

#include "internal.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

namespace pyco
{
    namespace git
    {
        void _drain(process::context_t processes, process::process_t child, process::stream_t stream, list_t<char> *bytes, uint32_t bound, bool *past, bool *refused)
        {
            char chunk[16384];
            for (uint32_t got = process::read(processes, child, stream, chunk, sizeof(chunk)); got; got = process::read(processes, child, stream, chunk, sizeof(chunk)))
            {
                uint32_t kept = bytes->length < bound && !*refused ? minimum(got, bound - bytes->length) : 0;
                if (kept)
                {
                    uint32_t at = bytes->length;
                    if (!list_resize(bytes, at + kept))
                    {
                        *refused = true; // a chunk git chose the bytes of, never written past the room
                        kept = 0;
                    }
                    else
                    {
                        memcpy(bytes->data + at, chunk, kept);
                    }
                }
                *past = *past || kept < got;
            }
            // A stream the process thread closed for want of room is no end of git's: refused, as a refused
            // growth here is.
            if (process::refused(processes, child, stream))
            {
                *refused = true;
                *past = true;
            }
        }

        bool _drain_within(process::context_t processes, process::process_t child, process::stream_t stream, list_t<char> *bytes, uint32_t bound)
        {
            char chunk[16384];
            while (bytes->length < bound)
            {
                uint32_t got = process::read(processes, child, stream, chunk, minimum((uint32_t)sizeof(chunk), bound - bytes->length));
                if (!got)
                {
                    break;
                }
                uint32_t at = bytes->length;
                if (!list_resize(bytes, at + got))
                {
                    return false; // the chunk dropped, nothing written past the room
                }
                memcpy(bytes->data + at, chunk, got);
            }
            return !process::refused(processes, child, stream); // closed for want of room: no end of git's
        }

        char *_terminated(allocator_t *allocator, const list_t<char> &bytes)
        {
            char *text = (char *)allocate(allocator, (size_t)bytes.length + 1, 1); // written whole: the bytes, then the zero
            if (!text)
            {
                return nullptr;
            }
            if (bytes.length)
            {
                memcpy(text, bytes.data, bytes.length);
            }
            text[bytes.length] = 0;
            return text;
        }

        bool _start(git_context_t *state, const _stops_t *stops, const char *directory, const char *const *arguments, uint32_t count, _command_t command, uint32_t input_bytes, process::process_t *child, int32_t *system_error, bool *refused, const char *environment_entry)
        {
            // No setting for a form we read: every one is one no setting changes - -z's, cat-file's, and blame's quoted
            // names, which _unquote reads in either of core.quotePath's forms (each shown). The only
            // settings handed over are the stops, in the environment (_environment_make).
            *child = {};
            uint32_t argument_count = 1 + count;
            const char **argv = allocate_array<const char *>(state->allocator, argument_count);
            if (!argv)
            {
                *refused = true; // nothing started
                return false;
            }
            uint32_t at = 0;
            argv[at++] = state->program;
            for (uint32_t index = 0; index < count; index++)
            {
                argv[at++] = arguments[index];
            }
            _environment_t environment = {};
            _environment_make(getenv("GIT_CONFIG_COUNT"), state->hooks_path_entry, stops, &environment);
            if (command == _command_t::sync)
            {
                // **No prompt ever blocks** (slice 2): git's askpass chain - GIT_ASKPASS, then core.askPass, then
                // SSH_ASKPASS - stops at the first set and runs it only when it is not empty, so an empty GIT_ASKPASS runs
                // none; ssh's own asks SSH_ASKPASS where DISPLAY is set or it is required, so those three go. No terminal
                // is the child's. A credential the person's helper or agent does not answer fails at once. LC_ALL=C: the
                // two refusals read from words read them in one language.
                static const char *const sync_entries[] = {"GIT_ASKPASS=", "SSH_ASKPASS", "SSH_ASKPASS_REQUIRE", "DISPLAY", "LC_ALL=C"};
                for (uint32_t index = 0; index < PYCO_COUNT_OF(sync_entries); index++)
                {
                    environment.entries[environment.count++] = sync_entries[index];
                }
            }
            if (command == _command_t::operation)
            {
                // **No editor ever starts**: a continued merge, rebase or pick would open the person's for its message,
                // and with no terminal it would hold a whole write - which nothing kills - for ever. `:` is git's own "no
                // editor" (launch_editor runs nothing for it) and takes the message git prepared as it stands.
                static const char *const operation_entries[] = {"GIT_EDITOR=:", "GIT_SEQUENCE_EDITOR=:"};
                for (uint32_t index = 0; index < PYCO_COUNT_OF(operation_entries); index++)
                {
                    environment.entries[environment.count++] = operation_entries[index];
                }
            }
            if (environment_entry)
            {
                environment.entries[environment.count++] = environment_entry; // the fixed ones and the pairs leave room for one
            }

            process::spawn_description_t description = {};
            description.arguments = argv;
            description.argument_count = argument_count;
            description.environment = environment.entries;
            description.environment_count = environment.count;
            description.directory = directory;
            description.output = process::stream_mode_t::pipe;
            description.error = process::stream_mode_t::pipe;
            if (command == _command_t::batch)
            {
                description.input = process::stream_mode_t::pipe;
                description.output_bytes = _BATCH_OUTPUT_BYTES; // git waits past it: a blob is held once, in its own allocation
            }
            else
            {
                if (input_bytes)
                {
                    description.input = process::stream_mode_t::pipe;
                    description.input_bytes = input_bytes; // the whole of what is written: a write past the bound is refused whole
                }
                // A one-shot is held whole as it comes - it never waits on the app's next look - and ends by its time; a
                // stream waits past its bound and ends by its silence; a write ends when git does, or by a cancel.
                description.timeout = command == _command_t::once ? state->command_seconds : 0.0; // a sync's network part has no time limit: a slow network is no fault
                description.output_bytes = command == _command_t::stream ? _BATCH_OUTPUT_BYTES : COMMAND_OUTPUT_BYTES;
            }
            *child = process::spawn(state->processes, description, system_error);
            if (!handle_is_valid(child->handle) && *system_error == ENOMEM)
            {
                *refused = true; // the process module's room refused: no git that is not there
            }
            if (command == _command_t::stream && handle_is_valid(child->handle))
            {
                process::set_stall_limit(state->processes, *child, state->command_seconds);
            }
            if (command == _command_t::sync && handle_is_valid(child->handle))
            {
                process::set_stall_limit(state->processes, *child, SYNC_STALL_SECONDS); // `--progress` speaks while bytes move
            }
            free(state->allocator, argv, sizeof(const char *) * argument_count);
            return handle_is_valid(child->handle);
        }

        bool _run(git_context_t *state, const char *directory, const char *const *arguments, uint32_t count, _ran_t *ran, const char *environment_entry)
        {
            *ran = {};
            ran->code = -1;
            ran->seconds = state->command_seconds;
            process::process_t child = {};
            if (!_start(state, nullptr, directory, arguments, count, _command_t::once, 0, &child, &ran->system_error, &ran->refused, environment_entry)) // every stop: create's and open's own
            {
                return false;
            }
            ran->started = true;

            // Both streams to their end: the timeout kills the group, which ends them; a descendant that left the
            // group and holds a pipe open is waited for no longer than the limit and a little.
            list_t<char> output = {};
            list_t<char> error = {};
            list_init(&output, state->allocator, 256);
            list_init(&error, state->allocator, 256);
            bool error_past = false;
            float64_t until = now() + state->command_seconds + 5.0;
            while (!process::at_end(state->processes, child, process::stream_t::output) || !process::at_end(state->processes, child, process::stream_t::error))
            {
                process::wait_output(state->processes, child, 0.5);
                _drain(state->processes, child, process::stream_t::output, &output, COMMAND_OUTPUT_BYTES, &ran->too_much, &ran->refused);
                _drain(state->processes, child, process::stream_t::error, &error, COMMAND_ERROR_BYTES, &error_past, &ran->refused);
                if (ran->too_much || now() > until)
                {
                    break; // released below: its group is killed
                }
            }
            process::exit_t ending = {};
            bool ended = !ran->too_much && process::wait(state->processes, child, 5.0, &ending);
            process::release(state->processes, child);
            ran->timed_out = ending.timed_out || (!ended && !ran->too_much);
            ran->code = ended && !ending.signal && !ending.timed_out ? ending.code : -1;
            ran->output = ran->refused ? nullptr : _terminated(state->allocator, output);
            ran->length = output.length;
            ran->error = ran->refused ? nullptr : _terminated(state->allocator, error);
            ran->error_length = error.length;
            list_free(&output);
            list_free(&error);
            if (!ran->output || !ran->error)
            {
                // A room refused: neither kept, so no answer is read from part of what git said.
                _ran_free(state, ran);
                ran->started = true;
                ran->refused = true;
                ran->code = -1;
            }
            return true;
        }

        void _ran_free(git_context_t *state, _ran_t *ran)
        {
            if (ran->output)
            {
                free(state->allocator, ran->output, (size_t)ran->length + 1);
            }
            if (ran->error)
            {
                free(state->allocator, ran->error, (size_t)ran->error_length + 1);
            }
            *ran = {};
        }

        void _ran_words(const _ran_t &ran, char *words, size_t capacity)
        {
            if (ran.refused)
            {
                snprintf(words, capacity, "%s", ran.started ? "the room for what it said was refused" : "the room for its arguments was refused");
                return;
            }
            if (!ran.started)
            {
                snprintf(words, capacity, "%s", strerror(ran.system_error));
                return;
            }
            if (ran.too_much)
            {
                snprintf(words, capacity, "its output passed COMMAND_OUTPUT_BYTES (%u)", COMMAND_OUTPUT_BYTES);
                return;
            }
            if (ran.stalled)
            {
                snprintf(words, capacity, "it said nothing for command_seconds (%g s) and was killed", ran.seconds);
                return;
            }
            if (ran.timed_out)
            {
                snprintf(words, capacity, "it ran past command_seconds (%g s) and was killed", ran.seconds);
                return;
            }
            // The first line git said, its control bytes escaped: shown to the person, and its paths,
            // refs and remote URLs are the repository's. pyco reads git's words in one place alone - open's "no work
            // tree" (_no_work_tree_said), asked in the C locale of the error stream itself, where they are git's own.
            const char *said = ran.error ? ran.error : "";
            size_t line = strcspn(said, "\r\n");
            if (line)
            {
                _quoted(words, capacity, said, line, UINT32_MAX);
            }
            else
            {
                snprintf(words, capacity, "it exited with %d and said nothing", ran.code);
            }
        }
    } // namespace git
} // namespace pyco
