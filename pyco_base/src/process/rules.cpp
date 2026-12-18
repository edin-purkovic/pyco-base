// rules.cpp - every rule of the process module's platforms that needs no kernel:
// the deadline a thread sleeps until, the signal tables, and Windows' command line, environment
// block, program search, batch refusal, pipe names, floor and error codes, Linux's floor, its
// timer's value and its /proc reading, and the word a thread's events carry. Compiled on every
// platform and tested on the one the cases run on (process_rules), so the Linux and Windows halves,
// written and not run, rot only where they call the system.

#include "internal.h"

namespace pyco
{
    namespace process
    {
        int64_t _wait_milliseconds(float64_t earliest, float64_t moment, int64_t limit)
        {
            if (earliest <= 0.0)
            {
                return -1;
            }
            float64_t milliseconds = ceil((earliest - moment) * 1000.0);
            if (milliseconds <= 0.0)
            {
                return 0;
            }
            return milliseconds >= (float64_t)limit ? limit : (int64_t)milliseconds;
        }

        int32_t _posix_signal_number(signal_t kind)
        {
            switch (kind)
            {
            case signal_t::terminate:
                return 15; // SIGTERM
            case signal_t::interrupt:
                return 2; // SIGINT
            case signal_t::hang_up:
                return 1; // SIGHUP
            case signal_t::kill:
                return 9; // SIGKILL
            }
            return 15;
        }

        _windows_action_t _windows_action(signal_t kind, bool terminal)
        {
            switch (kind)
            {
            case signal_t::kill:
                return _windows_action_t::terminate_job;
            case signal_t::interrupt:
                return terminal ? _windows_action_t::interrupt_typed : _windows_action_t::control_break;
            case signal_t::terminate:
                return terminal ? _windows_action_t::close_console : _windows_action_t::close_windows_break;
            case signal_t::hang_up:
                return terminal ? _windows_action_t::close_console : _windows_action_t::none;
            }
            return _windows_action_t::none;
        }

        exit_t _windows_ending(uint32_t code, bool killed_by_us) { return killed_by_us ? exit_t{0, 9, false} : exit_t{(int32_t)code, 0, false}; }

        static bool _append(char *line, size_t capacity, size_t *length, char character, uint32_t times = 1)
        {
            if (*length + times >= capacity)
            {
                return false;
            }
            for (uint32_t count = 0; count < times; count++)
            {
                line[(*length)++] = character;
            }
            line[*length] = 0;
            return true;
        }

        bool _windows_quote(const char *argument, char *line, size_t capacity, size_t *length)
        {
            bool fits = true;
            if (argument[0] && !strpbrk(argument, " \t\n\v\""))
            {
                for (size_t index = 0; argument[index] && fits; index++)
                {
                    fits = _append(line, capacity, length, argument[index]);
                }
                return fits;
            }
            fits = _append(line, capacity, length, '"');
            size_t index = 0;
            while (fits)
            {
                uint32_t backslashes = 0;
                while (argument[index] == '\\')
                {
                    backslashes++;
                    index++;
                }
                if (!argument[index])
                {
                    fits = _append(line, capacity, length, '\\', backslashes * 2); // before the closing quote: doubled
                    break;
                }
                if (argument[index] == '"')
                {
                    fits = _append(line, capacity, length, '\\', backslashes * 2 + 1) && _append(line, capacity, length, '"'); // doubled, and the quote escaped
                }
                else
                {
                    fits = _append(line, capacity, length, '\\', backslashes) && _append(line, capacity, length, argument[index]); // as they are: not before a quote
                }
                index++;
            }
            return fits && _append(line, capacity, length, '"');
        }

        bool _windows_command_line(const char *const *arguments, uint32_t count, char *line, size_t capacity)
        {
            size_t length = 0;
            if (!capacity)
            {
                return false;
            }
            line[0] = 0;
            for (uint32_t index = 0; index < count; index++)
            {
                if ((index && !_append(line, capacity, &length, ' ')) || !_windows_quote(arguments[index], line, capacity, &length))
                {
                    return false;
                }
            }
            return true;
        }

