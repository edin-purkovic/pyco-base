// repository.cpp - a work tree found as git finds it: one `rev-parse` from a directory inside it, and the
// record of where its work tree, its own git directory and the directory its worktrees share are - and its cat-file,
// once a blob is asked (batch.cpp).

#include "internal.h"
#include <stdio.h>
#include <string.h>

namespace pyco
{
    namespace git
    {
        // Null where its room was refused.
        static char *_copy(allocator_t *allocator, string_t text)
        {
            char *copy = (char *)allocate(allocator, (size_t)text.length + 1, 1); // written whole: the text, then the zero
            if (!copy)
            {
                return nullptr;
            }
            memcpy(copy, text.data, text.length);
            copy[text.length] = 0;
            return copy;
        }

        static void _free_text(allocator_t *allocator, char *text)
        {
            if (text)
            {
                free(allocator, text, strlen(text) + 1);
            }
        }

        // ---- the stops a repository is opened with (trust, its own filter drivers) ----

        _stops_t *_stops_hold(_stops_t *stops)
        {
            if (stops)
            {
                stops->holders++;
            }
            return stops;
        }

        void _stops_release(git_context_t *state, _stops_t *stops)
        {
            if (stops && --stops->holders == 0)
            {
                free(state->allocator, stops, stops->bytes);
            }
        }

        // One filter driver open's listing found: which of clean, smudge and process the repository's own config (local,
        // worktree) defines, and the person's own of each (global, system), the last one read winning as in git.
        struct _driver_t
        {
            string_t name;
            bool repository;          // any of its keys, required among them
            bool repository_field[3]; // clean, smudge, process
            string_t person[3];
            bool person_set[3];
        };

        static const char *const _DRIVER_KEYS[] = {"clean", "smudge", "process"};

        static bool _scope_is_repository(string_t scope) { return string_equals(scope, string("local")) || string_equals(scope, string("worktree")); }

        static bool _scope_is_person(string_t scope) { return string_equals(scope, string("global")) || string_equals(scope, string("system")); }

