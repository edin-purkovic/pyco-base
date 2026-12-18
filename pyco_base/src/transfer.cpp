// transfer.cpp - a file or a folder copied or moved whole (pyco_base.h, filesystem).
//
// A transfer is a cursor pulled as the walk is: with no jobs context `poll` does a slice of the work on the calling
// thread; with one, a job does a slice and queues the next, one at a time. Its phases:
// - begin: the paths split and bounded, the source and the destination's directory opened, the destination asked for
//   (there: refused), the identity of every directory above the destination asked against a folder's (into itself:
//   refused), and a move tried as one exclusive rename - done there, unless it crosses volumes;
// - listing: the source walked whole by pyco base's walk, through no link, into a snapshot - what cannot be copied is
//   refused here, before anything is made, and a pipe is never opened;
// - making: the staging made beside the destination, then each entry under it from the snapshot, by descriptors opened
//   through no link (macOS O_NOFOLLOW_ANY);
// - finishing: each directory's own mode, times and attributes, deepest first - every entry made in a directory
//   changes its time, and its mode may forbid the making - the staging's own last;
// - placing: a move's original renamed aside, then the staging renamed to the destination, both exclusive;
// - removing: a move's original, set aside, removed from the snapshot, deepest first.
// A failure or a cancel undoes what was done: the original renamed back, the staging removed from the snapshot. **Only
// what the snapshot names is removed**, so a file put into the source after it was listed - which the copy does not
// hold - stops the removal of the original set aside and is named in `left`, never lost.
#include "internal.h"
#include <stdio.h>
#include <string.h>

#if defined(_WIN32)
#include <errno.h>
#include <windows.h>
#else
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <sys/random.h> // getentropy: a staging name nobody can guess or race
#include <sys/stat.h>
#include <unistd.h>
#if defined(__APPLE__)
#include <copyfile.h>      // fcopyfile: a file's bytes and what the platform keeps of it, where no clone can be made
#include <sys/clonefile.h> // fclonefileat: a copy on one APFS volume that costs no space
#elif defined(__linux__)
#include <linux/fs.h>      // FICLONE
#include <linux/openat2.h> // RESOLVE_NO_SYMLINKS: macOS's O_NOFOLLOW_ANY
#include <sys/ioctl.h>
#include <sys/syscall.h>
#include <sys/xattr.h>
#endif
#endif

namespace pyco
{
    namespace filesystem
    {
        static _transfer_faults_t g_transfer_faults; // a case's (internal.h): copied into a transfer at its open

        void _transfer_faults_set(const _transfer_faults_t &faults) { g_transfer_faults = faults; }

        constexpr uint32_t TRANSFER_NAME_ATTEMPTS = 16;    // fresh names tried for a staging or an aside when one is taken
        constexpr uint32_t TRANSFER_HEX_DIGITS = 8;        // the random part of such a name
        constexpr uint32_t TRANSFER_COPY_BLOCK = 1u << 20; // a file's copy, written at most this at a time: a cancel heard within one
        constexpr uint32_t TRANSFER_NAME_MAXIMUM = 255;    // a name's bytes, at most, on every volume this runs on
        static const char *const STAGING_SUFFIX = ".copying";
        static const char *const ASIDE_SUFFIX = ".moving";

        enum class _transfer_phase_t : uint32_t
        {
            begin = 0,
            listing,
            making,
            finishing,
            placing,
            removing,
            ended,
        };

        enum class _transfer_kind_t : uint32_t
        {
            file = 0,
            directory,
            link,
        };

        struct _transfer_entry_t
        {
            uint32_t path;      // offset into `names`: relative to the source's top, '/' separated, zero-terminated
            uint32_t length;    // its bytes
            uint32_t directory; // the length of its directory's part of `path`: 0 for one at the top
            _transfer_kind_t kind;
            uint64_t size; // a file's, as listed
            // **What was copied** (a file's, at the status asked before its copy): a move removes the original's file only
            // while it is still this - its identity, size and modification time - so a write after its copy is kept.
            uint64_t copied_identity;
            uint64_t copied_size;
            int64_t copied_time;
        };

#if !defined(_WIN32)
        // What a directory opened for the entries in it is given: nothing (the source's), its owner's rights added (the
        // original set aside, emptied to be removed: a directory of it that cannot be written would keep its entries), or
        // its owner's alone (the staging's, made and removed by the transfer).
        enum class _transfer_rights_t : uint32_t
        {
            kept = 0,
            owners,
            ours,
        };

        // A directory of the source, of the staging or of the original set aside, opened through no link, kept while the
        // entries after it are in it (a directory's entries come together).
        struct _transfer_folder_t
        {
            int descriptor; // -1: none
            uint32_t path;  // the entry whose directory it is: its path's offset into `names`
            uint32_t length;
        };
#endif

        struct _transfer_state_t
        {
            allocator_t *allocator;
            jobs::context_t jobs;
            uint32_t entries_per_step;
            bool move;
            _transfer_faults_t faults;
            char from[MAXIMUM_PATH]; // as given, its trailing separators off
            char to[MAXIMUM_PATH];
            uint32_t from_name; // where its last name starts
            uint32_t to_name;
            char staging_name[TRANSFER_NAME_MAXIMUM + 1]; // in `to`'s directory: .name.XXXXXXXX.copying
            char aside_name[TRANSFER_NAME_MAXIMUM + 1];   // in `from`'s directory: .name.XXXXXXXX.moving
            size_t bound;                                 // every path's length is below it
            size_t longest;                               // the longest of the four tops a snapshot's path is joined to
            transfer_cause_t opened;                      // found at open (a path too long to keep), answered at the first step
            _transfer_phase_t phase;
            _transfer_kind_t kind; // the source's top
            uint64_t source_device;
            walk_t walk;
            bool walking;
            list_t<_transfer_entry_t> entries;
            list_t<char> names;
            uint32_t at;   // the phase's next entry
            uint32_t made; // entries the making began: what the staging's removal undoes
            bool staging_made;
            bool aside_made;
            bool placed;           // the staging is the destination
            bool by_copy;          // a move between volumes
            uint32_t writes;       // the current file's writes, for the faults
            int write_fault;       // the errno a fault answered a write with
            uint64_t bytes_kept;   // the bytes of the files copied before the current one
            _transfer_entry_t top; // the source's top as an entry: a single file's copied identity, size and time
            bool changed_kept;     // a file of a moved original changed after its copy: kept, never removed
            bool removal_kept;     // an entry of a moved original not removed: its top stays, named in `left`
#if !defined(_WIN32)
            int from_directory; // `from`'s directory, opened as the person spelled it
            int to_directory;
            int source;  // a directory source's top
            int staging; // a directory's staging, or the original set aside while it is removed
            _transfer_folder_t source_folder;
            _transfer_folder_t made_folder;
#endif
            atomic_int32_t cancel_asked;
            atomic_int32_t ended; // 0 running; else the transfer_state_t it ended in
            atomic_int32_t stalled;
            atomic_int64_t entries_done;
            atomic_int64_t entries_total;
            atomic_int64_t bytes_done;
            atomic_int64_t bytes_total;
            jobs::wait_group_t group;
            transfer_answer_t answer; // written before `ended`, read after it
        };

        // ---- the answer ------------------------------------------------------------------------

        static const char *_reason(transfer_cause_t cause)
        {
            switch (cause)
            {
            case transfer_cause_t::none:
                return "";
            case transfer_cause_t::exists:
                return "something is there already";
            case transfer_cause_t::inside_itself:
                return "a folder cannot go into itself";
            case transfer_cause_t::special:
                return "a pipe, a socket or a device cannot be copied";
            case transfer_cause_t::mount:
                return "another volume is mounted inside it";
            case transfer_cause_t::too_long:
                return "a path would be longer than a path may be";
            case transfer_cause_t::missing:
                return "it is not there";
            case transfer_cause_t::permission:
                return "permission refused";
            case transfer_cause_t::full:
                return "the volume is full";
            case transfer_cause_t::refused:
                return "the room for it was refused";
            case transfer_cause_t::changed:
                return "the source changed under the copy";
            case transfer_cause_t::cancelled:
                return "cancelled";
            case transfer_cause_t::other:
                return "";
            }
            return "";
        }

        // What an error number says of a transfer. `listed`: it was met reading the source's entries, where a name gone
        // or turned into a link (ELOOP, O_NOFOLLOW_ANY's answer) is the source changed since it was listed.
        static transfer_cause_t _cause_of(int code, bool listed)
        {
            switch (code)
            {
            case EEXIST:
            case ENOTEMPTY:
                return listed ? transfer_cause_t::changed : transfer_cause_t::exists;
            case ENOENT:
            case ENOTDIR:
            case ELOOP:
                return listed ? transfer_cause_t::changed : transfer_cause_t::missing;
            case EACCES:
            case EPERM:
            case EROFS:
                return transfer_cause_t::permission;
            case ENOSPC:
#if defined(EDQUOT)
            case EDQUOT:
#endif
                return transfer_cause_t::full;
            case ENOMEM:
                return transfer_cause_t::refused;
            case ENAMETOOLONG:
                return transfer_cause_t::too_long;
            case ECANCELED:
                return transfer_cause_t::cancelled;
            default:
                return transfer_cause_t::other;
            }
        }

        static void _error_text(int code, char *out, size_t capacity)
        {
#if defined(_WIN32)
            strerror_s(out, capacity, code);
#elif defined(__linux__) && defined(_GNU_SOURCE)
            const char *text = strerror_r(code, out, capacity); // GNU's: its own text, or `out`
            if (text != out)
            {
                snprintf(out, capacity, "%s", text);
            }
#else
            if (strerror_r(code, out, capacity) != 0)
            {
                snprintf(out, capacity, "error %d", code);
            }
#endif
        }