        static char _ascii_lower(char character) { return character >= 'A' && character <= 'Z' ? (char)(character - 'A' + 'a') : character; }

        static bool _ends_with(const char *text, size_t length, const char *suffix)
        {
            size_t suffix_length = strlen(suffix);
            if (length < suffix_length)
            {
                return false;
            }
            for (size_t index = 0; index < suffix_length; index++)
            {
                if (_ascii_lower(text[length - suffix_length + index]) != _ascii_lower(suffix[index]))
                {
                    return false;
                }
            }
            return true;
        }

        bool _windows_is_batch(const char *path)
        {
            size_t length = strlen(path);
            for (bool trimmed = true; trimmed;)
            {
                trimmed = false;
                while (length && (path[length - 1] == '.' || path[length - 1] == ' '))
                {
                    length--;
                    trimmed = true;
                }
                if (_ends_with(path, length, "::$DATA")) // a file's default stream, named: the file itself
                {
                    length -= 7;
                    trimmed = true;
                }
            }
            return _ends_with(path, length, ".bat") || _ends_with(path, length, ".cmd");
        }

        // A Windows name ends at the first `=` after its first character: "=C:=C:\dir" is the name "=C:".
        static size_t _windows_name_length(const char *entry)
        {
            const char *equals = entry[0] ? strchr(entry + 1, '=') : nullptr;
            return equals ? (size_t)(equals - entry) : strlen(entry);
        }

        static bool _windows_same_name(const char *one, const char *other)
        {
            size_t length = _windows_name_length(one);
            if (_windows_name_length(other) != length)
            {
                return false;
            }
            for (size_t index = 0; index < length; index++)
            {
                if (_ascii_lower(one[index]) != _ascii_lower(other[index]))
                {
                    return false;
                }
            }
            return true;
        }

        // **SYSTEMROOT, Windows' one exception to an environment replaced**:
        // without it Winsock, CryptoAPI and some DLL loads fail, so a process cannot run at all - Go's
        // os/exec adds it so too. Taken from ours unless the description names it, with a value or
        // without one. TEMP, USERPROFILE, PATH and the rest are conveniences the app passes when it
        // wants them: a PATH cleared is often meant.
        void _windows_environment_merge(const char *const *own, uint32_t own_count, const spawn_description_t &description, const char **entries, uint32_t *count)
        {
            *count = 0;
            bool root_named = false;
            for (uint32_t override = 0; override < description.environment_count; override++)
            {
                root_named = root_named || (description.environment[override] && _windows_same_name(description.environment[override], "SYSTEMROOT"));
            }
            for (uint32_t index = 0; description.replace_environment && !root_named && index < own_count; index++)
            {
                if (_windows_same_name(own[index], "SYSTEMROOT") && strchr(own[index], '='))
                {
                    entries[(*count)++] = own[index];
                    break;
                }
            }
            for (uint32_t index = 0; !description.replace_environment && index < own_count; index++)
            {
                bool overridden = false;
                for (uint32_t override = 0; override < description.environment_count && !overridden; override++)
                {
                    overridden = description.environment[override] && _windows_same_name(description.environment[override], own[index]);
                }
                if (!overridden)
                {
                    entries[(*count)++] = own[index];
                }
            }
            // One name, one entry: an entry a later one names - without case - is the later one's
            // to decide, a value or a removal, as setenv and unsetenv in order would leave it.
            for (uint32_t index = 0; index < description.environment_count; index++)
            {
                const char *entry = description.environment[index];
                bool replaced = false;
                for (uint32_t later = index + 1; entry && later < description.environment_count && !replaced; later++)
                {
                    replaced = description.environment[later] && _windows_same_name(description.environment[later], entry);
                }
                if (entry && entry[0] && strchr(entry + 1, '=') && !replaced)
                {
                    entries[(*count)++] = entry;
                }
            }
        }