        // **The stops for an untrusted repository**, from open's listing - `git config --null --show-scope --get-regexp`
        // of the filter drivers' keys, core.fsmonitor and extensions.partialclone, each entry `scope\0key[\nvalue]\0`
        // (git 2.50.1, shown). For every driver the repository's own config defines: **each of clean, smudge and process
        // that it defines** handed the person's own value or nothing, and required=false - pairs numbered after the five
        // stops. Only the fields it defines: git skips a driver's clean and smudge wherever its `process` is set at all,
        // an empty value too, so an emptied process the repository never set would silence the person's own clean and
        // smudge. Null with `words` for a listing not of that form or past MAXIMUM_FILTER_DRIVERS, and with `*refused`
        // for its room.
        static _stops_t *_stops_listed(git_context_t *state, const char *listing, uint32_t length, char *words, size_t capacity, bool *refused)
        {
            _driver_t drivers[MAXIMUM_FILTER_DRIVERS] = {};
            uint32_t driver_count = 0;
            uint32_t stopped = 0;
            uint32_t at = 0;
            while (at < length)
            {
                const char *scope_end = (const char *)memchr(listing + at, 0, length - at);
                const char *entry_end = scope_end ? (const char *)memchr(scope_end + 1, 0, (size_t)(listing + length - (scope_end + 1))) : nullptr;
                if (!entry_end)
                {
                    snprintf(words, capacity, "its config listing is not git's `scope\\0key\\nvalue\\0` form");
                    return nullptr;
                }
                string_t scope = {listing + at, (uint32_t)(scope_end - (listing + at))};
                const char *key_start = scope_end + 1;
                const char *newline = (const char *)memchr(key_start, '\n', (size_t)(entry_end - key_start));
                string_t key = {key_start, (uint32_t)((newline ? newline : entry_end) - key_start)};
                string_t value = newline ? string_t{newline + 1, (uint32_t)(entry_end - (newline + 1))} : string_t{};
                at = (uint32_t)(entry_end + 1 - listing);
                if (string_equals(key, string("core.fsmonitor")))
                {
                    stopped |= _scope_is_repository(scope) ? STOPPED_FSMONITOR : 0;
                    continue;
                }
                if (string_equals(key, string("extensions.partialclone")))
                {
                    stopped |= _scope_is_repository(scope) ? STOPPED_LAZY_FETCH : 0;
                    continue;
                }
                // filter.<driver>.<field>: the driver is what lies between, and may hold dots.
                const char *last_dot = nullptr;
                for (uint32_t index = 0; index < key.length; index++)
                {
                    last_dot = key.data[index] == '.' ? key.data + index : last_dot;
                }
                if (key.length < 8 || memcmp(key.data, "filter.", 7) != 0 || !last_dot || last_dot <= key.data + 7)
                {
                    continue; // nothing the expression asked for
                }
                string_t name = {key.data + 7, (uint32_t)(last_dot - (key.data + 7))};
                string_t field = {last_dot + 1, (uint32_t)(key.data + key.length - (last_dot + 1))};
                uint32_t found = 0;
                while (found < driver_count && !string_equals(drivers[found].name, name))
                {
                    found++;
                }
                if (found == driver_count)
                {
                    if (driver_count == MAXIMUM_FILTER_DRIVERS)
                    {
                        snprintf(words, capacity, "its config names more than %u filter drivers (MAXIMUM_FILTER_DRIVERS)", MAXIMUM_FILTER_DRIVERS);
                        return nullptr;
                    }
                    drivers[driver_count++].name = name;
                }
                _driver_t *driver = &drivers[found];
                driver->repository = driver->repository || _scope_is_repository(scope);
                for (uint32_t index = 0; index < PYCO_COUNT_OF(_DRIVER_KEYS); index++)
                {
                    if (!string_equals(field, string(_DRIVER_KEYS[index])))
                    {
                        continue;
                    }
                    driver->repository_field[index] = driver->repository_field[index] || _scope_is_repository(scope);
                    if (_scope_is_person(scope))
                    {
                        driver->person[index] = value;
                        driver->person_set[index] = true;
                    }
                }
            }
            // Sized whole, then written: the record, the entries, the count's text and each pair's.
            uint32_t neutralised = 0;
            uint32_t entry_count = 0;
            size_t text_bytes = 32; // "GIT_CONFIG_COUNT=<n>"
            for (uint32_t index = 0; index < driver_count; index++)
            {
                if (!drivers[index].repository)
                {
                    continue;
                }
                neutralised++;
                for (uint32_t pair = 0; pair < 4; pair++)
                {
                    if (pair < 3 && !drivers[index].repository_field[pair])
                    {
                        continue;
                    }
                    size_t value_bytes = pair < 3 && drivers[index].person_set[pair] ? drivers[index].person[pair].length : 5; // "false" at most otherwise
                    text_bytes += 2 * 32 + drivers[index].name.length + 16 + value_bytes;
                    entry_count += 2;
                }
            }
            size_t bytes = sizeof(_stops_t) + (size_t)entry_count * sizeof(const char *) + text_bytes;
            _stops_t *stops = (_stops_t *)allocate(state->allocator, bytes, alignof(_stops_t));
            if (!stops)
            {
                snprintf(words, capacity, "the room for its stops was refused");
                *refused = true;
                return nullptr;
            }
            *stops = {};
            stops->holders = 1;
            stops->stopped = stopped | (neutralised ? STOPPED_FILTERS : 0);
            stops->bytes = bytes;
            stops->entries = (const char **)(stops + 1);
            char *text = (char *)(stops->entries + entry_count);
            char *text_end = (char *)stops + bytes;
            uint32_t pair_number = 5; // after the stops' own: rules.cpp's pairs_stopped
            for (uint32_t index = 0; index < driver_count; index++)
            {
                const _driver_t &driver = drivers[index];
                if (!driver.repository)
                {
                    continue;
                }
                for (uint32_t pair = 0; pair < 4; pair++)
                {
                    if (pair < 3 && !driver.repository_field[pair])
                    {
                        continue; // not the repository's: the person's own, or git's default, stands
                    }
                    const char *field = pair < 3 ? _DRIVER_KEYS[pair] : "required";
                    string_t value = pair < 3 ? (driver.person_set[pair] ? driver.person[pair] : string_t{}) : string("false");
                    stops->entries[stops->entry_count++] = text;
                    text += snprintf(text, (size_t)(text_end - text), "GIT_CONFIG_KEY_%u=filter.%.*s.%s", pair_number, (int)driver.name.length, driver.name.data, field) + 1;
                    stops->entries[stops->entry_count++] = text;
                    text += snprintf(text, (size_t)(text_end - text), "GIT_CONFIG_VALUE_%u=%.*s", pair_number, (int)value.length, value.data) + 1;
                    pair_number++;
                }
            }
            stops->count = text;
            snprintf(text, (size_t)(text_end - text), "GIT_CONFIG_COUNT=%u", pair_number);
            return stops;
        }