        // The answer written, bounded to its own size: the cause, where (`base` and the entry's path joined), and the words.
        static void _say(_transfer_state_t *state, transfer_cause_t cause, const char *base, const char *relative, int code)
        {
            transfer_answer_t *answer = &state->answer;
            answer->cause = cause;
            if (base)
            {
                snprintf(answer->where, sizeof(answer->where), "%s%s%s", base, relative && relative[0] ? "/" : "", relative ? relative : "");
            }
            char words[256];
            snprintf(words, sizeof(words), "%s", _reason(cause));
            if (!words[0] && code)
            {
                _error_text(code, words, sizeof(words));
            }
            snprintf(answer->message, sizeof(answer->message), "filesystem::%s(%s -> %s): %s%s%s", state->move ? "move" : "copy", state->from, state->to, words,
                     answer->where[0] ? " at " : "", answer->where);
        }

        static void _end(_transfer_state_t *state, transfer_state_t result)
        {
            state->phase = _transfer_phase_t::ended;
            atomic_store(&state->ended, (int32_t)result + 1);
        }

        static bool _cancel_taken(_transfer_state_t *state) { return atomic_load(&state->cancel_asked) != 0; }

        static const char *_entry_path(const _transfer_state_t *state, const _transfer_entry_t &entry) { return state->names.data + entry.path; }

        // ---- the platform's half: declared here, one body for POSIX and one for Windows below -----------------

        static void _platform_begin(_transfer_state_t *state);
        static transfer_cause_t _platform_listed_directory(_transfer_state_t *state, const char *path, int *code);
        static bool _platform_make_top(_transfer_state_t *state);
        static bool _platform_make(_transfer_state_t *state, _transfer_entry_t &entry);
        static bool _platform_finish(_transfer_state_t *state, const _transfer_entry_t *entry); // null: the top
        static bool _platform_place(_transfer_state_t *state);
        static bool _platform_remove_entry(_transfer_state_t *state, bool staging, const _transfer_entry_t &entry);
        static bool _platform_remove_top(_transfer_state_t *state, bool staging);
        static bool _platform_restore(_transfer_state_t *state);        // a move's original set aside, renamed back
        static void _platform_forget_staging(_transfer_state_t *state); // its handles let go: a removal opens it again, its own
        static void _platform_release(_transfer_state_t *state);
        static void _transfer_job(void *user_data, uint32_t worker_index);

        // A name nobody can guess, made fresh at each attempt: ".name.XXXXXXXX<suffix>". False where no randomness came.
        static bool _fresh_name(char *out, size_t capacity, const char *name, const char *suffix)
        {
            uint8_t random[TRANSFER_HEX_DIGITS / 2];
#if defined(_WIN32)
            // Narrower, as the save's Windows staging name is (filesystem.cpp): the first Windows build makes it random.
            static atomic_int32_t counter;
            uint32_t value = (uint32_t)GetTickCount() ^ ((uint32_t)GetCurrentProcessId() << 8) ^ (uint32_t)atomic_add(&counter, 1);
            memcpy(random, &value, sizeof(random));
#else
            if (::getentropy(random, sizeof(random)) != 0)
            {
                return false;
            }
#endif
            snprintf(out, capacity, ".%s.%02x%02x%02x%02x%s", name, random[0], random[1], random[2], random[3], suffix);
            return true;
        }

        // `_fresh_name`'s shape read back (pyco_base.h): a leading dot, a name of at least one byte, a dot,
        // TRANSFER_HEX_DIGITS lowercase hexadecimal digits as `%02x` writes them, and one of the two suffixes - the same
        // constants, one rule. Bounded: a leaf is at most TRANSFER_NAME_MAXIMUM bytes, and one longer is no transfer's.
        bool transfer_in_flight(const char *name)
        {
            if (!name || name[0] != '.')
            {
                return false;
            }
            size_t length = strnlen(name, TRANSFER_NAME_MAXIMUM + 1);
            if (length > TRANSFER_NAME_MAXIMUM)
            {
                return false;
            }
            for (size_t index = 0; index < length; index++)
            {
                if (_is_os_separator(name[index]))
                {
                    return false; // a path, not a leaf
                }
            }
            const char *const suffixes[] = {STAGING_SUFFIX, ASIDE_SUFFIX};
            for (uint32_t which = 0; which < PYCO_COUNT_OF(suffixes); which++)
            {
                size_t suffix_length = strlen(suffixes[which]);
                // the leading dot, a name's one byte at least, the dot before the digits, the digits, the suffix
                if (length < 3 + TRANSFER_HEX_DIGITS + suffix_length || memcmp(name + length - suffix_length, suffixes[which], suffix_length) != 0)
                {
                    continue;
                }
                const char *digits = name + length - suffix_length - TRANSFER_HEX_DIGITS;
                bool hexadecimal = digits[-1] == '.';
                for (uint32_t digit = 0; hexadecimal && digit < TRANSFER_HEX_DIGITS; digit++)
                {
                    char character = digits[digit];
                    hexadecimal = (character >= '0' && character <= '9') || (character >= 'a' && character <= 'f');
                }
                if (hexadecimal)
                {
                    return true;
                }
            }
            return false;
        }

        // ---- the whole-or-nothing undo ----------------------------------------------------------------

        // The staging removed from the snapshot, deepest first - each entry the making began, the one it failed in too -
        // and then its top. False, with `left` named, where it could not be.
        static void _remove_staging(_transfer_state_t *state)
        {
            if (!state->staging_made)
            {
                return;
            }
            _platform_forget_staging(state);
            bool removed = !state->faults.removal;
            uint32_t count = state->made < state->entries.length ? state->made : state->entries.length;
            for (uint32_t index = count; !state->faults.removal && index > 0; index--)
            {
                removed = _platform_remove_entry(state, true, state->entries.data[index - 1]) && removed; // every one tried
            }
            removed = removed && _platform_remove_top(state, true);
            if (removed)
            {
                state->staging_made = false;
                return;
            }
            size_t directory_length = state->to_name;
            snprintf(state->answer.left, sizeof(state->answer.left), "%.*s%s", (int)directory_length, state->to, state->staging_name);
        }

        // A failure or a cancel: said, undone, ended. The first cause stands: an undo that fails names what it left.
        static void _fail(_transfer_state_t *state, transfer_cause_t cause, const char *base, const char *relative, int code)
        {
            _say(state, cause, base, relative, code);
            if (state->aside_made && !state->placed)
            {
                if (_platform_restore(state))
                {
                    state->aside_made = false;
                }
                else
                {
                    snprintf(state->answer.left, sizeof(state->answer.left), "%.*s%s", (int)state->from_name, state->from, state->aside_name);
                }
            }
            if (!state->placed)
            {
                _remove_staging(state);
            }
            if (state->walking)
            {
                close(&state->walk);
                state->walking = false;
            }
            _platform_release(state);
            _end(state, cause == transfer_cause_t::cancelled ? transfer_state_t::cancelled : transfer_state_t::failed);
        }

        // A platform call's failure, its error number read as a cause: `listed` on the source's side.
        static bool _failed_with(_transfer_state_t *state, int code, bool listed, const char *relative)
        {
            if (code == ECANCELED || _cancel_taken(state))
            {
                _fail(state, transfer_cause_t::cancelled, nullptr, nullptr, 0);
                return false;
            }
            const char *base = listed ? state->from : state->to;
            _fail(state, _cause_of(code, listed), base, relative, code);
            return false;
        }

        // ---- listing: the snapshot ------------------------------------------------------------------------

        static bool _snapshot_add(_transfer_state_t *state, string_t path, _transfer_kind_t kind, uint64_t size)
        {
            uint32_t directory = path.length;
            while (directory > 0 && path.data[directory - 1] != '/')
            {
                directory--;
            }
            directory = directory > 0 ? directory - 1 : 0;
            uint32_t offset = state->names.length;
            if (!list_reserve(&state->names, offset + path.length + 1) || !list_reserve_more(&state->entries, 1))
            {
                return false;
            }
            memcpy(state->names.data + offset, path.data, path.length);
            state->names.data[offset + path.length] = 0;
            state->names.length = offset + path.length + 1;
            _transfer_entry_t entry = {};
            entry.path = offset;
            entry.length = path.length;
            entry.directory = directory;
            entry.kind = kind;
            entry.size = size;
            list_push_reserved(&state->entries) = entry;
            return true;
        }

        static void _listing_done(_transfer_state_t *state)
        {
            if (state->walking)
            {
                close(&state->walk);
                state->walking = false;
            }
            int64_t bytes = 0;
            for (uint32_t index = 0; index < state->entries.length; index++)
            {
                bytes += (int64_t)state->entries.data[index].size;
            }
            atomic_store(&state->bytes_total, atomic_load(&state->bytes_total) + bytes);
            atomic_store(&state->entries_total, (int64_t)state->entries.length + 1);
            state->phase = _transfer_phase_t::making;
            state->at = 0;
        }