        static uint16_t _unit_upper(uint16_t unit) { return unit >= 'a' && unit <= 'z' ? (uint16_t)(unit - 'a' + 'A') : unit; }

        // Two entries' names, without case for A-Z and by code unit for the rest; a name a prefix of
        // the other first.
        static int _windows_compare_names(const uint16_t *one, uint32_t one_units, const uint16_t *other, uint32_t other_units)
        {
            uint32_t one_name = one_units, other_name = other_units;
            for (uint32_t index = 1; index < one_units; index++)
            {
                if (one[index] == '=')
                {
                    one_name = index;
                    break;
                }
            }
            for (uint32_t index = 1; index < other_units; index++)
            {
                if (other[index] == '=')
                {
                    other_name = index;
                    break;
                }
            }
            for (uint32_t index = 0; index < one_name && index < other_name; index++)
            {
                uint16_t a = _unit_upper(one[index]), b = _unit_upper(other[index]);
                if (a != b)
                {
                    return a < b ? -1 : 1;
                }
            }
            return one_name == other_name ? 0 : (one_name < other_name ? -1 : 1);
        }

        // Every room the block was made from, given back: the first `made` entries' copies, then the three lists.
        static void _block_parts_free(allocator_t *allocator, uint16_t **converted, uint32_t *units, uint32_t *order, uint32_t made, uint32_t count)
        {
            for (uint32_t index = 0; converted && units && index < made; index++)
            {
                free(allocator, converted[index], sizeof(uint16_t) * (units[index] ? units[index] : 1));
            }
            free(allocator, converted, sizeof(uint16_t *) * (count ? count : 1));
            free(allocator, units, sizeof(uint32_t) * (count ? count : 1));
            free(allocator, order, sizeof(uint32_t) * (count ? count : 1));
        }

        uint16_t *_windows_environment_block(allocator_t *allocator, const char *const *entries, uint32_t count, uint32_t *length)
        {
            *length = 0;
            // Each entry to UTF-16 - little-endian, Windows' order and every host's it is tested on. **Every room
            // asked**: refused, everything made is given back and the answer is null.
            uint16_t **converted = allocate_array<uint16_t *>(allocator, count ? count : 1);
            uint32_t *units = allocate_array<uint32_t>(allocator, count ? count : 1);
            uint32_t *order = allocate_array<uint32_t>(allocator, count ? count : 1);
            if (!converted || !units || !order)
            {
                _block_parts_free(allocator, converted, units, order, 0, count);
                return nullptr;
            }
            uint32_t total = 1;
            for (uint32_t index = 0; index < count; index++)
            {
                size_t bytes = strlen(entries[index]);
                uint8_t *out = (uint8_t *)allocate(allocator, bytes * 2 + 8);
                if (!out)
                {
                    _block_parts_free(allocator, converted, units, order, index, count);
                    return nullptr;
                }
                text::utf16_writer_t writer = {};
                uint32_t written = text::utf16_write(&writer, {entries[index], (uint32_t)bytes}, true, out);
                units[index] = written / 2;
                converted[index] = allocate_array<uint16_t>(allocator, units[index] ? units[index] : 1);
                if (!converted[index])
                {
                    free(allocator, out, bytes * 2 + 8);
                    _block_parts_free(allocator, converted, units, order, index, count);
                    return nullptr;
                }
                memcpy(converted[index], out, written);
                free(allocator, out, bytes * 2 + 8);
                total += units[index] + 1;
                // sorted as it comes, by insertion: an environment holds tens of entries, not thousands
                uint32_t at = index;
                while (at && _windows_compare_names(converted[order[at - 1]], units[order[at - 1]], converted[index], units[index]) > 0)
                {
                    order[at] = order[at - 1];
                    at--;
                }
                order[at] = index;
            }
            if (!count)
            {
                total = 2; // an empty block is two zeros
            }
            uint16_t *block = allocate_array<uint16_t>(allocator, total);
            if (!block)
            {
                _block_parts_free(allocator, converted, units, order, count, count);
                return nullptr;
            }
            uint32_t at = 0;
            for (uint32_t index = 0; index < count; index++)
            {
                memcpy(block + at, converted[order[index]], units[order[index]] * sizeof(uint16_t));
                at += units[order[index]];
                block[at++] = 0;
            }
            while (at < total)
            {
                block[at++] = 0;
            }
            _block_parts_free(allocator, converted, units, order, count, count);
            *length = total;
            return block;
        }