        // A trusted repository's: no pairs, nothing stopped.
        static _stops_t *_stops_trusted(git_context_t *state)
        {
            _stops_t *stops = (_stops_t *)allocate(state->allocator, sizeof(_stops_t), alignof(_stops_t));
            if (stops)
            {
                *stops = {};
                stops->holders = 1;
                stops->trusted = true;
                stops->bytes = sizeof(_stops_t);
            }
            return stops;
        }

        void _repository_free(git_context_t *state, _repository_slot_t *slot)
        {
            _batch_free(state, slot);           // its cat-file let go, and every blob still asked of it failed in words
            _stops_release(state, slot->stops); // a request still running holds its own
            _free_text(state->allocator, slot->root);
            _free_text(state->allocator, slot->git_directory);
            _free_text(state->allocator, slot->common_directory);
            *slot = {};
        }

        // Under the lock: a repository held, or null.
        static _repository_slot_t *_held(git_context_t *state, repository_t repository) { return pool_get(&state->repositories, repository.handle); }

        repository_t open(context_t context, const char *directory, bool *out_no_work_tree, bool *refused, const open_options_t &options)
        {
            if (out_no_work_tree)
            {
                *out_no_work_tree = false;
            }
            if (refused)
            {
                *refused = false;
            }
            git_context_t *state = _context(context);
            if (!state || !directory || !directory[0])
            {
                set_error("git::open: %s", !state ? "no such context" : "no directory");
                return {};
            }
            // Read-only, so no optional lock; --path-format=absolute (2.31) makes the common directory absolute as
            // the others are, and must come before the options it applies to.
            const char *arguments[] = {"--no-optional-locks", "rev-parse", "--path-format=absolute", "--show-toplevel", "--absolute-git-dir", "--git-common-dir", "--show-object-format"};
            // **A directory in no work tree is an answer, not a failure**: an app asks of folders that are in
            // none as a matter of course, and set_error logs. Told from a failure by git's own words, so asked in the C
            // locale (_no_work_tree_said).
            _ran_t ran = {};
            bool started = _run(state, directory, arguments, PYCO_COUNT_OF(arguments), &ran, "LC_ALL=C");
            _discovered_t discovered = {};
            char words[256];
            if (ran.refused)
            {
                // A room refused - its arguments, or what git said - is no answer about the directory.
                _ran_words(ran, words, sizeof(words));
                set_error("git::open(%s): %s", directory, words);
                _ran_free(state, &ran);
                if (refused)
                {
                    *refused = true;
                }
                return {};
            }
            if (!started || ran.code != 0)
            {
                if (started && _no_work_tree_said(ran.error))
                {
                    if (out_no_work_tree)
                    {
                        *out_no_work_tree = true;
                    }
                    _ran_free(state, &ran);
                    return {};
                }
                _ran_words(ran, words, sizeof(words));
                set_error("git::open(%s): %s", directory, words);
                _ran_free(state, &ran);
                return {};
            }
            if (!_discovery_parse(ran.output, ran.length, &discovered))
            {
                set_error("git::open(%s): rev-parse's answer is not four absolute paths and an object format - a path with a newline in it is refused", directory);
                _ran_free(state, &ran);
                return {};
            }
            // **Its stops, fixed for the handle's life** (open_options_t): trusted, or the repository's own filter
            // drivers listed - with every stop, so the listing starts nothing - and neutralised in every command after.
            // A listing that fails, or names past MAXIMUM_FILTER_DRIVERS, is no handle: nothing is ever run unstopped.
            _stops_t *stops = nullptr;
            bool stops_refused = false;
            if (options.trusted)
            {
                stops = _stops_trusted(state);
                stops_refused = !stops;
                snprintf(words, sizeof(words), "the room for its stops was refused");
            }
            else
            {
                const char *listing[] = {"--no-optional-locks", "config", "--null", "--show-scope", "--get-regexp", "^(filter\\..+\\.(clean|smudge|process|required)|core\\.fsmonitor|extensions\\.partialclone)$"};
                _ran_t listed = {};
                bool listed_started = _run(state, directory, listing, PYCO_COUNT_OF(listing), &listed);
                if (listed.refused)
                {
                    stops_refused = true;
                    _ran_words(listed, words, sizeof(words));
                }
                else if (!listed_started || (listed.code != 0 && !(listed.code == 1 && listed.length == 0))) // 1 with nothing said: no key matched
                {
                    char said[192];
                    _ran_words(listed, said, sizeof(said));
                    snprintf(words, sizeof(words), "its config could not be listed, so nothing is run in it: %s", said);
                }
                else
                {
                    stops = _stops_listed(state, listed.output ? listed.output : "", listed.length, words, sizeof(words), &stops_refused);
                }
                _ran_free(state, &listed);
            }
            if (!stops)
            {
                set_error("git::open(%s): %s", directory, words);
                _ran_free(state, &ran);
                if (refused)
                {
                    *refused = stops_refused;
                }
                return {};
            }
            lock(state->mutex);
            handle_t handle = pool_alloc(&state->repositories);
            _repository_slot_t *slot = handle_is_valid(handle) ? pool_get(&state->repositories, handle) : nullptr;
            bool held = false;
            if (slot)
            {
                slot->root = _copy(state->allocator, discovered.root);
                slot->git_directory = _copy(state->allocator, discovered.git_directory);
                slot->common_directory = _copy(state->allocator, discovered.common_directory);
                slot->object_format = discovered.object_format;
                slot->stops = stops;
                stops = nullptr; // the slot's now: let go with it
                held = slot->root && slot->git_directory && slot->common_directory;
                if (!held)
                {
                    _repository_free(state, slot); // a record with a path missing is no repository
                    pool_release(&state->repositories, handle);
                }
            }
            _stops_release(state, stops); // no slot took them
            unlock(state->mutex);
            _ran_free(state, &ran);
            if (!slot)
            {
                set_error("git::open(%s): too many repositories open (MAXIMUM_REPOSITORIES = %u)", directory, MAXIMUM_REPOSITORIES);
                return {};
            }
            if (!held)
            {
                set_error("git::open(%s): the room for its paths was refused", directory);
                if (refused)
                {
                    *refused = true;
                }
                return {};
            }
            return {handle};
        }