        static void _list_step(_transfer_state_t *state)
        {
            for (uint32_t count = 0; count < state->entries_per_step; count++)
            {
                if (_cancel_taken(state))
                {
                    _fail(state, transfer_cause_t::cancelled, nullptr, nullptr, 0);
                    return;
                }
                walk_entry_t entry = {};
                walk_state_t walked = next(&state->walk, &entry, true);
                if (walked == walk_state_t::done)
                {
                    _listing_done(state);
                    return;
                }
                if (walked != walk_state_t::entry)
                {
                    _fail(state, transfer_cause_t::refused, state->from, nullptr, 0); // the walk fails on a refused room alone
                    return;
                }
                // The path's bytes on the stack for the answer: the entry's are the walk's until its next `next`.
                char path[MAXIMUM_PATH];
                snprintf(path, sizeof(path), "%.*s", (int)entry.path.length, entry.path.data);
                if (state->longest + 1 + entry.path.length >= state->bound)
                {
                    _fail(state, transfer_cause_t::too_long, state->from, path, 0);
                    return;
                }
                _transfer_kind_t kind = _transfer_kind_t::file;
                if (entry.is_link)
                {
                    kind = _transfer_kind_t::link;
                }
                else if (entry.kind == path_kind_t::directory)
                {
                    if (entry.unreadable)
                    {
                        _fail(state, transfer_cause_t::permission, state->from, path, 0);
                        return;
                    }
                    int code = 0;
                    transfer_cause_t cause = _platform_listed_directory(state, path, &code);
                    if (cause != transfer_cause_t::none)
                    {
                        _fail(state, cause, state->from, path, code);
                        return;
                    }
                    kind = _transfer_kind_t::directory;
                }
                else if (entry.kind == path_kind_t::none)
                {
                    _fail(state, transfer_cause_t::changed, state->from, path, 0); // gone between its listing and its status
                    return;
                }
                else if (entry.kind != path_kind_t::file)
                {
                    _fail(state, transfer_cause_t::special, state->from, path, 0);
                    return;
                }
                if (!_snapshot_add(state, entry.path, kind, kind == _transfer_kind_t::file ? entry.size : 0))
                {
                    _fail(state, transfer_cause_t::refused, state->from, path, ENOMEM);
                    return;
                }
            }
        }

        // ---- the steps ----------------------------------------------------------------------------------------

        static void _make_step(_transfer_state_t *state)
        {
            if (!state->staging_made)
            {
                if (_cancel_taken(state))
                {
                    _fail(state, transfer_cause_t::cancelled, nullptr, nullptr, 0);
                    return;
                }
                if (!_platform_make_top(state))
                {
                    return;
                }
                atomic_add(&state->entries_done, 1);
                if (state->kind == _transfer_kind_t::file)
                {
                    state->bytes_kept = (uint64_t)atomic_load(&state->bytes_total);
                    atomic_store(&state->bytes_done, (int64_t)state->bytes_kept);
                }
                return;
            }
            for (uint32_t count = 0; count < state->entries_per_step && state->at < state->entries.length; count++)
            {
                if (_cancel_taken(state))
                {
                    _fail(state, transfer_cause_t::cancelled, nullptr, nullptr, 0);
                    return;
                }
                _transfer_entry_t &entry = state->entries.data[state->at];
                state->made = state->at + 1; // begun: its removal undoes a part made too
                if (!_platform_make(state, entry))
                {
                    return;
                }
                state->bytes_kept += entry.size;
                atomic_store(&state->bytes_done, (int64_t)state->bytes_kept);
                atomic_add(&state->entries_done, 1);
                state->at++;
            }
            if (state->at == state->entries.length)
            {
                state->phase = _transfer_phase_t::finishing;
                state->at = state->entries.length;
            }
        }

        static void _finish_step(_transfer_state_t *state)
        {
            for (uint32_t count = 0; count < state->entries_per_step && state->at > 0; count++)
            {
                const _transfer_entry_t &entry = state->entries.data[state->at - 1];
                if (entry.kind == _transfer_kind_t::directory && !_platform_finish(state, &entry))
                {
                    return;
                }
                state->at--;
            }
            if (state->at == 0)
            {
                if (state->kind == _transfer_kind_t::directory && !_platform_finish(state, nullptr))
                {
                    return;
                }
                state->phase = _transfer_phase_t::placing;
            }
        }

        static void _place_step(_transfer_state_t *state)
        {
            if (_cancel_taken(state))
            {
                _fail(state, transfer_cause_t::cancelled, nullptr, nullptr, 0);
                return;
            }
            if (!_platform_place(state))
            {
                return;
            }
            state->placed = true;
            state->staging_made = false;
            if (state->move)
            {
                state->phase = _transfer_phase_t::removing;
                state->at = state->entries.length;
                return;
            }
            _platform_release(state);
            _end(state, transfer_state_t::done);
        }

        // A move's original, set aside, removed from the snapshot, every entry tried. The move is done whatever this meets:
        // what could not be removed - a file written after its copy, kept with its new bytes; one put into the source after
        // it was listed, which the copy does not hold; one the original's permissions keep - stays in the original set
        // aside, named in `left`.
        static void _remove_step(_transfer_state_t *state)
        {
            for (uint32_t count = 0; !state->faults.removal && count < state->entries_per_step && state->at > 0; count++)
            {
                state->removal_kept = !_platform_remove_entry(state, false, state->entries.data[state->at - 1]) || state->removal_kept;
                state->at--;
            }
            if (!state->faults.removal && state->at > 0)
            {
                return;
            }
            bool removed = !state->faults.removal && !state->removal_kept && _platform_remove_top(state, false);
            if (removed)
            {
                state->aside_made = false;
            }
            else
            {
                snprintf(state->answer.left, sizeof(state->answer.left), "%.*s%s", (int)state->from_name, state->from, state->aside_name);
                snprintf(state->answer.message, sizeof(state->answer.message), "filesystem::move(%s -> %s): moved, and the original could not be removed whole%s: %s", state->from,
                         state->to, state->changed_kept ? " - files changed after their copy were kept" : "", state->answer.left);
            }
            _platform_release(state);
            _end(state, transfer_state_t::done);
        }

        static void _transfer_step(_transfer_state_t *state)
        {
            switch (state->phase)
            {
            case _transfer_phase_t::begin:
                if (state->opened != transfer_cause_t::none)
                {
                    _fail(state, state->opened, nullptr, nullptr, 0);
                    return;
                }
                if (_cancel_taken(state))
                {
                    _fail(state, transfer_cause_t::cancelled, nullptr, nullptr, 0);
                    return;
                }
                _platform_begin(state);
                return;
            case _transfer_phase_t::listing:
                _list_step(state);
                return;
            case _transfer_phase_t::making:
                _make_step(state);
                return;
            case _transfer_phase_t::finishing:
                _finish_step(state);
                return;
            case _transfer_phase_t::placing:
                _place_step(state);
                return;
            case _transfer_phase_t::removing:
                _remove_step(state);
                return;
            case _transfer_phase_t::ended:
                return;
            }
        }

        // Begun by the platform's half: the bound, the tops' lengths and the listing - or, for a file or a link, a snapshot
        // of nothing below its top.
        static void _begin_listing(_transfer_state_t *state, uint64_t top_size)
        {
            size_t from_directory = state->from_name;
            size_t to_directory = state->to_name;
            size_t staging_length = to_directory + strlen(state->staging_name);
            size_t aside_length = state->move ? from_directory + strlen(state->aside_name) : 0;
            size_t longest = strlen(state->from);
            longest = strlen(state->to) > longest ? strlen(state->to) : longest;
            longest = staging_length > longest ? staging_length : longest;
            longest = aside_length > longest ? aside_length : longest;
            state->longest = longest;
            if (longest >= state->bound)
            {
                _fail(state, transfer_cause_t::too_long, nullptr, nullptr, 0);
                return;
            }
            atomic_store(&state->bytes_total, (int64_t)top_size);
            if (state->kind != _transfer_kind_t::directory)
            {
                _listing_done(state);
                return;
            }
            walk_description_t description = {};
            description.root = state->from;
            description.with_details = true; // a file's size, for the progress
            if (!open(state->allocator, description, &state->walk))
            {
                // The top was there a moment ago, a directory: a refused room, or the top gone since.
                _fail(state, filesystem::exists(state->from) ? transfer_cause_t::refused : transfer_cause_t::changed, state->from, nullptr, 0);
                return;
            }
            state->walking = true;
            state->phase = _transfer_phase_t::listing;
        }

        // ---- POSIX ------------------------------------------------------------------------------------------
#if !defined(_WIN32)
        static size_t _platform_bound() { return PATH_MAX < MAXIMUM_PATH ? (size_t)PATH_MAX : (size_t)MAXIMUM_PATH; }

        static int _rename_exclusive(int from_directory, const char *from, int to_directory, const char *to)
        {
#if defined(__APPLE__)
            return ::renameatx_np(from_directory, from, to_directory, to, RENAME_EXCL);
#elif defined(__linux__)
            return (int)::syscall(SYS_renameat2, from_directory, from, to_directory, to, RENAME_NOREPLACE); // written, not compiled here
#else
            errno = ENOTSUP;
            return -1;
#endif
        }

        static void _close_descriptor(int *descriptor)
        {
            if (*descriptor >= 0)
            {
                ::close(*descriptor);
            }
            *descriptor = -1;
        }

        static void _folder_drop(_transfer_folder_t *folder)
        {
            _close_descriptor(&folder->descriptor);
            folder->length = 0;
            folder->path = 0;
        }

        // `rights` given to a directory opened to make or remove what is in it. False with errno.
        static bool _give_rights(int descriptor, _transfer_rights_t rights)
        {
            struct stat status;
            switch (rights)
            {
            case _transfer_rights_t::kept:
                return true;
            case _transfer_rights_t::owners:
                return ::fstat(descriptor, &status) == 0 && ((status.st_mode & S_IRWXU) == S_IRWXU || ::fchmod(descriptor, (status.st_mode & 07777) | S_IRWXU) == 0);
            case _transfer_rights_t::ours:
                return ::fchmod(descriptor, 0700) == 0;
            }
            return true;
        }

        // The directory `entry` is in, under `top`: its descriptor, opened through no link, kept for the entries after it,
        // given `rights`. -1 with errno where it could not be opened.
        static int _folder_of(_transfer_state_t *state, _transfer_folder_t *folder, int top, const _transfer_entry_t &entry, _transfer_rights_t rights)
        {
            if (entry.directory == 0)
            {
                return top;
            }
            const char *path = _entry_path(state, entry);
            if (folder->descriptor >= 0 && folder->length == entry.directory && memcmp(state->names.data + folder->path, path, entry.directory) == 0)
            {
                return folder->descriptor;
            }
            _folder_drop(folder);
            char directory[MAXIMUM_PATH];
            snprintf(directory, sizeof(directory), "%.*s", (int)entry.directory, path);
            int descriptor = _open_no_links(top, directory, O_RDONLY | O_DIRECTORY);
            if (descriptor < 0)
            {
                return -1;
            }
            if (!_give_rights(descriptor, rights))
            {
                int code = errno;
                ::close(descriptor);
                errno = code;
                return -1;
            }
            folder->descriptor = descriptor;
            folder->path = entry.path;
            folder->length = entry.directory;
            return descriptor;
        }