        void _windows_environment_block_free(allocator_t *allocator, uint16_t *block, uint32_t length) { free(allocator, block, sizeof(uint16_t) * length); }

        static bool _windows_absolute(const char *path) { return path[0] == '\\' || path[0] == '/' || (path[0] && path[1] == ':' && (path[2] == '\\' || path[2] == '/')); }

        bool _windows_fully_qualified(const char *path, size_t length)
        {
            bool first = length >= 1 && (path[0] == '\\' || path[0] == '/');
            bool second = length >= 2 && (path[1] == '\\' || path[1] == '/');
            char letter = length >= 1 ? (char)(path[0] | 0x20) : 0;
            bool drive = length >= 3 && letter >= 'a' && letter <= 'z' && path[1] == ':' && (path[2] == '\\' || path[2] == '/');
            return (first && second) || drive;
        }

        // An entry of a PATH's value: absolute, as _path_absolute_only keeps it.
        static bool _path_entry_absolute(const char *entry, size_t length, bool windows)
        {
            if (!windows)
            {
                return length >= 1 && entry[0] == '/';
            }
            if (length >= 2 && entry[0] == '"' && entry[length - 1] == '"') // "C:\Program Files\x": its quotes are no part of it
            {
                entry++;
                length -= 2;
            }
            return _windows_fully_qualified(entry, length);
        }

        bool _path_absolute_only(allocator_t *allocator, const char *entry, bool windows, char **made, size_t *bytes)
        {
            *made = nullptr;
            *bytes = 0;
            const char *equals = strchr(entry, '=');
            PYCO_ASSERT(equals);
            size_t name_length = (size_t)(equals - entry) + 1; // its '=' with it
            const char separator = windows ? ';' : ':';
            size_t size = strlen(entry) + 1;
            char *text = (char *)allocate(allocator, size, 1);
            if (!text)
            {
                return false;
            }
            memcpy(text, entry, name_length);
            size_t written = name_length;
            for (const char *segment = equals + 1;;)
            {
                const char *end = strchr(segment, separator);
                size_t length = end ? (size_t)(end - segment) : strlen(segment);
                if (_path_entry_absolute(segment, length, windows))
                {
                    if (written > name_length)
                    {
                        text[written++] = separator;
                    }
                    memcpy(text + written, segment, length);
                    written += length;
                }
                if (!end)
                {
                    break;
                }
                segment = end + 1;
            }
            text[written] = 0;
            if (written == name_length)
            {
                free(allocator, text, size); // none left: the name removed, never empty - an empty one is the working directory
                return true;
            }
            *made = text;
            *bytes = size;
            return true;
        }

        // One candidate: as it is when its name has an extension, then with each PATHEXT extension.
        // -> 0 found, EINVAL found and a batch file, ENOENT.
        static int32_t _windows_try(const char *candidate, const char *extensions, bool (*exists)(const char *path, void *user_data), void *user_data, char *resolved, size_t capacity)
        {
            const char *name = candidate;
            for (const char *at = candidate; *at; at++)
            {
                if (*at == '\\' || *at == '/' || *at == ':')
                {
                    name = at + 1;
                }
            }
            if (strchr(name, '.'))
            {
                int written = snprintf(resolved, capacity, "%s", candidate);
                if (written >= 0 && (size_t)written < capacity && exists(resolved, user_data))
                {
                    return _windows_is_batch(resolved) ? EINVAL : 0;
                }
            }
            for (const char *extension = extensions; *extension;)
            {
                const char *end = strchr(extension, ';');
                int extension_length = end ? (int)(end - extension) : (int)strlen(extension);
                int written = snprintf(resolved, capacity, "%s%.*s", candidate, extension_length, extension);
                if (extension_length && written >= 0 && (size_t)written < capacity && exists(resolved, user_data))
                {
                    return _windows_is_batch(resolved) ? EINVAL : 0;
                }
                extension = end ? end + 1 : extension + extension_length;
            }
            return ENOENT;
        }