        void close(context_t context, repository_t repository)
        {
            git_context_t *state = _context(context);
            if (!state)
            {
                return;
            }
            lock(state->mutex);
            _requests_closed(state, repository); // what it still runs ends here, in words (pyco_git D2)
            _repository_slot_t *slot = _held(state, repository);
            if (slot)
            {
                _repository_free(state, slot); // its cat-file and the blobs asked of it, the same way
                pool_release(&state->repositories, repository.handle);
            }
            unlock(state->mutex);
        }

        bool is_valid(context_t context, repository_t repository)
        {
            git_context_t *state = _context(context);
            if (!state)
            {
                return false;
            }
            lock(state->mutex);
            bool held = _held(state, repository) != nullptr;
            unlock(state->mutex);
            return held;
        }

        // A field of a repository held, read under the lock; the strings live until close.
        static _repository_slot_t _fields(context_t context, repository_t repository)
        {
            git_context_t *state = _context(context);
            _repository_slot_t fields = {};
            if (state)
            {
                lock(state->mutex);
                _repository_slot_t *slot = _held(state, repository);
                if (slot)
                {
                    fields = *slot;
                }
                unlock(state->mutex);
            }
            return fields;
        }

        const char *root(context_t context, repository_t repository) { return _fields(context, repository).root; }

        const char *git_directory(context_t context, repository_t repository) { return _fields(context, repository).git_directory; }

        const char *common_directory(context_t context, repository_t repository) { return _fields(context, repository).common_directory; }

        object_format_t object_format(context_t context, repository_t repository) { return _fields(context, repository).object_format; }

        bool trusted(context_t context, repository_t repository)
        {
            git_context_t *state = _context(context);
            bool answer = false;
            if (state)
            {
                lock(state->mutex);
                _repository_slot_t *slot = _held(state, repository);
                answer = slot && slot->stops && slot->stops->trusted;
                unlock(state->mutex);
            }
            return answer;
        }

        uint32_t stopped(context_t context, repository_t repository)
        {
            git_context_t *state = _context(context);
            uint32_t answer = 0;
            if (state)
            {
                lock(state->mutex);
                _repository_slot_t *slot = _held(state, repository);
                answer = slot && slot->stops ? slot->stops->stopped : 0;
                unlock(state->mutex);
            }
            return answer;
        }

        uint32_t object_name_length(context_t context, repository_t repository)
        {
            _repository_slot_t fields = _fields(context, repository);
            if (!fields.root)
            {
                return 0;
            }
            return fields.object_format == object_format_t::sha256 ? 64 : 40;
        }
    } // namespace git
} // namespace pyco
