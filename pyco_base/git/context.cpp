// context.cpp - a git context: the git program found once, its absolute path held, asked its
// version once, at the floor or refused in words, and the process context every command of it runs on.

#include "internal.h"
#include <errno.h>
#include <stdio.h>
#include <string.h>

namespace pyco
{
    namespace git
    {
        static pool_t<git_context_t> contexts; // the registry: the library's one static

        git_context_t *_context(context_t context) { return contexts.items ? pool_get(&contexts, context.handle) : nullptr; }

        // `git version`, and the floor: -> true, or false with the reason in error() - and `*refused` set where it was
        // a room refused, never taken for no git.
        static bool _version_asked(git_context_t *state, bool *refused)
        {
            const char *arguments[] = {"version"};
            _ran_t ran = {};
            bool started = _run(state, nullptr, arguments, PYCO_COUNT_OF(arguments), &ran);
            char words[256];
            bool known = started && !ran.refused && ran.code == 0 && _version_parse(ran.output, ran.length, &state->version);
            if (ran.refused)
            {
                *refused = true;
                _ran_words(ran, words, sizeof(words));
                set_error("git::create: `%s version`: %s", state->program, words);
            }
            else if (!started)
            {
                _ran_words(ran, words, sizeof(words));
                set_error("git::create: `%s` could not be started: %s", state->program, words); // a path found when the context was made
            }
            else if (!known)
            {
                size_t line = strcspn(ran.output, "\r\n");
                _ran_words(ran, words, sizeof(words));
                char quoted[4 * 120 + 1];
                set_error("git::create: `%s version` answered \"%s\" (%s), which names no git version", state->program, _quoted(quoted, sizeof(quoted), ran.output, line, 120), ran.code == 0 ? "exit 0" : words);
            }
            else if (!_version_at_least(state->version, MINIMUM_VERSION))
            {
                set_error("git::create: `%s` is git %u.%u.%u, older than %u.%u, which pyco's git library needs (safe.bareRepository, its stop for a bare repository a folder brings)", state->program, state->version.major, state->version.minor,
                          state->version.patch, MINIMUM_VERSION.major, MINIMUM_VERSION.minor);
                known = false;
            }
            _ran_free(state, &ran);
            return known;
        }

        static void _release_context(git_context_t *state)
        {
            process::destroy(state->processes); // kills and reaps whatever still runs
            if (state->program)
            {
                free(state->allocator, state->program, strlen(state->program) + 1);
            }
            if (state->hooks_path_entry)
            {
                free(state->allocator, state->hooks_path_entry, strlen(state->hooks_path_entry) + 1);
            }
            pyco::destroy(state->mutex);
            pool_free(&state->repositories);
            pool_free(&state->requests);
            pool_release(&contexts, state->self.handle); // zeroes the slot
        }

        context_t create(const description_t &description, bool *refused)
        {
            bool room_refused = false;
            if (refused)
            {
                *refused = false;
            }
            static_assert(MAXIMUM_CONTEXTS <= HANDLE_MAXIMUM_CONTEXTS, "git::MAXIMUM_CONTEXTS must fit HANDLE_CONTEXT_BITS");
            if (!contexts.items)
            {
                pool_init(&contexts, allocator_default(), handle_type_t::git_context, MAXIMUM_CONTEXTS);
            }
            handle_t handle = pool_alloc(&contexts);
            if (!handle_is_valid(handle))
            {
                set_error("git::create: too many contexts (MAXIMUM_CONTEXTS = %u)", MAXIMUM_CONTEXTS);
                return {};
            }
            git_context_t *state = pool_get(&contexts, handle);
            state->self = {handle};
            state->context_id = handle_index(handle) + 1;
            state->allocator = description.allocator ? description.allocator : allocator_default();
            // **The program found once, here**: its absolute path, held - every command after starts that
            // file, never a name searched for again from a repository's directory, where a repository's own `git` would
            // be found through an empty or relative PATH entry, nor a relative path taken from there.
            int32_t found_error = 0;
            state->program = process::find_program(state->allocator, description.program ? description.program : "git", &found_error);
            state->jobs = description.jobs;
            state->command_seconds = description.command_seconds > 0.0 ? description.command_seconds : COMMAND_SECONDS;
            state->blob_bytes = description.blob_bytes ? minimum(description.blob_bytes, UINT32_MAX - 256u) : BLOB_BYTES; // room for the name and two zeros in one allocation
            state->mutex = mutex_create();
            if (!state->program && found_error != ENOMEM)
            {
                const char *asked = description.program ? description.program : "git";
                if (found_error == ENOENT && !strchr(asked, '/') && !strchr(asked, '\\'))
                {
                    char words[512];
                    snprintf(words, sizeof(words), "%s", error()); // find_program's, the entries it passed over counted - set_error writes where error() reads
                    set_error("git::create: %s: pyco's git library needs git %u.%u or newer", words, MINIMUM_VERSION.major, MINIMUM_VERSION.minor);
                }
                else
                {
                    set_error("git::create: `%s` could not be started: %s", asked, strerror(found_error));
                }
                _release_context(state);
                return {};
            }
            // **core.hooksPath's stop is the program's own path**, made once here: a file, so no hook is
            // under it on any platform, and absolute (rules.cpp's _environment_make says why).
            if (state->program)
            {
                size_t bytes = sizeof("GIT_CONFIG_VALUE_2=") + strlen(state->program);
                state->hooks_path_entry = (char *)allocate(state->allocator, bytes, 1);
                if (state->hooks_path_entry)
                {
                    snprintf(state->hooks_path_entry, bytes, "GIT_CONFIG_VALUE_2=%s", state->program);
                }
            }
            // Its rooms asked: the program's path, the hooks path's entry and both pools - a pool refused would
            // answer every request after as a full queue.
            if (!state->program || !state->hooks_path_entry || !pool_init(&state->repositories, state->allocator, handle_type_t::git_repository, MAXIMUM_REPOSITORIES, state->context_id) ||
                !pool_init(&state->requests, state->allocator, handle_type_t::git_request, MAXIMUM_REQUESTS, state->context_id))
            {
                set_error("git::create: the room for its program's name or its records was refused");
                _release_context(state);
                if (refused)
                {
                    *refused = true;
                }
                return {};
            }
            bool processes_refused = false;
            state->processes = process::create({.allocator = state->allocator, .name = description.name ? description.name : "git"}, &processes_refused);
            if (!state->mutex._sdl || !process::is_valid(state->processes))
            {
                // The process context's own room refused is a refusal, never "no process context".
                set_error(processes_refused ? "git::create: the room for its process context was refused" : "git::create: no mutex or process context");
                _release_context(state);
                if (refused)
                {
                    *refused = processes_refused;
                }
                return {};
            }
            if (!_version_asked(state, &room_refused))
            {
                _release_context(state);
                if (refused)
                {
                    *refused = room_refused;
                }
                return {};
            }
            return state->self;
        }

        void destroy(context_t context)
        {
            git_context_t *state = _context(context);
            if (!state)
            {
                return;
            }
            _requests_free(state); // every command still running killed and reaped, every answer never taken let go
            for (uint32_t index = 0; index < state->repositories.capacity; index++)
            {
                _repository_slot_t *slot = &state->repositories.items[index];
                if (slot->root)
                {
                    _repository_free(state, slot);
                }
            }
            _release_context(state);
        }

        bool is_valid(context_t context) { return _context(context) != nullptr; }

        version_t version(context_t context)
        {
            git_context_t *state = _context(context);
            return state ? state->version : version_t{};
        }
    } // namespace git
} // namespace pyco