        int32_t _windows_search(const char *program, const char *path, const char *path_extensions, const char *directory, bool (*exists)(const char *path, void *user_data), void *user_data, char *resolved, size_t capacity,
                                uint32_t *skipped)
        {
            *skipped = 0;
            if (!program[0])
            {
                return ENOENT;
            }
            const char *extensions = path_extensions && path_extensions[0] ? path_extensions : ".COM;.EXE";
            char candidate[1024];
            bool is_path = strchr(program, '/') || strchr(program, '\\') || (program[0] && program[1] == ':');
            if (is_path)
            {
                int written = _windows_absolute(program) || !directory ? snprintf(candidate, sizeof(candidate), "%s", program) : snprintf(candidate, sizeof(candidate), "%s\\%s", directory, program);
                return written >= 0 && (size_t)written < sizeof(candidate) ? _windows_try(candidate, extensions, exists, user_data, resolved, capacity) : ENOENT;
            }
            for (const char *segment = path ? path : ""; *segment;)
            {
                const char *end = strchr(segment, ';');
                int length = end ? (int)(end - segment) : (int)strlen(segment);
                const char *entry = segment;
                if (length >= 2 && entry[0] == '"' && entry[length - 1] == '"') // "C:\Program Files\x": its quotes are no part of it
                {
                    entry++;
                    length -= 2;
                }
                char entry_text[1024];
                int copied = length ? snprintf(entry_text, sizeof(entry_text), "%.*s", length, entry) : 0;
                if (!length || (copied >= 0 && (size_t)copied < sizeof(entry_text) && !_windows_fully_qualified(entry_text, (size_t)copied)))
                {
                    (*skipped)++; // an empty, relative or rooted entry would be the child's directory
                }
                else
                {
                    int written = copied < 0 || (size_t)copied >= sizeof(entry_text) ? -1 : snprintf(candidate, sizeof(candidate), "%s\\%s", entry_text, program);
                    if (written >= 0 && (size_t)written < sizeof(candidate))
                    {
                        int32_t found = _windows_try(candidate, extensions, exists, user_data, resolved, capacity);
                        if (found != ENOENT)
                        {
                            return found;
                        }
                    }
                }
                segment = end ? end + 1 : segment + strlen(segment);
            }
            return ENOENT;
        }

        bool _windows_pipe_name(uint32_t process_id, uint32_t context_id, uint32_t counter, char *name, size_t capacity)
        {
            int written = snprintf(name, capacity, "\\\\.\\pipe\\pyco-%u-%u-%u", process_id, context_id, counter);
            return written >= 0 && (size_t)written < capacity;
        }

        const char *_windows_environment_find(const char *const *entries, uint32_t count, const char *name)
        {
            for (uint32_t index = 0; index < count; index++)
            {
                size_t length = _windows_name_length(entries[index]);
                if (_windows_same_name(entries[index], name) && entries[index][length] == '=')
                {
                    return entries[index] + length + 1;
                }
            }
            return nullptr;
        }

        bool _windows_version_at_least(uint32_t major, uint32_t minor, uint32_t build, uint32_t floor_major, uint32_t floor_minor, uint32_t floor_build)
        {
            if (major != floor_major)
            {
                return major > floor_major;
            }
            if (minor != floor_minor)
            {
                return minor > floor_minor;
            }
            return build >= floor_build;
        }