        static const char *_leaf(const _transfer_state_t *state, const _transfer_entry_t &entry)
        {
            const char *path = _entry_path(state, entry);
            return entry.directory ? path + entry.directory + 1 : path;
        }

        // **Set-id bits are dropped**: a copy never carries one it did not ask for, as a clone carries none.
        static int _drop_set_id(int descriptor)
        {
            struct stat status;
            if (::fstat(descriptor, &status) != 0)
            {
                return errno;
            }
            if ((status.st_mode & (S_ISUID | S_ISGID)) && ::fchmod(descriptor, status.st_mode & 07777 & ~(mode_t)(S_ISUID | S_ISGID)) != 0)
            {
                return errno;
            }
            return 0;
        }

        static void _times_of(const struct stat &status, struct timespec times[2])
        {
#if defined(__APPLE__)
            times[0] = status.st_atimespec;
            times[1] = status.st_mtimespec;
#else
            times[0] = status.st_atim;
            times[1] = status.st_mtim;
#endif
        }

#if defined(__APPLE__)
        // fcopyfile's word at each write: the bytes so far, a cancel taken, and a case's faults.
        static int _copy_progress(int what, int stage, copyfile_state_t copy_state, const char *, const char *, void *user_data)
        {
            _transfer_state_t *state = (_transfer_state_t *)user_data;
            if (what != COPYFILE_COPY_DATA || stage != COPYFILE_PROGRESS)
            {
                return COPYFILE_CONTINUE;
            }
            state->writes++;
            if (state->faults.cancel_at && state->writes == state->faults.cancel_at)
            {
                atomic_store(&state->cancel_asked, 1);
            }
            if (state->faults.full_at && state->writes == state->faults.full_at)
            {
                state->write_fault = ENOSPC;
                return COPYFILE_QUIT;
            }
            if (_cancel_taken(state))
            {
                state->write_fault = ECANCELED;
                return COPYFILE_QUIT;
            }
            off_t copied = 0;
            if (copyfile_state_get(copy_state, COPYFILE_STATE_COPIED, &copied) == 0)
            {
                atomic_store(&state->bytes_done, (int64_t)(state->bytes_kept + (uint64_t)copied));
            }
            return COPYFILE_CONTINUE;
        }
#endif

#if defined(__linux__)
        // **Written and not compiled on the machine this is developed on.** The extended attributes (which carry the ACL
        // here), the mode and the times, onto what was made - as the save's `_save_give_metadata` gives them, the times
        // kept. security.* is the kernel's to refuse an unprivileged process, and that refusal alone is let pass.
        static int _linux_metadata(int from, int to)
        {
            ssize_t list_size = ::flistxattr(from, nullptr, 0);
            if (list_size < 0 && errno != ENOTSUP)
            {
                return errno;
            }
            char *names = list_size > 0 ? (char *)allocate(allocator_temporary(), (size_t)list_size + 1, 1) : nullptr;
            if (list_size > 0 && !names)
            {
                return ENOMEM;
            }
            list_size = list_size > 0 ? ::flistxattr(from, names, (size_t)list_size) : 0;
            for (ssize_t at = 0; list_size > 0 && at < list_size; at += (ssize_t)strlen(names + at) + 1)
            {
                const char *name = names + at;
                ssize_t value_size = ::fgetxattr(from, name, nullptr, 0);
                void *value = value_size >= 0 ? allocate(allocator_temporary(), (size_t)value_size + 1, 1) : nullptr;
                if (value_size < 0 || !value)
                {
                    return value_size < 0 ? errno : ENOMEM;
                }
                value_size = ::fgetxattr(from, name, value, (size_t)value_size);
                if (value_size < 0 || (::fsetxattr(to, name, value, (size_t)value_size, 0) != 0 && !(errno == EPERM && strncmp(name, "security.", 9) == 0)))
                {
                    return errno;
                }
            }
            struct stat status;
            if (::fstat(from, &status) != 0 || ::fchmod(to, status.st_mode & 07777 & ~(mode_t)(S_ISUID | S_ISGID)) != 0)
            {
                return errno;
            }
            struct timespec times[2];
            _times_of(status, times);
            return ::futimens(to, times) == 0 ? 0 : errno;
        }
#endif

        // What a file is, to tell later whether it is still the file that was copied: its identity, size and modification
        // time - never its change time, which the rename aside moves for a single file.
        static void _copied_as(const struct stat &status, _transfer_entry_t *copied)
        {
            struct timespec times[2];
            _times_of(status, times);
            copied->copied_identity = (uint64_t)status.st_ino;
            copied->copied_size = (uint64_t)status.st_size;
            copied->copied_time = (int64_t)times[1].tv_sec * 1000000000 + times[1].tv_nsec;
        }

        // Is `leaf` under `directory` still the file `entry` copied? Asked of a moved original's file before it is removed.
        static bool _still_copied(int directory, const char *leaf, const _transfer_entry_t &entry)
        {
            struct stat status;
            if (::fstatat(directory, leaf, &status, AT_SYMLINK_NOFOLLOW) != 0)
            {
                return false;
            }
            _transfer_entry_t now = {};
            _copied_as(status, &now);
            return now.copied_identity == entry.copied_identity && now.copied_size == entry.copied_size && now.copied_time == entry.copied_time;
        }