        // Windows' codes by number - windows.cpp asserts them against winerror.h, which is not
        // included here, so the rule compiles and is tested everywhere.
        int32_t _windows_errno(uint32_t code)
        {
            switch (code)
            {
            case 2:   // ERROR_FILE_NOT_FOUND
            case 3:   // ERROR_PATH_NOT_FOUND
            case 15:  // ERROR_INVALID_DRIVE
            case 123: // ERROR_INVALID_NAME
            case 161: // ERROR_BAD_PATHNAME
                return ENOENT;
            case 5:   // ERROR_ACCESS_DENIED
            case 740: // ERROR_ELEVATION_REQUIRED
                return EACCES;
            case 4: // ERROR_TOO_MANY_OPEN_FILES
                return EMFILE;
            case 8:  // ERROR_NOT_ENOUGH_MEMORY
            case 14: // ERROR_OUTOFMEMORY
                return ENOMEM;
            case 87: // ERROR_INVALID_PARAMETER
                return EINVAL;
            case 206: // ERROR_FILENAME_EXCED_RANGE
                return ENAMETOOLONG;
            case 193: // ERROR_BAD_EXE_FORMAT
            case 216: // ERROR_EXE_MACHINE_TYPE_MISMATCH
                return ENOEXEC;
            case 267: // ERROR_DIRECTORY
                return ENOTDIR;
            case 109: // ERROR_BROKEN_PIPE
            case 232: // ERROR_NO_DATA
                return EPIPE;
            }
            return EIO;
        }

        bool _linux_release_at_least(const char *release, uint32_t major, uint32_t minor)
        {
            uint32_t found_major = 0, found_minor = 0;
            const char *at = release;
            if (*at < '0' || *at > '9')
            {
                return false;
            }
            for (; *at >= '0' && *at <= '9'; at++)
            {
                found_major = found_major * 10 + (uint32_t)(*at - '0');
            }
            if (*at == '.')
            {
                for (at++; *at >= '0' && *at <= '9'; at++)
                {
                    found_minor = found_minor * 10 + (uint32_t)(*at - '0');
                }
            }
            return found_major > major || (found_major == major && found_minor >= minor);
        }

        static constexpr uint64_t _HANDLE_TYPE_FIELD = (uint64_t)HANDLE_TYPE_MASK << HANDLE_TYPE_SHIFT;
        static_assert((uint32_t)_watch_t::input <= HANDLE_TYPE_MASK, "a watch's kind fits a handle's type bits");

        uint64_t _watch_data(handle_t handle, _watch_t kind) { return (handle.value & ~_HANDLE_TYPE_FIELD) | ((uint64_t)kind << HANDLE_TYPE_SHIFT); }

        _watch_t _watch_of(uint64_t data, handle_t *handle)
        {
            _watch_t kind = (_watch_t)((data & _HANDLE_TYPE_FIELD) >> HANDLE_TYPE_SHIFT);
            bool child = kind == _watch_t::exit || kind == _watch_t::output || kind == _watch_t::error || kind == _watch_t::input;
            *handle = child ? handle_t{(data & ~_HANDLE_TYPE_FIELD) | ((uint64_t)handle_type_t::process << HANDLE_TYPE_SHIFT)} : handle_t{};
            return kind;
        }

        int64_t _linux_timer_nanoseconds(float64_t earliest, float64_t moment)
        {
            int64_t milliseconds = _wait_milliseconds(earliest, moment, _WAIT_LIMIT_MILLISECONDS);
            if (milliseconds < 0)
            {
                return 0;
            }
            return milliseconds == 0 ? 1 : milliseconds * 1000000;
        }

        bool _linux_stat_member(const char *line, int32_t group)
        {
            const char *closing = strrchr(line, ')');
            char state = 0;
            long parent = 0, found = 0;
            if (!closing || sscanf(closing + 1, " %c %ld %ld", &state, &parent, &found) != 3)
            {
                return false;
            }
            return state != 'Z' && state != 'X' && state != 'x' && found == (long)group;
        }
    } // namespace process
} // namespace pyco