        // One file: `leaf` under `from_directory` onto `made_leaf` under `made_directory`, made exclusively. A clone where
        // the volume makes one; else the platform's copy, write by write. What it was when its copy began is kept in
        // `copied`. 0, or the error number - and `listed` set when it was the source's.
        static int _copy_file(_transfer_state_t *state, int from_directory, const char *leaf, int made_directory, const char *made_leaf, _transfer_entry_t *copied, bool *listed)
        {
            *listed = true;
            int source = ::openat(from_directory, leaf, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
            if (source < 0)
            {
                return errno;
            }
            struct stat status;
            if (::fstat(source, &status) != 0 || !S_ISREG(status.st_mode))
            {
                int code = S_ISREG(status.st_mode) ? errno : ENOENT; // no longer the file it was listed as: changed
                ::close(source);
                return code;
            }
            _copied_as(status, copied);
            *listed = false;
            state->writes = 0;
            state->write_fault = 0;
#if defined(__APPLE__)
            if (!state->faults.no_clone)
            {
                if (::fclonefileat(source, made_directory, made_leaf, 0) == 0)
                {
                    ::close(source); // its mode, times and attributes the source's, its set-id bits off (clonefile(2))
                    return 0;
                }
                if (errno != ENOTSUP && errno != EXDEV)
                {
                    int code = errno;
                    ::close(source);
                    return code;
                }
            }
            int made = ::openat(made_directory, made_leaf, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
            if (made < 0)
            {
                int code = errno;
                ::close(source);
                return code;
            }
            int code = 0;
            copyfile_state_t copy_state = copyfile_state_alloc();
            if (!copy_state)
            {
                code = ENOMEM; // the platform's room refused
            }
            else
            {
                uint32_t block = TRANSFER_COPY_BLOCK;
                copyfile_state_set(copy_state, COPYFILE_STATE_BSIZE, &block);
                copyfile_state_set(copy_state, COPYFILE_STATE_STATUS_CB, (const void *)&_copy_progress);
                copyfile_state_set(copy_state, COPYFILE_STATE_STATUS_CTX, state);
                if (::fcopyfile(source, made, copy_state, COPYFILE_ALL) != 0)
                {
                    code = state->write_fault ? state->write_fault : (errno ? errno : EIO);
                }
                copyfile_state_free(copy_state);
            }
            code = code ? code : _drop_set_id(made);
            ::close(made);
            ::close(source);
            return code;
#else
            // **Written and not compiled on the machine this is developed on**: a clone (FICLONE), else the kernel's copy
            // a block at a time, a cancel and the faults heard between blocks; then what the platform keeps.
            int made = ::openat(made_directory, made_leaf, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
            if (made < 0)
            {
                int code = errno;
                ::close(source);
                return code;
            }
            int code = 0;
#if defined(__linux__)
            if (state->faults.no_clone || ::ioctl(made, FICLONE, source) != 0)
            {
                off_t copied = 0;
                while (code == 0 && copied < status.st_size)
                {
                    state->writes++;
                    if (state->faults.cancel_at && state->writes == state->faults.cancel_at)
                    {
                        atomic_store(&state->cancel_asked, 1);
                    }
                    if (state->faults.full_at && state->writes == state->faults.full_at)
                    {
                        code = ENOSPC;
                        break;
                    }
                    if (_cancel_taken(state))
                    {
                        code = ECANCELED;
                        break;
                    }
                    ssize_t put = ::copy_file_range(source, nullptr, made, nullptr, TRANSFER_COPY_BLOCK, 0);
                    if (put < 0 && errno == EINTR)
                    {
                        continue;
                    }
                    if (put <= 0)
                    {
                        code = put < 0 ? errno : ENOENT; // shorter than listed: changed
                        break;
                    }
                    copied += put;
                    atomic_store(&state->bytes_done, (int64_t)(state->bytes_kept + (uint64_t)copied));
                }
            }
            code = code ? code : _linux_metadata(source, made);
#else
            code = ENOTSUP;
#endif
            ::close(made);
            ::close(source);
            return code;
#endif
        }

        // A link: its text as it was, never followed, and its times.
        static int _copy_link(int from_directory, const char *leaf, int made_directory, const char *made_leaf, bool *listed)
        {
            *listed = true;
            char text[MAXIMUM_PATH]; // on the stack: a room that cannot be refused
            ssize_t length = ::readlinkat(from_directory, leaf, text, sizeof(text) - 1);
            if (length < 0)
            {
                return errno == EINVAL ? ENOENT : errno; // no longer a link: changed
            }
            if ((size_t)length == sizeof(text) - 1)
            {
                return ENAMETOOLONG; // it filled the room and may have been cut, which readlinkat does not say: never a shorter link
            }
            text[length] = 0;
            struct stat status;
            if (::fstatat(from_directory, leaf, &status, AT_SYMLINK_NOFOLLOW) != 0)
            {
                return errno;
            }
            *listed = false;
            if (::symlinkat(text, made_directory, made_leaf) != 0)
            {
                return errno;
            }
            struct timespec times[2];
            _times_of(status, times);
            return ::utimensat(made_directory, made_leaf, times, AT_SYMLINK_NOFOLLOW) == 0 ? 0 : errno;
        }

        // The name at the destination is the source's own entry, spelled another way: the same device and inode, both tops'
        // directories one directory, and a directory (no second name of one is made) or a file with one link.
        static bool _same_entry(const _transfer_state_t *state, const struct stat &source, const struct stat &there)
        {
            if (there.st_dev != source.st_dev || there.st_ino != source.st_ino || !(S_ISDIR(source.st_mode) || source.st_nlink == 1))
            {
                return false;
            }
            struct stat from_directory;
            struct stat to_directory;
            return ::fstat(state->from_directory, &from_directory) == 0 && ::fstat(state->to_directory, &to_directory) == 0 && from_directory.st_dev == to_directory.st_dev && from_directory.st_ino == to_directory.st_ino;
        }

        static void _platform_begin(_transfer_state_t *state)
        {
            state->bound = _platform_bound();
            if (strlen(state->from) >= state->bound || strlen(state->to) >= state->bound)
            {
                _fail(state, transfer_cause_t::too_long, nullptr, nullptr, 0);
                return;
            }
            // Each top's directory as the person spelled it - a link on the way there is the spelling's, and followed.
            char directory[MAXIMUM_PATH];
            snprintf(directory, sizeof(directory), "%.*s", state->from_name ? (int)state->from_name : 1, state->from_name ? state->from : ".");
            state->from_directory = ::open(directory, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
            if (state->from_directory < 0)
            {
                int code = errno;
                _fail(state, _cause_of(code, false), directory, nullptr, code);
                return;
            }
            const char *from_leaf = state->from + state->from_name;
            const char *to_leaf = state->to + state->to_name;
            struct stat status;
            if (::fstatat(state->from_directory, from_leaf, &status, AT_SYMLINK_NOFOLLOW) != 0)
            {
                int code = errno;
                _fail(state, _cause_of(code, false), state->from, nullptr, code);
                return;
            }
            if (S_ISDIR(status.st_mode))
            {
                state->kind = _transfer_kind_t::directory;
            }
            else if (S_ISLNK(status.st_mode))
            {
                state->kind = _transfer_kind_t::link;
            }
            else if (S_ISREG(status.st_mode))
            {
                state->kind = _transfer_kind_t::file;
            }
            else
            {
                _fail(state, transfer_cause_t::special, state->from, nullptr, 0);
                return;
            }
            state->source_device = (uint64_t)status.st_dev;
            snprintf(directory, sizeof(directory), "%.*s", state->to_name ? (int)state->to_name : 1, state->to_name ? state->to : ".");
            state->to_directory = ::open(directory, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
            if (state->to_directory < 0)
            {
                int code = errno;
                _fail(state, _cause_of(code, false), directory, nullptr, code);
                return;
            }
            struct stat there;
            if (::fstatat(state->to_directory, to_leaf, &there, AT_SYMLINK_NOFOLLOW) == 0)
            {
                // **Another spelling of the source's own entry** - "a.txt" to "A.txt" on a disk that folds case, a name in
                // the other Unicode normalisation - is the one thing a move lands on: renamed in place by a plain rename,
                // which the exclusive one refuses as "there". One entry, not two names of one file: the same device and
                // inode, the same directory, and a directory or a file with one link - a hard link is an entry of its
                // own and stays refused, so a rename never succeeds by doing nothing.
                if (state->move && _same_entry(state, status, there))
                {
                    if (::renameat(state->from_directory, from_leaf, state->to_directory, to_leaf) != 0)
                    {
                        int code = errno;
                        _fail(state, _cause_of(code, false), state->to, nullptr, code);
                        return;
                    }
                    state->placed = true;
                    atomic_store(&state->entries_total, 1);
                    atomic_store(&state->entries_done, 1);
                    _platform_release(state);
                    _end(state, transfer_state_t::done);
                    return;
                }
                _fail(state, transfer_cause_t::exists, state->to, nullptr, 0);
                return;
            }
            if (errno != ENOENT)
            {
                int code = errno;
                _fail(state, _cause_of(code, false), state->to, nullptr, code);
                return;
            }
            if (state->kind == _transfer_kind_t::directory)
            {
                state->source = ::openat(state->from_directory, from_leaf, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
                if (state->source < 0)
                {
                    int code = errno;
                    _fail(state, _cause_of(code, true), state->from, nullptr, code);
                    return;
                }
                // **Into itself, by identity**: every directory from the destination's up to the root, through "..", which
                // the kernel answers across a volume's mount - never a spelling. Where one cannot be asked the look stops,
                // and the snapshot bounds the rest: one finite copy.
                int above = ::dup(state->to_directory);
                for (size_t level = 0; above >= 0 && level < state->bound / 2; level++)
                {
                    struct stat identity;
                    if (::fstat(above, &identity) != 0)
                    {
                        break;
                    }
                    if (identity.st_dev == status.st_dev && identity.st_ino == status.st_ino)
                    {
                        ::close(above);
                        _fail(state, transfer_cause_t::inside_itself, state->to, nullptr, 0);
                        return;
                    }
                    int parent = ::openat(above, "..", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
                    struct stat parent_identity;
                    bool top = parent < 0 || ::fstat(parent, &parent_identity) != 0 || (parent_identity.st_dev == identity.st_dev && parent_identity.st_ino == identity.st_ino);
                    ::close(above);
                    above = top ? -1 : parent;
                    if (top && parent >= 0)
                    {
                        ::close(parent);
                    }
                }
                _close_descriptor(&above);
            }
            // The two names the transfer may make, their lengths fixed now and their random part made fresh at each try.
            if (strlen(to_leaf) + 2 + TRANSFER_HEX_DIGITS + strlen(STAGING_SUFFIX) > TRANSFER_NAME_MAXIMUM ||
                (state->move && strlen(from_leaf) + 2 + TRANSFER_HEX_DIGITS + strlen(ASIDE_SUFFIX) > TRANSFER_NAME_MAXIMUM))
            {
                _fail(state, transfer_cause_t::too_long, state->to, nullptr, 0);
                return;
            }
            if (!_fresh_name(state->staging_name, sizeof(state->staging_name), to_leaf, STAGING_SUFFIX) ||
                (state->move && !_fresh_name(state->aside_name, sizeof(state->aside_name), from_leaf, ASIDE_SUFFIX)))
            {
                _fail(state, transfer_cause_t::other, nullptr, nullptr, errno);
                return;
            }
            if (state->move)
            {
                // **A move in one volume is one exclusive rename**: nothing over anything, atomic.
                int result = state->faults.cross_volume ? -1 : _rename_exclusive(state->from_directory, from_leaf, state->to_directory, to_leaf);
                int code = state->faults.cross_volume ? EXDEV : errno;
                if (result == 0)
                {
                    state->placed = true;
                    atomic_store(&state->entries_total, 1);
                    atomic_store(&state->entries_done, 1);
                    _platform_release(state);
                    _end(state, transfer_state_t::done);
                    return;
                }
                if (code != EXDEV)
                {
                    _fail(state, _cause_of(code, false), state->to, nullptr, code);
                    return;
                }
                state->by_copy = true;
                // The original must go once its copy is in place: a directory that will not let it be renamed aside is
                // refused now, before gigabytes are copied for nothing. The rename aside is the question that decides.
                if (::faccessat(state->from_directory, ".", W_OK, 0) != 0)
                {
                    int found = errno;
                    _fail(state, _cause_of(found, false), state->from, nullptr, found);
                    return;
                }
            }
            _begin_listing(state, state->kind == _transfer_kind_t::file ? (uint64_t)status.st_size : 0);
        }

        static transfer_cause_t _platform_listed_directory(_transfer_state_t *state, const char *path, int *code)
        {
            struct stat status;
            if (::fstatat(state->source, path, &status, AT_SYMLINK_NOFOLLOW) != 0)
            {
                *code = errno;
                return transfer_cause_t::changed;
            }
            return (uint64_t)status.st_dev != state->source_device ? transfer_cause_t::mount : transfer_cause_t::none;
        }

        static bool _platform_make_top(_transfer_state_t *state)
        {
            const char *from_leaf = state->from + state->from_name;
            const char *to_leaf = state->to + state->to_name;
            for (uint32_t attempt = 0; attempt < TRANSFER_NAME_ATTEMPTS; attempt++)
            {
                if (attempt > 0 && !_fresh_name(state->staging_name, sizeof(state->staging_name), to_leaf, STAGING_SUFFIX))
                {
                    return _failed_with(state, errno, false, nullptr);
                }
                int code = 0;
                bool listed = false;
                if (state->kind == _transfer_kind_t::directory)
                {
                    code = ::mkdirat(state->to_directory, state->staging_name, 0700) == 0 ? 0 : errno;
                }
                else if (state->kind == _transfer_kind_t::link)
                {
                    code = _copy_link(state->from_directory, from_leaf, state->to_directory, state->staging_name, &listed);
                }
                else
                {
                    code = _copy_file(state, state->from_directory, from_leaf, state->to_directory, state->staging_name, &state->top, &listed);
                }
                if (code == EEXIST && !listed)
                {
                    continue; // that name is taken: another
                }
                if (code != 0)
                {
                    state->staging_made = !listed; // a part of it may be there: removed
                    return _failed_with(state, code, listed, nullptr);
                }
                state->staging_made = true;
                if (state->kind == _transfer_kind_t::directory)
                {
                    state->staging = _open_no_links(state->to_directory, state->staging_name, O_RDONLY | O_DIRECTORY);
                    if (state->staging < 0)
                    {
                        return _failed_with(state, errno, false, nullptr);
                    }
                }
                return true;
            }
            return _failed_with(state, EEXIST, false, nullptr);
        }

        static bool _platform_make(_transfer_state_t *state, _transfer_entry_t &entry)
        {
            const char *path = _entry_path(state, entry);
            int from_directory = _folder_of(state, &state->source_folder, state->source, entry, _transfer_rights_t::kept);
            if (from_directory < 0)
            {
                return _failed_with(state, errno, true, path);
            }
            int made_directory = _folder_of(state, &state->made_folder, state->staging, entry, _transfer_rights_t::ours);
            if (made_directory < 0)
            {
                return _failed_with(state, errno, false, path);
            }
            const char *leaf = _leaf(state, entry);
            int code = 0;
            bool listed = false;
            switch (entry.kind)
            {
            case _transfer_kind_t::directory:
                code = ::mkdirat(made_directory, leaf, 0700) == 0 ? 0 : errno;
                break;
            case _transfer_kind_t::link:
                code = _copy_link(from_directory, leaf, made_directory, leaf, &listed);
                break;
            case _transfer_kind_t::file:
                code = _copy_file(state, from_directory, leaf, made_directory, leaf, &entry, &listed);
                break;
            }
            return code == 0 || _failed_with(state, code, listed, path);
        }

        // A directory's own mode, times and attributes onto the one made for it - its set-id bits dropped.
        static bool _platform_finish(_transfer_state_t *state, const _transfer_entry_t *entry)
        {
            _folder_drop(&state->source_folder);
            _folder_drop(&state->made_folder);
            const char *path = entry ? _entry_path(state, *entry) : nullptr;
            int source = entry ? _open_no_links(state->source, path, O_RDONLY | O_DIRECTORY) : ::dup(state->source);
            if (source < 0)
            {
                return _failed_with(state, errno, true, path);
            }
            int made = entry ? _open_no_links(state->staging, path, O_RDONLY | O_DIRECTORY) : ::dup(state->staging);
            if (made < 0)
            {
                int code = errno;
                ::close(source);
                return _failed_with(state, code, false, path);
            }
            int code = 0;
#if defined(__APPLE__)
            code = ::fcopyfile(source, made, nullptr, COPYFILE_METADATA) == 0 ? 0 : errno;
#elif defined(__linux__)
            code = _linux_metadata(source, made);
#endif
            code = code ? code : _drop_set_id(made);
            ::close(made);
            ::close(source);
            return code == 0 || _failed_with(state, code, false, path);
        }

        static bool _platform_place(_transfer_state_t *state)
        {
            const char *from_leaf = state->from + state->from_name;
            const char *to_leaf = state->to + state->to_name;
            _folder_drop(&state->source_folder);
            _platform_forget_staging(state);
            if (state->by_copy)
            {
                // The original renamed aside in its own directory - one rename, so it is never seen half gone.
                for (uint32_t attempt = 0; !state->aside_made && attempt < TRANSFER_NAME_ATTEMPTS; attempt++)
                {
                    if (attempt > 0 && !_fresh_name(state->aside_name, sizeof(state->aside_name), from_leaf, ASIDE_SUFFIX))
                    {
                        return _failed_with(state, errno, false, nullptr);
                    }
                    if (_rename_exclusive(state->from_directory, from_leaf, state->from_directory, state->aside_name) == 0)
                    {
                        state->aside_made = true;
                    }
                    else if (errno != EEXIST)
                    {
                        int code = errno;
                        _fail(state, _cause_of(code, false), state->from, nullptr, code);
                        return false;
                    }
                }
                if (!state->aside_made)
                {
                    return _failed_with(state, EEXIST, false, nullptr);
                }
            }
            int result = state->faults.destination_taken ? -1 : _rename_exclusive(state->to_directory, state->staging_name, state->to_directory, to_leaf);
            if (result != 0)
            {
                int code = state->faults.destination_taken ? EEXIST : errno;
                _fail(state, _cause_of(code, false), state->to, nullptr, code); // the original renamed back, the staging removed
                return false;
            }
            return true;
        }

        static bool _platform_remove_entry(_transfer_state_t *state, bool staging, const _transfer_entry_t &entry)
        {
            // The staging's directories made its own again (finishing may have left one read-only); the original's given its
            // owner's rights, to be emptied - as little as removes it.
            _transfer_rights_t rights = staging ? _transfer_rights_t::ours : _transfer_rights_t::owners;
            if (state->staging < 0)
            {
                // The top opened once for its removal, through no link as everything under it is.
                state->staging = staging ? _open_no_links(state->to_directory, state->staging_name, O_RDONLY | O_DIRECTORY)
                                         : _open_no_links(state->from_directory, state->aside_name, O_RDONLY | O_DIRECTORY);
                if (state->staging < 0 || !_give_rights(state->staging, rights))
                {
                    return false;
                }
            }
            int directory = _folder_of(state, &state->made_folder, state->staging, entry, rights);
            if (directory < 0)
            {
                return errno == ENOENT; // never made
            }
            if (!staging && entry.kind == _transfer_kind_t::file && !_still_copied(directory, _leaf(state, entry), entry))
            {
                state->changed_kept = true; // written after its copy, or gone: kept with what it holds now
                return false;
            }
            int result = ::unlinkat(directory, _leaf(state, entry), entry.kind == _transfer_kind_t::directory ? AT_REMOVEDIR : 0);
            return result == 0 || errno == ENOENT;
        }

        static bool _platform_remove_top(_transfer_state_t *state, bool staging)
        {
            _folder_drop(&state->made_folder);
            _close_descriptor(&state->staging);
            int directory = staging ? state->to_directory : state->from_directory;
            const char *name = staging ? state->staging_name : state->aside_name;
            if (!staging && state->kind == _transfer_kind_t::file && !_still_copied(directory, name, state->top))
            {
                state->changed_kept = true;
                return false;
            }
            int result = ::unlinkat(directory, name, state->kind == _transfer_kind_t::directory ? AT_REMOVEDIR : 0);
            return result == 0 || errno == ENOENT;
        }

        static void _platform_forget_staging(_transfer_state_t *state)
        {
            _folder_drop(&state->made_folder);
            _close_descriptor(&state->staging);
        }

        static bool _platform_restore(_transfer_state_t *state)
        {
            return _rename_exclusive(state->from_directory, state->aside_name, state->from_directory, state->from + state->from_name) == 0;
        }

        static void _platform_release(_transfer_state_t *state)
        {
            _folder_drop(&state->source_folder);
            _folder_drop(&state->made_folder);
            _close_descriptor(&state->staging);
            _close_descriptor(&state->source);
            _close_descriptor(&state->to_directory);
            _close_descriptor(&state->from_directory);
        }

        static void _platform_init(_transfer_state_t *state)
        {
            state->from_directory = -1;
            state->to_directory = -1;
            state->source = -1;
            state->staging = -1;
            state->source_folder.descriptor = -1;
            state->made_folder.descriptor = -1;
        }
#else
        // ---- Windows ----------------------------------------------------------------------------------------
        // **Written and not compiled on the machine this is developed on**, like every Windows line in the tree, and
        // narrower than the POSIX half, as the save's is: whole paths, not handles, so a link swapped in for a directory
        // on the way while the copy runs is followed (FILE_FLAG_OPEN_REPARSE_POINT guards an entry's own name alone);
        // CopyFileExW keeps a file's attributes, alternate streams and write time and clones on ReFS by itself;
        // CreateDirectoryExW takes a directory's attributes from its source; a link is copied as a link by both. The
        // first Windows build is where that is finished.
        static size_t _platform_bound() { return (size_t)MAXIMUM_PATH; }

        static wchar_t *_wide(const char *path)
        {
            int count = MultiByteToWideChar(CP_UTF8, 0, path, -1, nullptr, 0);
            wchar_t *wide = count > 0 ? allocate_array<wchar_t>(allocator_temporary(), (size_t)count) : nullptr;
            if (wide)
            {
                MultiByteToWideChar(CP_UTF8, 0, path, -1, wide, count);
            }
            return wide;
        }

        static int _errno_of(DWORD code)
        {
            switch (code)
            {
            case ERROR_FILE_EXISTS:
            case ERROR_ALREADY_EXISTS:
                return EEXIST;
            case ERROR_FILE_NOT_FOUND:
            case ERROR_PATH_NOT_FOUND:
                return ENOENT;
            case ERROR_ACCESS_DENIED:
            case ERROR_WRITE_PROTECT:
                return EACCES;
            case ERROR_DISK_FULL:
            case ERROR_HANDLE_DISK_FULL:
                return ENOSPC;
            case ERROR_NOT_ENOUGH_MEMORY:
            case ERROR_OUTOFMEMORY:
                return ENOMEM;
            case ERROR_NOT_SAME_DEVICE:
                return EXDEV;
            case ERROR_REQUEST_ABORTED:
                return ECANCELED;
            case ERROR_FILENAME_EXCED_RANGE:
                return ENAMETOOLONG;
            case ERROR_DIR_NOT_EMPTY:
                return ENOTEMPTY;
            default:
                return EIO;
            }
        }

        static char *_joined(const char *top, const char *path)
        {
            return string_format(allocator_temporary(), "%s%s%s", top, path && path[0] ? "/" : "", path ? path : "");
        }

        static char *_staging_path(const _transfer_state_t *state) { return string_format(allocator_temporary(), "%.*s%s", (int)state->to_name, state->to, state->staging_name); }
        static char *_aside_path(const _transfer_state_t *state) { return string_format(allocator_temporary(), "%.*s%s", (int)state->from_name, state->from, state->aside_name); }

        static DWORD CALLBACK _copy_progress(LARGE_INTEGER, LARGE_INTEGER copied, LARGE_INTEGER, LARGE_INTEGER, DWORD, DWORD, HANDLE, HANDLE, LPVOID user_data)
        {
            _transfer_state_t *state = (_transfer_state_t *)user_data;
            state->writes++;
            if (state->faults.cancel_at && state->writes == state->faults.cancel_at)
            {
                atomic_store(&state->cancel_asked, 1);
            }
            if (state->faults.full_at && state->writes == state->faults.full_at)
            {
                state->write_fault = ENOSPC;
                return PROGRESS_CANCEL;
            }
            if (_cancel_taken(state))
            {
                state->write_fault = ECANCELED;
                return PROGRESS_CANCEL;
            }
            atomic_store(&state->bytes_done, (int64_t)(state->bytes_kept + (uint64_t)copied.QuadPart));
            return PROGRESS_CONTINUE;
        }

        static int _copy_entry(_transfer_state_t *state, const char *from, const char *made, _transfer_kind_t kind, bool *listed)
        {
            wchar_t *wide_from = _wide(from);
            wchar_t *wide_made = _wide(made);
            *listed = false;
            if (!wide_from || !wide_made)
            {
                return ENOMEM;
            }
            DWORD attributes = GetFileAttributesW(wide_from);
            if (attributes == INVALID_FILE_ATTRIBUTES)
            {
                *listed = true;
                return _errno_of(GetLastError());
            }
            bool directory = (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
            if (kind == _transfer_kind_t::directory || (kind == _transfer_kind_t::link && directory))
            {
                // A directory, or a link to one: its attributes from its template; a link stays one.
                return CreateDirectoryExW(wide_from, wide_made, nullptr) ? 0 : _errno_of(GetLastError());
            }
            state->writes = 0;
            state->write_fault = 0;
            if (!CopyFileExW(wide_from, wide_made, _copy_progress, state, nullptr, COPY_FILE_FAIL_IF_EXISTS | COPY_FILE_COPY_SYMLINK))
            {
                return state->write_fault ? state->write_fault : _errno_of(GetLastError());
            }
            return 0;
        }

        // **Written and not compiled on the machine this is developed on.** The path's own identity, through no reparse
        // point: its volume, its file index, its links and whether it is a directory. False where it cannot be opened.
        static bool _identity_of(const wchar_t *path, BY_HANDLE_FILE_INFORMATION *out)
        {
            HANDLE handle = CreateFileW(path, FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
            if (handle == INVALID_HANDLE_VALUE)
            {
                return false;
            }
            bool asked = GetFileInformationByHandle(handle, out) != 0;
            CloseHandle(handle);
            return asked;
        }

        static bool _same_identity(const BY_HANDLE_FILE_INFORMATION &one, const BY_HANDLE_FILE_INFORMATION &other)
        {
            return one.dwVolumeSerialNumber == other.dwVolumeSerialNumber && one.nFileIndexHigh == other.nFileIndexHigh && one.nFileIndexLow == other.nFileIndexLow;
        }

        // The POSIX half's rule: the same file, both tops' directories one directory, a directory or one link.
        static bool _same_entry(const _transfer_state_t *state, const wchar_t *wide_from, const wchar_t *wide_to)
        {
            BY_HANDLE_FILE_INFORMATION source = {};
            BY_HANDLE_FILE_INFORMATION there = {};
            if (!_identity_of(wide_from, &source) || !_identity_of(wide_to, &there) || !_same_identity(source, there))
            {
                return false;
            }
            if (!(source.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && source.nNumberOfLinks != 1)
            {
                return false;
            }
            char *from_spelled = string_format(allocator_temporary(), "%.*s", state->from_name ? (int)state->from_name : 1, state->from_name ? state->from : ".");
            char *to_spelled = string_format(allocator_temporary(), "%.*s", state->to_name ? (int)state->to_name : 1, state->to_name ? state->to : ".");
            wchar_t *from_directory = from_spelled ? _wide(from_spelled) : nullptr;
            wchar_t *to_directory = to_spelled ? _wide(to_spelled) : nullptr;
            BY_HANDLE_FILE_INFORMATION from_identity = {};
            BY_HANDLE_FILE_INFORMATION to_identity = {};
            return from_directory && to_directory && _identity_of(from_directory, &from_identity) && _identity_of(to_directory, &to_identity) && _same_identity(from_identity, to_identity);
        }

        static void _platform_begin(_transfer_state_t *state)
        {
            state->bound = _platform_bound();
            wchar_t *wide_from = _wide(state->from);
            wchar_t *wide_to = _wide(state->to);
            if (!wide_from || !wide_to)
            {
                _fail(state, transfer_cause_t::refused, nullptr, nullptr, ENOMEM);
                return;
            }
            WIN32_FILE_ATTRIBUTE_DATA data = {};
            if (!GetFileAttributesExW(wide_from, GetFileExInfoStandard, &data))
            {
                int code = _errno_of(GetLastError());
                _fail(state, _cause_of(code, false), state->from, nullptr, code);
                return;
            }
            bool link = (data.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
            state->kind = link ? _transfer_kind_t::link : ((data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) ? _transfer_kind_t::directory : _transfer_kind_t::file);
            // Another spelling of the source's own entry falls through to the move's MoveFileExW, which renames a case
            // change in place; anything else there is refused (the POSIX half says why).
            if (GetFileAttributesW(wide_to) != INVALID_FILE_ATTRIBUTES && !(state->move && _same_entry(state, wide_from, wide_to)))
            {
                _fail(state, transfer_cause_t::exists, state->to, nullptr, 0);
                return;
            }
            if (state->kind == _transfer_kind_t::directory)
            {
                // Into itself, by spelling alone here: the canonical destination under the canonical source.
                char *source = canonical_path(allocator_temporary(), state->from);
                char *destination_directory = string_format(allocator_temporary(), "%.*s", state->to_name ? (int)state->to_name : 1, state->to_name ? state->to : ".");
                char *destination = destination_directory ? canonical_path(allocator_temporary(), destination_directory) : nullptr;
                size_t length = source ? strlen(source) : 0;
                if (source && destination && strncmp(destination, source, length) == 0 && (destination[length] == 0 || destination[length] == '/'))
                {
                    _fail(state, transfer_cause_t::inside_itself, state->to, nullptr, 0);
                    return;
                }
            }
            const char *from_leaf = state->from + state->from_name;
            const char *to_leaf = state->to + state->to_name;
            if (!_fresh_name(state->staging_name, sizeof(state->staging_name), to_leaf, STAGING_SUFFIX) ||
                (state->move && !_fresh_name(state->aside_name, sizeof(state->aside_name), from_leaf, ASIDE_SUFFIX)))
            {
                _fail(state, transfer_cause_t::other, nullptr, nullptr, EIO);
                return;
            }
            if (state->move)
            {
                // No MOVEFILE_REPLACE_EXISTING: a destination there is refused. No MOVEFILE_COPY_ALLOWED: it moves no
                // directory across volumes, and its file copy is not staged - the copy below is.
                BOOL moved = state->faults.cross_volume ? FALSE : MoveFileExW(wide_from, wide_to, 0);
                int code = state->faults.cross_volume ? EXDEV : (moved ? 0 : _errno_of(GetLastError()));
                if (moved)
                {
                    state->placed = true;
                    atomic_store(&state->entries_total, 1);
                    atomic_store(&state->entries_done, 1);
                    _end(state, transfer_state_t::done);
                    return;
                }
                if (code != EXDEV)
                {
                    _fail(state, _cause_of(code, false), state->to, nullptr, code);
                    return;
                }
                state->by_copy = true;
            }
            uint64_t size = ((uint64_t)data.nFileSizeHigh << 32) | data.nFileSizeLow;
            _begin_listing(state, state->kind == _transfer_kind_t::file ? size : 0);
        }

        static transfer_cause_t _platform_listed_directory(_transfer_state_t *, const char *, int *) { return transfer_cause_t::none; }

        static bool _platform_make_top(_transfer_state_t *state)
        {
            const char *to_leaf = state->to + state->to_name;
            for (uint32_t attempt = 0; attempt < TRANSFER_NAME_ATTEMPTS; attempt++)
            {
                if (attempt > 0 && !_fresh_name(state->staging_name, sizeof(state->staging_name), to_leaf, STAGING_SUFFIX))
                {
                    return _failed_with(state, EIO, false, nullptr);
                }
                char *made = _staging_path(state);
                if (!made)
                {
                    return _failed_with(state, ENOMEM, false, nullptr);
                }
                bool listed = false;
                int code = _copy_entry(state, state->from, made, state->kind, &listed);
                if (code == EEXIST && !listed)
                {
                    continue;
                }
                state->staging_made = code == 0 || !listed;
                if (code != 0)
                {
                    return _failed_with(state, code, listed, nullptr);
                }
                wchar_t *wide = _wide(made);
                if (wide)
                {
                    SetFileAttributesW(wide, GetFileAttributesW(wide) | FILE_ATTRIBUTE_HIDDEN);
                }
                return true;
            }
            return _failed_with(state, EEXIST, false, nullptr);
        }

        static bool _platform_make(_transfer_state_t *state, _transfer_entry_t &entry)
        {
            const char *path = _entry_path(state, entry);
            char *from = _joined(state->from, path);
            char *staging = _staging_path(state);
            char *made = staging ? _joined(staging, path) : nullptr;
            if (!from || !made)
            {
                return _failed_with(state, ENOMEM, false, path);
            }
            bool listed = false;
            int code = _copy_entry(state, from, made, entry.kind, &listed);
            return code == 0 || _failed_with(state, code, listed, path);
        }

        static bool _platform_finish(_transfer_state_t *, const _transfer_entry_t *) { return true; } // CreateDirectoryExW gave them

        static bool _platform_place(_transfer_state_t *state)
        {
            char *staging = _staging_path(state);
            wchar_t *wide_staging = staging ? _wide(staging) : nullptr;
            wchar_t *wide_to = _wide(state->to);
            if (!wide_staging || !wide_to)
            {
                return _failed_with(state, ENOMEM, false, nullptr);
            }
            if (state->by_copy)
            {
                char *aside = _aside_path(state);
                wchar_t *wide_aside = aside ? _wide(aside) : nullptr;
                wchar_t *wide_from = _wide(state->from);
                if (!wide_aside || !wide_from)
                {
                    return _failed_with(state, ENOMEM, false, nullptr);
                }
                if (!MoveFileExW(wide_from, wide_aside, 0))
                {
                    int code = _errno_of(GetLastError());
                    _fail(state, _cause_of(code, false), state->from, nullptr, code);
                    return false;
                }
                state->aside_made = true;
            }
            BOOL placed = state->faults.destination_taken ? FALSE : MoveFileExW(wide_staging, wide_to, 0);
            if (!placed)
            {
                int code = state->faults.destination_taken ? EEXIST : _errno_of(GetLastError());
                _fail(state, _cause_of(code, false), state->to, nullptr, code);
                return false;
            }
            SetFileAttributesW(wide_to, GetFileAttributesW(wide_to) & ~(DWORD)FILE_ATTRIBUTE_HIDDEN);
            return true;
        }

        static bool _remove_path(const char *path, bool directory)
        {
            wchar_t *wide = _wide(path);
            if (!wide)
            {
                return false;
            }
            SetFileAttributesW(wide, FILE_ATTRIBUTE_NORMAL | (directory ? FILE_ATTRIBUTE_DIRECTORY : 0));
            BOOL removed = directory ? RemoveDirectoryW(wide) : DeleteFileW(wide);
            return removed || GetLastError() == ERROR_FILE_NOT_FOUND || GetLastError() == ERROR_PATH_NOT_FOUND;
        }

        static bool _platform_remove_entry(_transfer_state_t *state, bool staging, const _transfer_entry_t &entry)
        {
            char *top = staging ? _staging_path(state) : _aside_path(state);
            char *path = top ? _joined(top, _entry_path(state, entry)) : nullptr;
            return path && _remove_path(path, entry.kind == _transfer_kind_t::directory);
        }

        static bool _platform_remove_top(_transfer_state_t *state, bool staging)
        {
            char *top = staging ? _staging_path(state) : _aside_path(state);
            return top && _remove_path(top, state->kind == _transfer_kind_t::directory);
        }

        static bool _platform_restore(_transfer_state_t *state)
        {
            char *aside = _aside_path(state);
            wchar_t *wide_aside = aside ? _wide(aside) : nullptr;
            wchar_t *wide_from = _wide(state->from);
            return wide_aside && wide_from && MoveFileExW(wide_aside, wide_from, 0);
        }

        static void _platform_forget_staging(_transfer_state_t *) {}
        static void _platform_release(_transfer_state_t *) {}
        static void _platform_init(_transfer_state_t *) {}
#endif

        // ---- the doors ----------------------------------------------------------------------------------------

        // `path` into `out` with every trailing separator off - `link/` is the link - and where its last name starts: the
        // platform's separators alone, so on POSIX a name ending in '\\' is that name.
        // False where it is empty, nothing but separators, a last name of "." or "..", or too long to keep.
        static bool _top_path(const char *path, char *out, uint32_t *name, bool *too_long)
        {
            size_t length = strlen(path);
            while (length > 0 && _is_os_separator(path[length - 1]))
            {
                length--;
            }
            if (length >= MAXIMUM_PATH)
            {
                *too_long = true;
                length = 0;
            }
            memcpy(out, path, length);
            out[length] = 0;
            size_t start = length;
            while (start > 0 && !_is_os_separator(out[start - 1]))
            {
                start--;
            }
            *name = (uint32_t)start;
            const char *last = out + start;
            return length > 0 && last[0] && strcmp(last, ".") != 0 && strcmp(last, "..") != 0;
        }

        bool open(allocator_t *allocator, const transfer_description_t &description, transfer_t *transfer)
        {
            close(transfer);
            if (!description.from || !description.to)
            {
                set_error("filesystem::open(transfer): a source and a destination are required");
                return false;
            }
            allocator = allocator ? allocator : allocator_default();
            _transfer_state_t *state = allocate_struct<_transfer_state_t>(allocator);
            if (!state)
            {
                set_error("filesystem::open(transfer %s -> %s): the room for the transfer was refused", description.from, description.to);
                return false;
            }
            state->allocator = allocator;
            state->jobs = description.jobs;
            state->entries_per_step = description.entries_per_step ? description.entries_per_step : TRANSFER_STEP_ENTRIES;
            state->move = description.move;
            state->faults = g_transfer_faults;
            list_init(&state->entries, allocator);
            list_init(&state->names, allocator);
            _platform_init(state);
            bool too_long = false;
            bool from_named = _top_path(description.from, state->from, &state->from_name, &too_long);
            bool to_named = _top_path(description.to, state->to, &state->to_name, &too_long);
            if (!too_long && (!from_named || !to_named))
            {
                pyco::free(allocator, state, sizeof(_transfer_state_t));
                set_error("filesystem::open(transfer %s -> %s): each needs a name of its own", description.from, description.to);
                return false;
            }
            state->opened = too_long ? transfer_cause_t::too_long : transfer_cause_t::none;
            if (too_long)
            {
                snprintf(state->from, sizeof(state->from), "%.64s...", description.from); // for its words alone: nothing is made
            }
            transfer->_state = state;
            if (jobs::is_valid(state->jobs) && !jobs::run(state->jobs, {_transfer_job, state}, &state->group))
            {
                atomic_store(&state->stalled, 1); // the pool's queue full: `poll` queues it again
            }
            return true;
        }

        // One slice, then the next queued: one job at a time, so the state is one thread's at any moment.
        static void _transfer_job(void *user_data, uint32_t)
        {
            _transfer_state_t *state = (_transfer_state_t *)user_data;
            _transfer_step(state);
            if (atomic_load(&state->ended) == 0 && !jobs::run(state->jobs, {_transfer_job, state}, &state->group))
            {
                atomic_store(&state->stalled, 1);
            }
        }

        transfer_state_t poll(transfer_t *transfer, transfer_progress_t *progress, transfer_answer_t *answer)
        {
            _transfer_state_t *state = transfer->_state;
            if (!state)
            {
                return transfer_state_t::done;
            }
            if (!jobs::is_valid(state->jobs))
            {
                _transfer_step(state);
            }
            else if (atomic_exchange(&state->stalled, 0) && !jobs::run(state->jobs, {_transfer_job, state}, &state->group))
            {
                atomic_store(&state->stalled, 1);
            }
            if (progress)
            {
                progress->entries_done = (uint64_t)atomic_load(&state->entries_done);
                progress->entries_total = (uint64_t)atomic_load(&state->entries_total);
                progress->bytes_done = (uint64_t)atomic_load(&state->bytes_done);
                progress->bytes_total = (uint64_t)atomic_load(&state->bytes_total);
            }
            int32_t ended = atomic_load(&state->ended);
            if (ended == 0)
            {
                return transfer_state_t::running;
            }
            if (answer)
            {
                *answer = state->answer;
            }
            return (transfer_state_t)(ended - 1);
        }

        void cancel(transfer_t *transfer)
        {
            if (transfer->_state)
            {
                atomic_store(&transfer->_state->cancel_asked, 1);
            }
        }

        void close(transfer_t *transfer)
        {
            _transfer_state_t *state = transfer->_state;
            if (!state)
            {
                return;
            }
            atomic_store(&state->cancel_asked, 1);
            if (jobs::is_valid(state->jobs))
            {
                jobs::wait(state->jobs, &state->group);
            }
            // A slice the pool would not take, or no pool: what is left of the undo done here.
            while (atomic_load(&state->ended) == 0)
            {
                _transfer_step(state);
            }
            if (state->walking)
            {
                close(&state->walk);
            }
            list_free(&state->entries);
            list_free(&state->names);
            pyco::free(state->allocator, state, sizeof(_transfer_state_t));
            transfer->_state = nullptr;
        }

        static bool _transfer_whole(const char *from, const char *to, bool move, transfer_answer_t *answer)
        {
            transfer_description_t description = {};
            description.from = from;
            description.to = to;
            description.move = move;
            transfer_t transfer = {};
            if (!open(nullptr, description, &transfer))
            {
                if (answer)
                {
                    *answer = {};
                    answer->cause = transfer_cause_t::refused;
                    snprintf(answer->message, sizeof(answer->message), "%s", error());
                }
                return false;
            }
            transfer_state_t result = transfer_state_t::running;
            transfer_answer_t *kept = allocate_struct<transfer_answer_t>(allocator_default());
            while (result == transfer_state_t::running)
            {
                result = poll(&transfer, nullptr, kept);
            }
            close(&transfer);
            if (kept && result != transfer_state_t::done)
            {
                set_error("%s", kept->message);
            }
            else if (!kept && result != transfer_state_t::done)
            {
                set_error("filesystem::%s(%s -> %s): it did not happen, and the room for its answer was refused", move ? "move" : "copy", from, to);
            }
            if (answer)
            {
                *answer = kept ? *kept : transfer_answer_t{};
            }
            pyco::free(allocator_default(), kept, sizeof(transfer_answer_t));
            return result == transfer_state_t::done;
        }

        bool copy(const char *from, const char *to, transfer_answer_t *answer) { return _transfer_whole(from, to, false, answer); }
        bool move(const char *from, const char *to, transfer_answer_t *answer) { return _transfer_whole(from, to, true, answer); }
    } // namespace filesystem
} // namespace pyco
