// rules.cpp - the git library's rules that need no git: the version's words, rev-parse's lines, blame's
// C-quoting undone, the environment a child is given, status's records, an object's name, cat-file's header,
// ls-tree's and ls-files' records, a raw diff's, blame's and log's as they come, for-each-ref's and worktree list's.
// Pure, and asked by pyco-git-tests on bytes of its own.

#include "internal.h"
#include <stdio.h>
#include <string.h>

namespace pyco
{
    namespace git
    {
        static bool _digit(char character) { return character >= '0' && character <= '9'; }

        // A reader's room refused: `what` named in `words`, `*refused` set where given. -> false, its
        // answer.
        static bool _room_refused(char *words, size_t capacity, bool *refused, const char *what)
        {
            snprintf(words, capacity, "the room for %s was refused", what);
            if (refused)
            {
                *refused = true;
            }
            return false;
        }

        // A number of at most nine digits at `*at`, the position moved past it.
        static bool _number(const char *text, size_t length, size_t *at, uint32_t *value)
        {
            size_t begin = *at;
            *value = 0;
            while (*at < length && _digit(text[*at]) && *at - begin < 9)
            {
                *value = *value * 10 + (uint32_t)(text[*at] - '0');
                (*at)++;
            }
            return *at > begin && (*at >= length || !_digit(text[*at]));
        }

        bool _version_parse(const char *text, size_t length, version_t *version)
        {
            static const char prefix[] = "git version ";
            size_t at = sizeof(prefix) - 1;
            if (length < at || memcmp(text, prefix, at) != 0)
            {
                return false;
            }
            version_t found = {};
            if (!_number(text, length, &at, &found.major) || at >= length || text[at] != '.')
            {
                return false;
            }
            at++;
            if (!_number(text, length, &at, &found.minor))
            {
                return false;
            }
            if (at + 1 < length && text[at] == '.' && _digit(text[at + 1]))
            {
                at++;
                _number(text, length, &at, &found.patch);
            }
            *version = found;
            return true;
        }

        bool _version_at_least(version_t version, version_t minimum)
        {
            if (version.major != minimum.major)
            {
                return version.major > minimum.major;
            }
            if (version.minor != minimum.minor)
            {
                return version.minor > minimum.minor;
            }
            return version.patch >= minimum.patch;
        }

        // Absolute as git writes a path: `/` on POSIX, `C:/` or `//server` on Windows.
        static bool _absolute(string_t path)
        {
            const char *text = path.data;
            if (path.length && text[0] == '/')
            {
                return true;
            }
            bool drive = path.length >= 3 && ((text[0] >= 'A' && text[0] <= 'Z') || (text[0] >= 'a' && text[0] <= 'z')) && text[1] == ':';
            return drive && text[2] == '/';
        }

        bool _discovery_parse(const char *text, size_t length, _discovered_t *discovered)
        {
            string_t lines[4] = {};
            size_t at = 0;
            for (uint32_t line = 0; line < 4; line++)
            {
                const char *end = at < length ? (const char *)memchr(text + at, '\n', length - at) : nullptr;
                if (!end || end == text + at)
                {
                    return false; // a line missing, unended or empty
                }
                size_t line_length = (size_t)(end - (text + at));
                if (line_length && text[at + line_length - 1] == '\r')
                {
                    line_length--; // Git for Windows' own line ending, should it write one
                }
                lines[line] = {text + at, (uint32_t)line_length};
                at = (size_t)(end - text) + 1;
            }
            if (at != length)
            {
                return false; // more than four: a path with a newline in it
            }
            for (uint32_t line = 0; line < 3; line++)
            {
                if (!_absolute(lines[line]))
                {
                    return false;
                }
            }
            object_format_t format = object_format_t::sha1;
            if (lines[3].length == 6 && memcmp(lines[3].data, "sha256", 6) == 0)
            {
                format = object_format_t::sha256;
            }
            else if (lines[3].length != 4 || memcmp(lines[3].data, "sha1", 4) != 0)
            {
                return false;
            }
            discovered->root = lines[0];
            discovered->git_directory = lines[1];
            discovered->common_directory = lines[2];
            discovered->object_format = format;
            return true;
        }

        bool _unquote(const char *text, size_t length, char *out, size_t *out_length)
        {
            *out_length = 0;
            if (!length || text[0] != '"')
            {
                memcpy(out, text, length);
                *out_length = length;
                return true;
            }
            if (length < 2 || text[length - 1] != '"')
            {
                return false;
            }
            size_t written = 0;
            for (size_t at = 1; at < length - 1; at++)
            {
                if (text[at] == '"')
                {
                    return false; // a quote inside is always escaped
                }
                if (text[at] != '\\')
                {
                    out[written++] = text[at];
                    continue;
                }
                if (++at >= length - 1)
                {
                    return false; // the closing quote escaped
                }
                static const char escapes[] = "a\ab\bt\tn\nv\vf\fr\r\"\"\\\\";
                const char *found = nullptr;
                for (const char *escape = escapes; *escape && !found; escape += 2)
                {
                    found = *escape == text[at] ? escape : nullptr;
                }
                if (found)
                {
                    out[written++] = found[1];
                    continue;
                }
                bool octal = at + 2 < length - 1 && text[at] >= '0' && text[at] <= '3' && text[at + 1] >= '0' && text[at + 1] <= '7' && text[at + 2] >= '0' && text[at + 2] <= '7';
                if (!octal)
                {
                    return false; // an escape git never writes
                }
                char value = (char)(((text[at] - '0') << 6) | ((text[at + 1] - '0') << 3) | (text[at + 2] - '0'));
                if (!value)
                {
                    return false; // \000: no path holds a zero, and one inside would end the name early
                }
                out[written++] = value;
                at += 2;
            }
            *out_length = written;
            return true;
        }

        bool _no_work_tree_said(const char *said)
        {
            // ... and a bare repository refused by safe.bareRepository=explicit: no work tree either.
            static const char *const MISSES[] = {"fatal: not a git repository (", "fatal: this operation must be run in a work tree", "fatal: cannot use bare repository '"};
            for (uint32_t index = 0; said && index < PYCO_COUNT_OF(MISSES); index++)
            {
                if (strncmp(said, MISSES[index], strlen(MISSES[index])) == 0)
                {
                    return true;
                }
            }
            return false;
        }

        // **A well-formed UTF-8 sequence's length** at `bytes`, `available` of them there: 1 to 4 by the Unicode
        // standard's table of well-formed byte sequences (3-7) - no overlong form, no surrogate, nothing past U+10FFFF -
        // or 0 when it is not one, a sequence `available` ends inside among them.
        static uint32_t _utf8_sequence(const uint8_t *bytes, size_t available)
        {
            uint8_t lead = bytes[0];
            if (lead < 0x80)
            {
                return 1;
            }
            uint32_t length = 0;
            uint8_t second_low = 0x80;
            uint8_t second_high = 0xbf;
            if (lead >= 0xc2 && lead <= 0xdf)
            {
                length = 2;
            }
            else if (lead >= 0xe0 && lead <= 0xef)
            {
                length = 3;
                second_low = lead == 0xe0 ? 0xa0 : 0x80;  // no overlong form
                second_high = lead == 0xed ? 0x9f : 0xbf; // no surrogate
            }
            else if (lead >= 0xf0 && lead <= 0xf4)
            {
                length = 4;
                second_low = lead == 0xf0 ? 0x90 : 0x80;  // no overlong form
                second_high = lead == 0xf4 ? 0x8f : 0xbf; // nothing past U+10FFFF
            }
            if (length == 0 || available < length || bytes[1] < second_low || bytes[1] > second_high)
            {
                return 0;
            }
            for (uint32_t index = 2; index < length; index++)
            {
                if (bytes[index] < 0x80 || bytes[index] > 0xbf)
                {
                    return 0;
                }
            }
            return length;
        }

        const char *_quoted(char *out, size_t capacity, const char *bytes, size_t length, uint32_t most)
        {
            static const char HEX[] = "0123456789abcdef";
            PYCO_ASSERT(capacity > 0);
            const uint8_t *source = (const uint8_t *)bytes;
            size_t written = 0;
            size_t count = length < most ? length : most;
            for (size_t index = 0; index < count;)
            {
                // The sequence at `index`, read over all `length` bytes: one `most` cuts is backed off from, never
                // escaped as if it were broken.
                uint32_t sequence = _utf8_sequence(source + index, length - index);
                if (sequence > 1 && index + sequence > count)
                {
                    break;
                }
                bool escaped = sequence == 0 || (sequence == 1 && (source[index] < 0x20 || source[index] == 0x7f)) || (sequence == 2 && source[index] == 0xc2 && source[index + 1] < 0xa0); // C1: U+0080-U+009F
                uint32_t taken = sequence ? sequence : 1;
                size_t size = escaped ? 4 * (size_t)taken : source[index] == '\\' ? 2
                                                                                  : taken;
                if (written + size >= capacity)
                {
                    break; // the zero's room kept, and a sequence or an escape whole or not at all
                }
                for (uint32_t byte = 0; byte < taken; byte++)
                {
                    uint8_t value = source[index + byte];
                    if (escaped)
                    {
                        out[written++] = '\\';
                        out[written++] = 'x';
                        out[written++] = HEX[value >> 4];
                        out[written++] = HEX[value & 15];
                    }
                    else
                    {
                        if (value == '\\')
                        {
                            out[written++] = '\\';
                        }
                        out[written++] = (char)value;
                    }
                }
                index += taken;
            }
            out[written] = 0;
            return out;
        }

        void _environment_make(const char *config_count, const char *hooks_path_entry, const _stops_t *stops, _environment_t *environment)
        {
            // A hook's environment points every command at its own repository; the person's command-line settings
            // would change a form we parse. **GIT_TERMINAL_PROMPT=0**: a remote that asks for credentials would ask on
            // the app's terminal and the child would hang - refused at once instead. No case drives that: it needs a
            // remote that authenticates. No pager is set: git pages only when its output is a terminal, and every
            // command's is a pipe.
            // **The lazy fetch's stops**: reading an object a partial clone lacks makes git fetch it from
            // the promisor remote - starting the upload-pack, ssh command, credential helper or askpass program the
            // repository's config names. GIT_NO_LAZY_FETCH=1 (git 2.45 on) fetches nothing: the object is missing.
            // GIT_ALLOW_PROTOCOL=no_protocol (git 2.6.1 on) refuses every transport before its program starts - `_`
            // is no URL scheme's character, so no remote names it - for a git older than 2.45.
            static const char *const fixed[] = {"GIT_DIR",
                                                "GIT_WORK_TREE",
                                                "GIT_INDEX_FILE",
                                                "GIT_OBJECT_DIRECTORY",
                                                "GIT_ALTERNATE_OBJECT_DIRECTORIES",
                                                "GIT_COMMON_DIR",
                                                "GIT_NAMESPACE",
                                                "GIT_PREFIX",
                                                "GIT_CONFIG_PARAMETERS",
                                                "GIT_CONFIG_COUNT",
                                                "GIT_TERMINAL_PROMPT=0"};
            static const char *const lazy[] = {"GIT_NO_LAZY_FETCH=1", "GIT_ALLOW_PROTOCOL=no_protocol"};
            // **The stops' pairs**: the command's scope, after every removal, so these are the
            // pairs git reads - and git hands them to a submodule's git too.
            // - safe.bareRepository=explicit: a bare repository found by walking up - one a folder brings inside
            //   itself, its config naming a work tree elsewhere and any program - is refused; pyco base never names
            //   one by GIT_DIR, so none is read (git 2.38 and later; older ones ignore the name).
            // - core.fsmonitor=false: no monitor program at a status, and no built-in daemon left running.
            // - core.hooksPath: the context's git program's own path, `hooks_path_entry` - a file, so `<it>/<hook>` is
            //   no file on any platform, and absolute, as `/dev/null` is not to Git for Windows (the current drive's
            //   `\dev\null`) nor `NUL` (a directory of that name in the work tree). Never empty, which is
            //   `.git/hooks`.
            // - fetch.bundleURI empty: a lazy fetch's bundle URI, which git 2.41 to 2.44 would read inside git before
            //   any program, never fetched.
            // - mailmap.file empty: a file the repository's config names - a device, a FIFO - is never opened by a log
            //   or a blame. The work tree's own `.mailmap` still maps the names.
            //
            // **A trusted repository** (pyco_git's open_options_t) is given the first pair alone - git as the person's
            // own, but for a bare repository found by walking up - and no lazy-fetch stop. **An untrusted one** is given
            // every stop and then its own filter drivers' pairs (`stops->entries`, numbered after these), its count
            // saying how many there are.
            static const char *const pairs_stopped[] = {"GIT_CONFIG_KEY_0=safe.bareRepository",
                                                        "GIT_CONFIG_VALUE_0=explicit",
                                                        "GIT_CONFIG_KEY_1=core.fsmonitor",
                                                        "GIT_CONFIG_VALUE_1=false",
                                                        "GIT_CONFIG_KEY_2=core.hooksPath",
                                                        "GIT_CONFIG_KEY_3=fetch.bundleURI",
                                                        "GIT_CONFIG_VALUE_3=",
                                                        "GIT_CONFIG_KEY_4=mailmap.file",
                                                        "GIT_CONFIG_VALUE_4="};
            static_assert(PYCO_COUNT_OF(fixed) + PYCO_COUNT_OF(lazy) + 1 + PYCO_COUNT_OF(pairs_stopped) + 2 + 5 <= _ENVIRONMENT_FIXED, "_environment_t's entries hold the fixed ones, the lazy fetch's, the count, the stops, the hooks path's value, a sync's five and the one entry a command may add (open's LC_ALL=C)");
            environment->count = 0;
            for (uint32_t index = 0; index < PYCO_COUNT_OF(fixed); index++)
            {
                environment->entries[environment->count++] = fixed[index];
            }
            uint32_t pairs = 0;
            size_t at = 0;
            if (config_count && _number(config_count, strlen(config_count), &at, &pairs) && config_count[at] == 0)
            {
                pairs = minimum(pairs, _CONFIG_PAIRS);
            }
            else
            {
                pairs = 0;
            }
            for (uint32_t pair = 0; pair < pairs; pair++)
            {
                char *key = environment->pairs[2 * pair];
                char *value = environment->pairs[2 * pair + 1];
                snprintf(key, sizeof(environment->pairs[0]), "GIT_CONFIG_KEY_%u", pair);
                snprintf(value, sizeof(environment->pairs[0]), "GIT_CONFIG_VALUE_%u", pair);
                environment->entries[environment->count++] = key;
                environment->entries[environment->count++] = value;
            }
            if (stops && stops->trusted)
            {
                environment->entries[environment->count++] = "GIT_CONFIG_COUNT=1";
                environment->entries[environment->count++] = pairs_stopped[0];
                environment->entries[environment->count++] = pairs_stopped[1];
                return;
            }
            for (uint32_t index = 0; index < PYCO_COUNT_OF(lazy); index++)
            {
                environment->entries[environment->count++] = lazy[index];
            }
            environment->entries[environment->count++] = stops && stops->count ? stops->count : "GIT_CONFIG_COUNT=5";
            for (uint32_t index = 0; index < PYCO_COUNT_OF(pairs_stopped); index++)
            {
                environment->entries[environment->count++] = pairs_stopped[index];
            }
            environment->entries[environment->count++] = hooks_path_entry;
            for (uint32_t index = 0; stops && index < stops->entry_count; index++)
            {
                environment->entries[environment->count++] = stops->entries[index];
            }
        }

        // ---- status --porcelain=v2 -z ----

        static bool _change_of(char letter, change_t *change)
        {
            static const char letters[] = ".MTADRCU";
            const char *found = letter ? strchr(letters, letter) : nullptr;
            if (!found)
            {
                return false;
            }
            *change = (change_t)(found - letters);
            return true;
        }

        // A record's fields split at single spaces, the last its rest - a path may hold spaces - and none empty.
        static bool _fields(string_t record, uint32_t count, string_t *fields)
        {
            uint32_t at = 0;
            for (uint32_t field = 0; field + 1 < count; field++)
            {
                const char *space = at < record.length ? (const char *)memchr(record.data + at, ' ', record.length - at) : nullptr;
                if (!space || space == record.data + at)
                {
                    return false;
                }
                fields[field] = {record.data + at, (uint32_t)(space - (record.data + at))};
                at = (uint32_t)(space - record.data) + 1;
            }
            fields[count - 1] = {record.data + at, record.length - at};
            return fields[count - 1].length > 0;
        }

        static bool _is(string_t text, const char *word) { return text.length == strlen(word) && memcmp(text.data, word, text.length) == 0; }

        static bool _hex(string_t text, uint32_t length)
        {
            if (text.length != length)
            {
                return false;
            }
            for (uint32_t index = 0; index < length; index++)
            {
                char character = text.data[index];
                if (!((character >= '0' && character <= '9') || (character >= 'a' && character <= 'f')))
                {
                    return false;
                }
            }
            return true;
        }

        // Six octal digits, their count asked first: no longer a field multiplies past 32 bits.
        static bool _mode(string_t text, uint32_t *mode)
        {
            *mode = 0;
            if (text.length != 6)
            {
                return false;
            }
            for (uint32_t index = 0; index < text.length; index++)
            {
                if (text.data[index] < '0' || text.data[index] > '7')
                {
                    return false;
                }
                *mode = *mode * 8 + (uint32_t)(text.data[index] - '0');
            }
            return true;
        }

        // A number of the record's, all of `text`.
        static bool _count(string_t text, uint32_t *value)
        {
            size_t at = 0;
            return _number(text.data, text.length, &at, value) && at == text.length;
        }

        // XY and the submodule field, shared by "1", "2" and "u".
        static bool _changes(string_t xy, string_t sub, status_entry_t *entry)
        {
            if (xy.length != 2 || !_change_of(xy.data[0], &entry->staged) || !_change_of(xy.data[1], &entry->unstaged) || sub.length != 4)
            {
                return false;
            }
            if (_is(sub, "N..."))
            {
                return true;
            }
            const char *flags = sub.data;
            entry->submodule = true;
            entry->submodule_commit_changed = flags[1] == 'C';
            entry->submodule_tracked_changes = flags[2] == 'M';
            entry->submodule_untracked_changes = flags[3] == 'U';
            return flags[0] == 'S' && (flags[1] == 'C' || flags[1] == '.') && (flags[2] == 'M' || flags[2] == '.') && (flags[3] == 'U' || flags[3] == '.');
        }

        // A "# " header: the branch's and the stash's; any other is skipped.
        static bool _header(string_t record, uint32_t name_length, status_t *status)
        {
            string_t fields[3] = {};
            if (record.length > 14 && memcmp(record.data, "# branch.oid ", 13) == 0)
            {
                string_t commit = {record.data + 13, record.length - 13};
                status->initial = _is(commit, "(initial)");
                status->commit = status->initial ? string_t{} : commit;
                return status->initial || _hex(commit, name_length);
            }
            if (record.length > 14 && memcmp(record.data, "# branch.head ", 14) == 0)
            {
                string_t branch = {record.data + 14, record.length - 14};
                status->detached = _is(branch, "(detached)");
                status->branch = status->detached ? string_t{} : branch;
                return true;
            }
            if (record.length > 18 && memcmp(record.data, "# branch.upstream ", 18) == 0)
            {
                status->upstream = {record.data + 18, record.length - 18};
                return true;
            }
            if (record.length > 12 && memcmp(record.data, "# branch.ab ", 12) == 0)
            {
                string_t counts = {record.data + 12, record.length - 12};
                status->ahead_behind = _fields(counts, 2, fields) && fields[0].length > 1 && fields[0].data[0] == '+' && fields[1].length > 1 && fields[1].data[0] == '-' &&
                                       _count({fields[0].data + 1, fields[0].length - 1}, &status->ahead) && _count({fields[1].data + 1, fields[1].length - 1}, &status->behind);
                return status->ahead_behind;
            }
            if (record.length > 8 && memcmp(record.data, "# stash ", 8) == 0)
            {
                return _count({record.data + 8, record.length - 8}, &status->stashes);
            }
            return true; // a header this parser does not know: git asks that it be skipped
        }

        // One "1", "2" or "u" record into `entry`; a "2"'s original path is the caller's.
        static bool _tracked(string_t record, uint32_t name_length, status_entry_t *entry)
        {
            string_t fields[11] = {};
            switch (record.data[0])
            {
            case '1':
            {
                entry->kind = entry_kind_t::changed;
                bool read = _fields(record, 9, fields) && _changes(fields[1], fields[2], entry) && _mode(fields[3], &entry->modes[0]) && _mode(fields[4], &entry->modes[1]) &&
                            _mode(fields[5], &entry->mode_worktree) && _hex(fields[6], name_length) && _hex(fields[7], name_length);
                entry->objects[0] = fields[6];
                entry->objects[1] = fields[7];
                entry->path = fields[8];
                return read;
            }
            case '2':
            {
                entry->kind = entry_kind_t::renamed;
                bool read = _fields(record, 10, fields) && _changes(fields[1], fields[2], entry) && _mode(fields[3], &entry->modes[0]) && _mode(fields[4], &entry->modes[1]) &&
                            _mode(fields[5], &entry->mode_worktree) && _hex(fields[6], name_length) && _hex(fields[7], name_length) && fields[8].length >= 2 &&
                            (fields[8].data[0] == 'R' || fields[8].data[0] == 'C') && _count({fields[8].data + 1, fields[8].length - 1}, &entry->score) && entry->score <= 100;
                entry->copied = read && fields[8].data[0] == 'C';
                entry->objects[0] = fields[6];
                entry->objects[1] = fields[7];
                entry->path = fields[9];
                return read;
            }
            case 'u':
            {
                entry->kind = entry_kind_t::unmerged;
                bool read = _fields(record, 11, fields) && _changes(fields[1], fields[2], entry) && _mode(fields[3], &entry->modes[0]) && _mode(fields[4], &entry->modes[1]) &&
                            _mode(fields[5], &entry->modes[2]) && _mode(fields[6], &entry->mode_worktree);
                for (uint32_t stage = 0; stage < 3 && read; stage++)
                {
                    read = _hex(fields[7 + stage], name_length);
                    entry->objects[stage] = fields[7 + stage];
                }
                entry->path = fields[10];
                return read;
            }
            }
            return false;
        }

        bool _status_parse(allocator_t *allocator, char *text, uint32_t length, uint32_t name_length, status_t *status, char *words, size_t capacity, bool *refused)
        {
            *status = {};
            if (length && text[length - 1] != 0)
            {
                snprintf(words, capacity, "its last record is not ended: the output was cut short");
                return false;
            }
            uint32_t records = 0;
            for (uint32_t at = 0; at < length; at++)
            {
                records += text[at] == 0;
            }
            status_entry_t *entries = allocate_array<status_entry_t>(allocator, records ? records : 1);
            if (!entries)
            {
                return _room_refused(words, capacity, refused, "its entries");
            }
            uint32_t count = 0;
            uint32_t number = 0;
            for (uint32_t at = 0; at < length; number++)
            {
                string_t record = {text + at, (uint32_t)strlen(text + at)};
                at += record.length + 1;
                bool read = record.length >= 2 && record.data[1] == ' ';
                if (read && record.data[0] == '#')
                {
                    read = _header(record, name_length, status);
                }
                else if (read && (record.data[0] == '?' || record.data[0] == '!'))
                {
                    status_entry_t *entry = &entries[count++];
                    *entry = {};
                    entry->kind = record.data[0] == '?' ? entry_kind_t::untracked : entry_kind_t::ignored;
                    entry->path = {record.data + 2, record.length - 2};
                    read = entry->path.length > 0;
                }
                else if (read)
                {
                    status_entry_t *entry = &entries[count++];
                    *entry = {};
                    read = _tracked(record, name_length, entry);
                    if (read && entry->kind == entry_kind_t::renamed)
                    {
                        entry->original_path = {text + at, at < length ? (uint32_t)strlen(text + at) : 0};
                        at += entry->original_path.length + 1;
                        read = entry->original_path.length > 0 && at <= length;
                    }
                }
                if (!read)
                {
                    char quoted[_QUOTED_BYTES];
                    snprintf(words, capacity, "record %u is not porcelain v2: \"%s\"", number + 1, _quoted(quoted, sizeof(quoted), record.data, record.length, 60));
                    free(allocator, entries, sizeof(status_entry_t) * (records ? records : 1));
                    *status = {};
                    return false;
                }
            }
            status->entries = entries;
            status->entry_count = count;
            status->_allocator = allocator;
            status->_text = text;
            status->_text_bytes = length + 1;
            status->_entry_capacity = records ? records : 1;
            return true;
        }

        // ---- cat-file --batch-command, ls-tree -z, ls-files -s -z ----

        bool _object_name_valid(string_t name, uint32_t name_length)
        {
            if (name.length != name_length || !name.data)
            {
                return false;
            }
            for (uint32_t index = 0; index < name.length; index++)
            {
                char character = name.data[index];
                if (!((character >= '0' && character <= '9') || (character >= 'a' && character <= 'f') || (character >= 'A' && character <= 'F')))
                {
                    return false;
                }
            }
            return true;
        }

        bool _batch_header_parse(string_t line, uint32_t name_length, _batch_header_t *header)
        {
            *header = {};
            string_t fields[3] = {};
            if (_fields(line, 2, fields) && _is(fields[1], "missing"))
            {
                header->missing = true;
                return _object_name_valid(fields[0], name_length);
            }
            if (!_fields(line, 3, fields) || !_hex(fields[0], name_length) || fields[2].length > 19)
            {
                return false;
            }
            if (!_is(fields[1], "blob") && !_is(fields[1], "tree") && !_is(fields[1], "commit") && !_is(fields[1], "tag"))
            {
                return false;
            }
            header->type = fields[1];
            for (uint32_t index = 0; index < fields[2].length; index++)
            {
                if (!_digit(fields[2].data[index]))
                {
                    return false;
                }
                header->size = header->size * 10 + (uint64_t)(fields[2].data[index] - '0'); // 19 digits never overflow
            }
            return true;
        }

        // One record's fields before its tab, and its path after it.
        static bool _tabbed(string_t record, uint32_t count, string_t *fields, string_t *path)
        {
            const char *tab = (const char *)memchr(record.data, '\t', record.length);
            if (!tab)
            {
                return false;
            }
            *path = {tab + 1, record.length - (uint32_t)(tab + 1 - record.data)};
            string_t before = {record.data, (uint32_t)(tab - record.data)};
            return _fields(before, count, fields) && memchr(fields[count - 1].data, ' ', fields[count - 1].length) == nullptr && path->length > 0;
        }

        bool _entry_parse(allocator_t *allocator, char *text, uint32_t length, uint32_t name_length, string_t path, bool index, entry_t *entry, char *words, size_t capacity)
        {
            *entry = {};
            if (length && text[length - 1] != 0)
            {
                snprintf(words, capacity, "its last record is not ended: the output was cut short");
                return false;
            }
            bool found[4] = {};
            uint32_t number = 0;
            for (uint32_t at = 0; at < length; number++)
            {
                string_t record = {text + at, (uint32_t)strlen(text + at)};
                at += record.length + 1;
                string_t fields[3] = {};
                string_t named = {};
                uint32_t mode = 0;
                uint32_t stage = 0;
                bool read = _tabbed(record, 3, fields, &named) && _mode(fields[0], &mode);
                if (read && index)
                {
                    read = _hex(fields[1], name_length) && fields[2].length == 1 && fields[2].data[0] >= '0' && fields[2].data[0] <= '3';
                    stage = read ? (uint32_t)(fields[2].data[0] - '0') : 0;
                }
                else if (read)
                {
                    read = (_is(fields[1], "blob") || _is(fields[1], "tree") || _is(fields[1], "commit")) && _hex(fields[2], name_length);
                }
                if (!read)
                {
                    char quoted[_QUOTED_BYTES];
                    snprintf(words, capacity, "record %u is not %s's: \"%s\"", number + 1, index ? "ls-files -s" : "ls-tree", _quoted(quoted, sizeof(quoted), record.data, record.length, 60));
                    *entry = {};
                    return false;
                }
                if (named.length != path.length || memcmp(named.data, path.data, path.length) != 0)
                {
                    continue; // a directory's child, asked for by the directory's path
                }
                if (found[stage] || (stage == 0 && (found[1] || found[2] || found[3])) || (stage != 0 && found[0]))
                {
                    snprintf(words, capacity, "record %u names the path a second time", number + 1);
                    *entry = {};
                    return false;
                }
                found[stage] = true;
                uint32_t slot = stage == 0 ? 0 : stage - 1;
                entry->conflicted = stage != 0;
                entry->modes[slot] = mode;
                entry->objects[slot] = index ? fields[1] : fields[2];
            }
            entry->missing = !(found[0] || found[1] || found[2] || found[3]);
            entry->_allocator = allocator;
            entry->_text = text;
            entry->_text_bytes = length + 1;
            return true;
        }

        // A side of a raw record: its mode and its name, 0 and empty where the path is not on it (000000, the null
        // name). A name of zeros beside a mode is git's for an unmerged path, also empty.
        static bool _side(string_t mode_text, string_t name, uint32_t name_length, uint32_t *mode, string_t *object)
        {
            if (!_mode(mode_text, mode) || !_hex(name, name_length))
            {
                return false;
            }
            bool null = true;
            for (uint32_t index = 0; index < name.length && null; index++)
            {
                null = name.data[index] == '0';
            }
            *object = null ? string_t{} : name;
            return true;
        }

        // One numstat count: digits (at most nine, _count's bound), or `-` for a binary.
        static bool _numstat_count(string_t field, uint32_t *value, bool *binary)
        {
            if (field.length == 1 && field.data[0] == '-')
            {
                *value = 0;
                *binary = true;
                return true;
            }
            return _count(field, value);
        }

        bool _line_counts_parse(allocator_t *allocator, char *text, uint32_t length, line_counts_t *counts, char *words, size_t capacity, bool *refused)
        {
            *counts = {};
            if (length && text[length - 1] != 0)
            {
                snprintf(words, capacity, "its last record is not ended: the output was cut short");
                return false;
            }
            // A record per line count; a rename's record spans three of the NUL-ended pieces, so pieces bound the records.
            uint32_t pieces = 0;
            for (uint32_t at = 0; at < length; at++)
            {
                pieces += text[at] == 0;
            }
            uint32_t file_capacity = minimum(pieces ? pieces : 1u, LINE_COUNTS_MAXIMUM);
            line_count_t *files = allocate_array<line_count_t>(allocator, file_capacity);
            if (!files)
            {
                return _room_refused(words, capacity, refused, "its files");
            }
            uint32_t count = 0;
            bool more = false;
            for (uint32_t at = 0, record = 1; at < length; record++)
            {
                string_t piece = {text + at, (uint32_t)strlen(text + at)};
                at += piece.length + 1;
                const char *first_tab = (const char *)memchr(piece.data, '\t', piece.length);
                const char *second_tab = first_tab ? (const char *)memchr(first_tab + 1, '\t', (size_t)(piece.data + piece.length - first_tab - 1)) : nullptr;
                line_count_t file = {};
                bool added_binary = false;
                bool removed_binary = false;
                bool read = second_tab && _numstat_count({piece.data, (uint32_t)(first_tab - piece.data)}, &file.added, &added_binary) &&
                            _numstat_count({first_tab + 1, (uint32_t)(second_tab - first_tab - 1)}, &file.removed, &removed_binary) && added_binary == removed_binary;
                file.binary = added_binary;
                string_t named = read ? string_t{second_tab + 1, (uint32_t)(piece.data + piece.length - second_tab - 1)} : string_t{};
                if (read && !named.length)
                {
                    // a rename: its two paths follow, each NUL-ended
                    string_t from = {text + at, at < length ? (uint32_t)strlen(text + at) : 0};
                    at += from.length + 1;
                    string_t to = {text + at, at < length ? (uint32_t)strlen(text + at) : 0};
                    at += to.length + 1;
                    read = from.length && to.length && at <= length;
                    file.original_path = from;
                    file.path = to;
                }
                else
                {
                    file.path = named;
                }
                if (!read)
                {
                    char quoted[_QUOTED_BYTES];
                    snprintf(words, capacity, "record %u is not a numstat's: \"%s\"", record, _quoted(quoted, sizeof(quoted), piece.data, piece.length, 60));
                    free(allocator, files, sizeof(line_count_t) * file_capacity);
                    *counts = {};
                    return false;
                }
                if (count < file_capacity)
                {
                    files[count++] = file;
                }
                else
                {
                    more = true;
                }
            }
            counts->files = files;
            counts->file_count = count;
            counts->more = more;
            counts->_allocator = allocator;
            counts->_text = text;
            counts->_text_bytes = length + 1;
            counts->_file_capacity = file_capacity;
            return true;
        }

        bool _changes_parse(allocator_t *allocator, char *text, uint32_t length, uint32_t name_length, changes_t *changes, char *words, size_t capacity, bool *refused, uint32_t maximum, bool cut_short)
        {
            *changes = {};
            uint32_t whole = length; // the text's own length: what close gives back
            if (cut_short)
            {
                while (length && text[length - 1] != 0)
                {
                    length--; // cut at the bound: read to its last whole field
                }
            }
            if (length && text[length - 1] != 0)
            {
                snprintf(words, capacity, "its last record is not ended: the output was cut short");
                return false;
            }
            uint32_t headers = 0;
            for (uint32_t at = 0; at < length; at++)
            {
                headers += text[at] == ':' && (at == 0 || text[at - 1] == 0);
            }
            uint32_t entry_capacity = headers ? headers : 1;
            entry_capacity = maximum && entry_capacity > maximum ? maximum : entry_capacity;
            change_entry_t *entries = allocate_array<change_entry_t>(allocator, entry_capacity);
            if (!entries)
            {
                return _room_refused(words, capacity, refused, "its entries");
            }
            uint32_t count = 0;
            bool more = cut_short;
            for (uint32_t at = 0; at < length; count++)
            {
                if (maximum && count == maximum)
                {
                    more = true; // past the cap: the rest left out
                    break;
                }
                string_t header = {text + at, (uint32_t)strlen(text + at)};
                at += header.length + 1;
                change_entry_t *entry = count < entry_capacity ? &entries[count] : nullptr;
                string_t fields[5] = {};
                bool read = entry && header.length > 1 && header.data[0] == ':' && _fields({header.data + 1, header.length - 1}, 5, fields) && fields[4].length >= 1;
                if (read)
                {
                    *entry = {};
                    read = _side(fields[0], fields[2], name_length, &entry->modes[0], &entry->objects[0]) && _side(fields[1], fields[3], name_length, &entry->modes[1], &entry->objects[1]) &&
                           _change_of(fields[4].data[0], &entry->change) && entry->change != change_t::unchanged;
                }
                bool paired = read && (entry->change == change_t::renamed || entry->change == change_t::copied);
                if (read && paired)
                {
                    read = fields[4].length >= 2 && _count({fields[4].data + 1, fields[4].length - 1}, &entry->score) && entry->score <= 100;
                }
                else if (read)
                {
                    read = fields[4].length == 1; // a score only a rename or a copy carries
                }
                string_t first = {text + at, at < length ? (uint32_t)strlen(text + at) : 0};
                at += first.length + 1;
                read = read && first.length > 0 && at <= length;
                if (read && paired)
                {
                    string_t second = {text + at, at < length ? (uint32_t)strlen(text + at) : 0};
                    at += second.length + 1;
                    read = second.length > 0 && at <= length;
                    entry->original_path = first;
                    entry->path = second;
                }
                else if (read)
                {
                    entry->path = first;
                }
                if (!read && cut_short && at >= length)
                {
                    break; // the record the cut ended: left out, `more` already said
                }
                if (!read)
                {
                    char quoted[_QUOTED_BYTES];
                    snprintf(words, capacity, "record %u is not a raw diff's: \"%s\"", count + 1, _quoted(quoted, sizeof(quoted), header.data, header.length, 60));
                    free(allocator, entries, sizeof(change_entry_t) * entry_capacity);
                    *changes = {};
                    return false;
                }
            }
            changes->entries = entries;
            changes->entry_count = count;
            changes->more = more;
            changes->_allocator = allocator;
            changes->_text = text;
            changes->_text_bytes = whole + 1;
            changes->_entry_capacity = entry_capacity;
            return true;
        }

        // ---- blame --incremental ----

        void _blame_reader_init(_blame_reader_t *reader, allocator_t *allocator, uint32_t name_length)
        {
            *reader = {};
            reader->name_length = name_length;
            list_init(&reader->commits, allocator, 64);
            list_init(&reader->ranges, allocator, 256);
            map_init(&reader->by_name, allocator, 64);
        }

        void _blame_reader_free(_blame_reader_t *reader)
        {
            list_free(&reader->commits);
            list_free(&reader->ranges);
            map_free(&reader->by_name);
            *reader = {};
        }

        // A name's first sixteen hexadecimal digits as a number: a key spread as the names themselves are.
        static uint64_t _name_key(string_t name)
        {
            uint64_t key = 0;
            for (uint32_t index = 0; index < 16 && index < name.length; index++)
            {
                char character = name.data[index];
                key = key * 16 + (uint64_t)(character <= '9' ? character - '0' : character - 'a' + 10);
            }
            return key;
        }

        static string_t _at(const char *text, _span_t span) { return {text + span.at, span.length}; }

        static _span_t _span(const char *text, string_t value) { return {(uint32_t)(value.data - text), value.length}; }

        // The commit named `name`: one met before, or a new one, not yet described - whole, its record and its name, or
        // UINT32_MAX where a room was refused and nothing kept.
        static uint32_t _blame_commit(_blame_reader_t *reader, const char *text, _span_t name)
        {
            string_t named = _at(text, name);
            uint64_t key = _name_key(named);
            const uint32_t *found = map_get(&reader->by_name, key);
            if (found && memcmp(text + reader->commits.data[*found].name.at, named.data, named.length) == 0)
            {
                return *found;
            }
            for (uint32_t index = 0; found && index < reader->commits.length; index++) // two names alike in sixteen digits: the rest compared
            {
                if (memcmp(text + reader->commits.data[index].name.at, named.data, named.length) == 0)
                {
                    return index;
                }
            }
            _blame_commit_record_t commit = {};
            commit.name = name;
            commit.uncommitted = true;
            for (uint32_t index = 0; index < named.length && commit.uncommitted; index++)
            {
                commit.uncommitted = named.data[index] == '0';
            }
            if (!list_push(&reader->commits, commit))
            {
                return UINT32_MAX;
            }
            if (!found && !map_set(&reader->by_name, key, reader->commits.length - 1))
            {
                list_pop(&reader->commits); // a record no name finds would be made again at its next citation
                return UINT32_MAX;
            }
            return reader->commits.length - 1;
        }

        // A decimal of at most eighteen digits, all of `text`.
        static bool _long(string_t text, int64_t *value)
        {
            *value = 0;
            if (text.length == 0 || text.length > 18)
            {
                return false;
            }
            for (uint32_t index = 0; index < text.length; index++)
            {
                if (!_digit(text.data[index]))
                {
                    return false;
                }
                *value = *value * 10 + (text.data[index] - '0');
            }
            return true;
        }

        // A zone as git writes it: "+0100" is 60 minutes, "-0530" is -330.
        static bool _zone(string_t text, int32_t *minutes)
        {
            if (text.length != 5 || (text.data[0] != '+' && text.data[0] != '-'))
            {
                return false;
            }
            for (uint32_t index = 1; index < 5; index++)
            {
                if (!_digit(text.data[index]))
                {
                    return false;
                }
            }
            int32_t hours = (text.data[1] - '0') * 10 + (text.data[2] - '0');
            int32_t rest = (text.data[3] - '0') * 10 + (text.data[4] - '0');
            *minutes = (hours * 60 + rest) * (text.data[0] == '-' ? -1 : 1);
            return rest < 60;
        }

        // **A date as a commit stores it, read once for every reader of one**: `time` decimal seconds since the epoch within
        // int64 (at most 18 digits), `zone` a sign and four digits within DATE_ZONE_MINUTES of UTC. -> false, both 0, for
        // anything else - a time git could not read (empty), one past int64, a zone of more digits or past the bound: a
        // stranger's commit can store any of them (hash-object --literally), and its date is then unknown, never wrong.
        static bool _date(string_t time, string_t zone, int64_t *seconds, int32_t *minutes)
        {
            bool read = _long(time, seconds) && _zone(zone, minutes) && *minutes <= DATE_ZONE_MINUTES && *minutes >= -DATE_ZONE_MINUTES;
            if (!read)
            {
                *seconds = 0;
                *minutes = 0;
            }
            return read;
        }

        // A tag line's value after "<tag> ", or false when the line is not that tag.
        static bool _tag(string_t line, const char *tag, string_t *value)
        {
            size_t length = strlen(tag);
            if (line.length < length + 1 || memcmp(line.data, tag, length) != 0 || line.data[length] != ' ')
            {
                return false;
            }
            *value = {line.data + length + 1, line.length - (uint32_t)length - 1};
            return true;
        }

        bool _blame_read(_blame_reader_t *reader, const char *text, uint32_t length, char *words, size_t capacity, bool *refused)
        {
            while (reader->at < length)
            {
                const char *newline = (const char *)memchr(text + reader->at, '\n', length - reader->at);
                if (!newline)
                {
                    return true; // a line not whole yet: read when the rest has come
                }
                string_t line = {text + reader->at, (uint32_t)(newline - (text + reader->at))};
                uint32_t number = reader->ranges.length + 1;
                reader->at = (uint32_t)(newline - text) + 1;
                if (!reader->in_entry)
                {
                    string_t fields[4] = {};
                    uint32_t source = 0;
                    uint32_t result = 0;
                    uint32_t count = 0;
                    if (!_fields(line, 4, fields) || !_hex(fields[0], reader->name_length) || !_count(fields[1], &source) || !_count(fields[2], &result) || !_count(fields[3], &count) || !source || !result || !count)
                    {
                        char quoted[_QUOTED_BYTES];
                        snprintf(words, capacity, "entry %u's header is not blame's: \"%s\"", number, _quoted(quoted, sizeof(quoted), line.data, line.length, 60));
                        return false;
                    }
                    reader->entry = {};
                    reader->entry.line = result - 1;
                    reader->entry.source_line = source - 1;
                    reader->entry.count = count;
                    reader->entry.commit = _blame_commit(reader, text, _span(text, fields[0]));
                    if (reader->entry.commit == UINT32_MAX)
                    {
                        return _room_refused(words, capacity, refused, "a commit it cites");
                    }
                    reader->in_entry = true;
                    continue;
                }
                _blame_commit_record_t *commit = &reader->commits.data[reader->entry.commit];
                string_t value = {};
                if (_tag(line, "filename", &value))
                {
                    if (!commit->described || !value.length)
                    {
                        snprintf(words, capacity, "entry %u %s", number, !value.length ? "names no file" : "cites a commit blame never described");
                        return false;
                    }
                    reader->entry.path = _span(text, value);
                    if (!list_push(&reader->ranges, reader->entry))
                    {
                        return _room_refused(words, capacity, refused, "an entry's lines"); // never an answer short of a range
                    }
                    reader->in_entry = false;
                    continue;
                }
                bool read = true;
                string_t fields[2] = {};
                if (_tag(line, "author", &value))
                {
                    commit->author = _span(text, value);
                    commit->described = true;
                }
                else if (_tag(line, "author-mail", &value))
                {
                    commit->author_mail = _span(text, value);
                }
                else if (_tag(line, "author-time", &value))
                {
                    commit->author_time = _span(text, value); // a date is never a failure: read by `_date` when handed over
                }
                else if (_tag(line, "author-tz", &value))
                {
                    commit->author_zone = _span(text, value);
                }
                else if (_tag(line, "committer", &value))
                {
                    commit->committer = _span(text, value);
                }
                else if (_tag(line, "committer-mail", &value))
                {
                    commit->committer_mail = _span(text, value);
                }
                else if (_tag(line, "committer-time", &value))
                {
                    commit->committer_time = _span(text, value);
                }
                else if (_tag(line, "committer-tz", &value))
                {
                    commit->committer_zone = _span(text, value);
                }
                else if (_tag(line, "summary", &value))
                {
                    commit->summary = _span(text, value);
                }
                else if (_tag(line, "previous", &value))
                {
                    read = _fields(value, 2, fields) && _hex(fields[0], reader->name_length);
                    reader->entry.previous = read ? _span(text, fields[0]) : _span_t{};
                    reader->entry.previous_path = read ? _span(text, fields[1]) : _span_t{};
                }
                // any other tag - `boundary`, `ignored`, `unblamable`, one git adds later - skipped, as git asks
                if (!read)
                {
                    char quoted[_QUOTED_BYTES];
                    snprintf(words, capacity, "entry %u's tag is not blame's: \"%s\"", number, _quoted(quoted, sizeof(quoted), line.data, line.length, 60));
                    return false;
                }
            }
            return true;
        }

        // A string of the output copied to `*at`, a zero after it, and `*at` moved past both.
        static string_t _copied(char **at, const char *text, _span_t span)
        {
            memcpy(*at, text + span.at, span.length);
            (*at)[span.length] = 0;
            string_t copy = {*at, span.length};
            *at += span.length + 1;
            return copy;
        }

        // A path as git wrote it - quoted where it quotes - unquoted to `*at`, a zero after it, and `*at` moved past
        // the room its written form took, which the unquoted never passes. -> false for one that will not unquote.
        static bool _unquoted(char **at, const char *text, _span_t span, string_t *path)
        {
            size_t length = 0;
            bool read = _unquote(text + span.at, span.length, *at, &length);
            (*at)[read ? length : 0] = 0;
            *path = {*at, read ? (uint32_t)length : 0};
            *at += span.length + 1;
            return read;
        }

        bool _blame_part(_blame_reader_t *reader, const char *text, allocator_t *allocator, blame_t *part, char *words, size_t capacity, bool *refused)
        {
            *part = {};
            uint32_t from = reader->taken;
            uint32_t to = reader->ranges.length;
            if (from == to)
            {
                return true; // nothing new: an empty part, holding nothing
            }
            // Which commits the part's ranges cite, each once, and the bytes its strings take, each with a zero.
            uint32_t known = reader->commits.length ? reader->commits.length : 1;
            uint32_t *local = allocate_array<uint32_t>(allocator, known);
            if (!local)
            {
                return _room_refused(words, capacity, refused, "a part's commits");
            }
            for (uint32_t index = 0; index < reader->commits.length; index++)
            {
                local[index] = UINT32_MAX;
            }
            uint32_t commit_count = 0;
            size_t bytes = 0;
            for (uint32_t index = from; index < to; index++)
            {
                const _blame_range_record_t &range = reader->ranges.data[index];
                bytes += range.path.length + 1 + range.previous.length + 1 + range.previous_path.length + 1;
                if (local[range.commit] == UINT32_MAX)
                {
                    local[range.commit] = commit_count++;
                    const _blame_commit_record_t &commit = reader->commits.data[range.commit];
                    bytes += commit.name.length + commit.author.length + commit.author_mail.length + commit.committer.length + commit.committer_mail.length + commit.summary.length + 6;
                }
            }
            size_t head = sizeof(blame_commit_t) * commit_count + sizeof(blame_range_t) * (to - from);
            size_t total = head + bytes + 1;
            if (total > UINT32_MAX)
            {
                free(allocator, local, sizeof(uint32_t) * known);
                snprintf(words, capacity, "a part past what one allocation holds");
                return false;
            }
            char *block = allocate_array<char>(allocator, total); // zeroed: its structs' fields and padding
            if (!block)
            {
                free(allocator, local, sizeof(uint32_t) * known);
                return _room_refused(words, capacity, refused, "a part");
            }
            part->_allocator = allocator;
            part->_text = block;
            part->_text_bytes = (uint32_t)total;
            part->commits = (blame_commit_t *)block;
            part->ranges = (blame_range_t *)(block + sizeof(blame_commit_t) * commit_count);
            char *at = block + head;
            bool read = true;
            for (uint32_t index = from; index < to && read; index++)
            {
                const _blame_range_record_t &range = reader->ranges.data[index];
                uint32_t slot = local[range.commit];
                blame_commit_t *commit = &part->commits[slot];
                if (!commit->object_name.data) // its first range in this part: described here
                {
                    const _blame_commit_record_t &record = reader->commits.data[range.commit];
                    _blame_commit_record_t shown = record.uncommitted ? _blame_commit_record_t{} : record; // the contents' own lines: git's "External file" is no author
                    commit->object_name = _copied(&at, text, record.name);
                    commit->uncommitted = record.uncommitted;
                    commit->author = _copied(&at, text, shown.author);
                    commit->author_mail = _copied(&at, text, shown.author_mail);
                    commit->committer = _copied(&at, text, shown.committer);
                    commit->committer_mail = _copied(&at, text, shown.committer_mail);
                    // The dates by the log's one reader: one git cannot read ("author-time 0" with "author-tz (unknown)"),
                    // a time past int64 (git's 18446744073709551615) or a zone past DATE_ZONE_MINUTES is unknown, never
                    // a failure. The contents' own lines have no date at all, and no bit.
                    if (!record.uncommitted && !_date(_at(text, record.author_time), _at(text, record.author_zone), &commit->author_time, &commit->author_zone))
                    {
                        commit->unread |= LOG_UNREAD_AUTHOR_DATE;
                    }
                    if (!record.uncommitted && !_date(_at(text, record.committer_time), _at(text, record.committer_zone), &commit->committer_time, &commit->committer_zone))
                    {
                        commit->unread |= LOG_UNREAD_COMMITTER_DATE;
                    }
                    commit->summary = _copied(&at, text, shown.summary);
                }
                blame_range_t *out = &part->ranges[index - from];
                out->line = range.line;
                out->count = range.count;
                out->source_line = range.source_line;
                out->commit = slot;
                read = _unquoted(&at, text, range.path, &out->path);
                out->previous = _copied(&at, text, range.previous);
                read = _unquoted(&at, text, range.previous_path, &out->previous_path) && read;
                if (!read)
                {
                    snprintf(words, capacity, "a path blame quoted as git never does: \"%.*s\"", (int)minimum(range.path.length, 60u), text + range.path.at);
                }
            }
            free(allocator, local, sizeof(uint32_t) * known);
            if (!read)
            {
                free(allocator, block, part->_text_bytes);
                *part = {};
                return false;
            }
            part->commit_count = commit_count;
            part->range_count = to - from;
            reader->taken = to;
            return true;
        }

        // ---- log -z ----

        void _log_reader_init(_log_reader_t *reader, allocator_t *allocator, uint32_t name_length, bool bodies)
        {
            *reader = {};
            reader->name_length = name_length;
            reader->field_count = bodies ? _LOG_FIELDS : _LOG_FIELDS - 1;
            list_init(&reader->records, allocator, 256);
        }

        void _log_reader_free(_log_reader_t *reader)
        {
            list_free(&reader->records);
            *reader = {};
        }

        // A field's bound, in bytes. The name keeps a byte past the repository's length, so a longer one is still read as
        // what it is - not this log's - and refused below; a date 64, past which it is unread; the parents keep
        // LOG_PARENTS_MAXIMUM names and the spaces between them.
        static uint32_t _log_field_bound(const _log_reader_t &reader, uint32_t field)
        {
            switch (field)
            {
            case 0:
                return reader.name_length + 1;
            case 1:
                return LOG_PARENTS_MAXIMUM * (reader.name_length + 1) - 1;
            case 4:
            case 7:
                return 64;
            case 8:
                return LOG_SUBJECT_BYTES;
            case 9:
                return LOG_BODY_BYTES;
            default:
                return LOG_NAME_BYTES; // the names and the mails
            }
        }

        // A field's bit when it met its bound: a date cut is a date unread; 0 for the name, whose cut is refused as no
        // field of this log's.
        static uint32_t _log_cut_bit(uint32_t field)
        {
            static const uint32_t BITS[_LOG_FIELDS] = {0, LOG_CUT_PARENTS, LOG_CUT_AUTHOR, LOG_CUT_AUTHOR_MAIL, LOG_UNREAD_AUTHOR_DATE, LOG_CUT_COMMITTER, LOG_CUT_COMMITTER_MAIL, LOG_UNREAD_COMMITTER_DATE, LOG_CUT_SUBJECT, LOG_CUT_BODY};
            return BITS[field];
        }

        static bool _continuation(char byte) { return ((uint8_t)byte & 0xc0) == 0x80; }

        // A log's date field: the time as the commit stores it, a space, and git's raw date - its time, a space, its zone.
        // -> false, time and zone 0, for any field not of that form, or a date `_date` does not read.
        static bool _log_date(string_t field, int64_t *seconds, int32_t *minutes)
        {
            *seconds = 0;
            *minutes = 0;
            uint32_t first = 0;
            while (first < field.length && field.data[first] != ' ')
            {
                first++;
            }
            uint32_t last = field.length;
            while (last > first && field.data[last - 1] != ' ')
            {
                last--;
            }
            if (first == field.length || last - 1 == first)
            {
                return false; // no raw date after the stored time: git could read none
            }
            return _date({field.data, first}, {field.data + last, field.length - last}, seconds, minutes);
        }

        // A whole record checked: the name and each parent at the repository's length - else not this log's. A date of no
        // form is never a failure: read as unknown, time and zone 0, its bit set.
        static bool _log_record_read(const _log_reader_t &reader, const char *text, _log_record_t *record)
        {
            string_t name = _at(text, record->fields[0]);
            string_t parents = _at(text, record->fields[1]);
            if ((record->cut & LOG_UNREAD_AUTHOR_DATE) || !_log_date(_at(text, record->fields[4]), &record->author_time, &record->author_zone))
            {
                record->cut |= LOG_UNREAD_AUTHOR_DATE;
                record->author_time = 0;
                record->author_zone = 0;
            }
            if ((record->cut & LOG_UNREAD_COMMITTER_DATE) || !_log_date(_at(text, record->fields[7]), &record->committer_time, &record->committer_zone))
            {
                record->cut |= LOG_UNREAD_COMMITTER_DATE;
                record->committer_time = 0;
                record->committer_zone = 0;
            }
            bool read = _hex(name, reader.name_length);
            // the parents: names at the repository's length, one space between them, none for a root
            for (uint32_t from = 0; read && from < parents.length; record->parent_count++)
            {
                read = from + reader.name_length <= parents.length && _hex({parents.data + from, reader.name_length}, reader.name_length);
                from += reader.name_length;
                read = read && (from == parents.length || parents.data[from] == ' ');
                from += 1;
            }
            return read;
        }

        bool _log_read(_log_reader_t *reader, list_t<char> *bytes, char *words, size_t capacity, bool *refused)
        {
            // What has come since the last read is past what was kept; `read` walks it once, and what is kept is moved
            // down to `write` - each byte moved at most once - so the read is linear in what came.
            char *text = bytes->data;
            uint32_t length = bytes->length;
            uint32_t read = reader->field_at + reader->field_kept;
            uint32_t write = read;
            while (read < length)
            {
                const char *zero = (const char *)memchr(text + read, 0, length - read);
                uint32_t end = zero ? (uint32_t)(zero - text) : length; // the field's bytes come this time: [read, end)
                uint32_t arrived = end - read;
                uint32_t room = reader->field_cut ? 0 : _log_field_bound(*reader, reader->field) - reader->field_kept;
                uint32_t kept = minimum(arrived, room);
                bool cut_here = arrived > room && !reader->field_cut;
                bool splits = cut_here && _continuation(text[read + kept]); // the first byte let go continues a sequence
                memmove(text + write, text + read, kept);
                write += kept;
                reader->field_kept += kept;
                reader->field_bytes += arrived;
                if (cut_here)
                {
                    reader->field_cut = true;
                    if (splits)
                    {
                        // Never half a sequence: its kept continuations and its lead let go too. Bytes that are no UTF-8
                        // stay as they came.
                        uint32_t back = 0;
                        while (back < 3 && back < reader->field_kept && _continuation(text[write - back - 1]))
                        {
                            back++;
                        }
                        if (back < reader->field_kept && (uint8_t)text[write - back - 1] >= 0xc0)
                        {
                            write -= back + 1;
                            reader->field_kept -= back + 1;
                        }
                    }
                }
                read = end;
                if (!zero)
                {
                    break; // the field goes on in what is still to come
                }
                // The field has ended: its zero kept after it.
                text[write] = 0;
                _log_record_t &record = reader->record;
                record.fields[reader->field] = {reader->field_at, reader->field_kept};
                record.cut |= reader->field_cut ? _log_cut_bit(reader->field) : 0;
                record.subject_bytes = reader->field == 8 ? reader->field_bytes : record.subject_bytes;
                record.body_bytes = reader->field == 9 ? reader->field_bytes : record.body_bytes;
                bool refused_cut = reader->field_cut && _log_cut_bit(reader->field) == 0;
                write += 1;
                read += 1;
                reader->field++;
                reader->field_at = write;
                reader->field_kept = 0;
                reader->field_bytes = 0;
                reader->field_cut = false;
                if (refused_cut || (reader->field == reader->field_count && !_log_record_read(*reader, text, &record)))
                {
                    char quoted[_QUOTED_BYTES];
                    string_t name = _at(text, record.fields[0]);
                    snprintf(words, capacity, "commit %u is not this log's: \"%s\"", reader->records.length + 1, _quoted(quoted, sizeof(quoted), name.data, name.length, 60));
                    list_truncate(bytes, write);
                    return false;
                }
                if (reader->field == reader->field_count)
                {
                    record.end = write;
                    if (!list_push(&reader->records, record))
                    {
                        list_truncate(bytes, write);
                        return _room_refused(words, capacity, refused, "a commit's record"); // never a log short of a commit
                    }
                    reader->record = {};
                    reader->field = 0;
                    reader->at = write;
                }
            }
            list_truncate(bytes, write); // a shrink: nothing to refuse
            return true;
        }

        bool _log_part(_log_reader_t *reader, list_t<char> *bytes, allocator_t *allocator, uint32_t most, log_t *part, bool *refused)
        {
            *part = {};
            uint32_t count = most ? minimum(reader->records.length, most) : reader->records.length;
            if (!count)
            {
                return true; // nothing new: an empty part, holding nothing
            }
            const char *text = bytes->data;
            size_t parents = 0;
            size_t sizes = 0;
            for (uint32_t index = 0; index < count; index++)
            {
                const _log_record_t &record = reader->records.data[index];
                parents += record.parent_count;
                sizes += (size_t)record.parent_count * (reader->name_length + 1); // each parent's name and its zero
                const uint32_t kept[] = {0, 2, 3, 5, 6, 8, 9};                    // the fields copied as they are: not the parents nor the times
                for (uint32_t index_kept = 0; index_kept < PYCO_COUNT_OF(kept); index_kept++)
                {
                    sizes += record.fields[kept[index_kept]].length + 1;
                }
            }
            size_t head = sizeof(log_commit_t) * count + sizeof(string_t) * parents;
            size_t total = head + sizes;
            if (total > UINT32_MAX)
            {
                return false;
            }
            char *block = allocate_array<char>(allocator, total); // zeroed: its structs' fields and padding
            if (!block)
            {
                if (refused)
                {
                    *refused = true; // the records kept: a part asked again is whole
                }
                return false;
            }
            part->_allocator = allocator;
            part->_text = block;
            part->_text_bytes = (uint32_t)total;
            part->commits = (log_commit_t *)block;
            string_t *parent_at = (string_t *)(block + sizeof(log_commit_t) * count);
            char *at = block + head;
            for (uint32_t index = 0; index < count; index++)
            {
                const _log_record_t &record = reader->records.data[index];
                log_commit_t *commit = &part->commits[index];
                commit->object_name = _copied(&at, text, record.fields[0]);
                commit->parents = parent_at;
                commit->parent_count = record.parent_count;
                for (uint32_t parent = 0; parent < record.parent_count; parent++)
                {
                    _span_t name = {record.fields[1].at + parent * (reader->name_length + 1), reader->name_length};
                    parent_at[parent] = _copied(&at, text, name);
                }
                parent_at += record.parent_count;
                commit->author = _copied(&at, text, record.fields[2]);
                commit->author_mail = _copied(&at, text, record.fields[3]);
                commit->author_time = record.author_time;
                commit->author_zone = record.author_zone;
                commit->committer = _copied(&at, text, record.fields[5]);
                commit->committer_mail = _copied(&at, text, record.fields[6]);
                commit->committer_time = record.committer_time;
                commit->committer_zone = record.committer_zone;
                commit->subject = _copied(&at, text, record.fields[8]);
                commit->body = _copied(&at, text, record.fields[9]); // {0, 0} without bodies: empty
                commit->cut = record.cut;
                commit->subject_bytes = record.subject_bytes;
                commit->body_bytes = record.body_bytes;
            }
            part->commit_count = count;

            // The records given let go, and their bytes: everything after them moves down to the front.
            uint32_t consumed = reader->records.data[count - 1].end;
            memmove(bytes->data, bytes->data + consumed, bytes->length - consumed);
            list_truncate(bytes, bytes->length - consumed); // a shrink: nothing to refuse
            uint32_t left = reader->records.length - count;
            memmove(reader->records.data, reader->records.data + count, sizeof(_log_record_t) * left);
            list_truncate(&reader->records, left);
            for (uint32_t index = 0; index < left; index++)
            {
                _log_record_t &record = reader->records.data[index];
                for (uint32_t field = 0; field < reader->field_count; field++)
                {
                    record.fields[field].at -= consumed;
                }
                record.end -= consumed;
            }
            for (uint32_t field = 0; field < reader->field; field++)
            {
                reader->record.fields[field].at -= consumed; // the record being read: its fields so far
            }
            reader->at -= consumed;
            reader->field_at -= consumed;
            return true;
        }

        // ---- for-each-ref ----

        // "ahead 3" -> 3, the word and its space before the number.
        static bool _track_count(string_t text, const char *word, uint32_t *count)
        {
            string_t value = {};
            return _tag(text, word, &value) && _count(value, count);
        }

        bool _track_parse(string_t track, ref_t *ref)
        {
            ref->ahead = ref->behind = 0;
            ref->gone = false;
            if (!track.length)
            {
                return true; // in step with its upstream, or none
            }
            if (_is(track, "gone"))
            {
                ref->gone = true;
                return true;
            }
            const char *comma = (const char *)memchr(track.data, ',', track.length);
            if (comma)
            {
                string_t ahead = {track.data, (uint32_t)(comma - track.data)};
                string_t behind = {comma + 1, track.length - (uint32_t)(comma + 1 - track.data)};
                return behind.length > 1 && behind.data[0] == ' ' && _track_count(ahead, "ahead", &ref->ahead) && _track_count({behind.data + 1, behind.length - 1}, "behind", &ref->behind);
            }
            return _track_count(track, "ahead", &ref->ahead) || _track_count(track, "behind", &ref->behind);
        }

        static bool _starts(string_t text, const char *prefix) { return text.length >= strlen(prefix) && memcmp(text.data, prefix, strlen(prefix)) == 0; }

        bool _refs_parse(allocator_t *allocator, char *text, uint32_t length, uint32_t name_length, bool tracking, refs_t *refs, char *words, size_t capacity, bool *refused)
        {
            *refs = {};
            if (length && text[length - 1] != '\n')
            {
                snprintf(words, capacity, "its last ref is not ended: the output was cut short");
                return false;
            }
            uint32_t lines = 0;
            for (uint32_t at = 0; at < length; at++)
            {
                lines += text[at] == '\n';
            }
            uint32_t ref_capacity = lines ? lines : 1;
            ref_t *entries = allocate_array<ref_t>(allocator, ref_capacity);
            if (!entries)
            {
                return _room_refused(words, capacity, refused, "its refs");
            }
            uint32_t count = 0;
            for (uint32_t at = 0; at < length; count++)
            {
                const char *newline = (const char *)memchr(text + at, '\n', length - at);
                string_t line = {text + at, (uint32_t)(newline - (text + at))};
                at = (uint32_t)(newline - text) + 1;
                // Nine fields: eight ended by a NUL, the subject the rest of the line.
                string_t fields[9] = {};
                bool split = true;
                uint32_t from = 0;
                for (uint32_t field = 0; field < 8 && split; field++)
                {
                    const char *end = from < line.length ? (const char *)memchr(line.data + from, 0, line.length - from) : nullptr;
                    split = end != nullptr;
                    fields[field] = split ? string_t{line.data + from, (uint32_t)(end - (line.data + from))} : string_t{};
                    from = split ? (uint32_t)(end - line.data) + 1 : from;
                }
                fields[8] = split ? string_t{line.data + from, line.length - from} : string_t{};
                ref_t *ref = &entries[count];
                *ref = {};
                ref->name = fields[0];
                ref->kind = _starts(fields[0], "refs/heads/") ? ref_kind_t::branch : _starts(fields[0], "refs/remotes/") ? ref_kind_t::remote
                                                                                                                         : ref_kind_t::tag;
                ref->object_type = fields[1];
                ref->object_name = fields[2];
                ref->peeled = fields[3];
                ref->symbolic = fields[4];
                ref->head = _is(fields[5], "*");
                ref->upstream = fields[6];
                ref->subject = fields[8];
                bool read = split && (_starts(fields[0], "refs/heads/") || _starts(fields[0], "refs/remotes/") || _starts(fields[0], "refs/tags/")) && _hex(fields[2], name_length) &&
                            (!fields[3].length || _hex(fields[3], name_length)) && (_is(fields[5], "*") || _is(fields[5], " ")) && _track_parse(fields[7], ref);
                ref->tracked = read && tracking && ref->upstream.length && !ref->gone;
                if (!read)
                {
                    char quoted[_QUOTED_BYTES];
                    snprintf(words, capacity, "ref %u is not for-each-ref's: \"%s\"", count + 1, _quoted(quoted, sizeof(quoted), line.data, line.length, 60));
                    free(allocator, entries, sizeof(ref_t) * ref_capacity);
                    *refs = {};
                    return false;
                }
            }
            refs->refs = entries;
            refs->ref_count = count;
            refs->_allocator = allocator;
            refs->_text = text;
            refs->_text_bytes = length + 1;
            refs->_ref_capacity = ref_capacity;
            return true;
        }

        switch_refusal_t _switch_refusal(const char *said, size_t length)
        {
            // git's two fixed sentences in the C locale (shown, git 2.50.1: "error: Your local changes to the following files
            // would be overwritten by checkout:", "error: The following untracked working tree files would be overwritten
            // by checkout:"), matched without their last words, which name the command
            static const char LOCAL[] = "Your local changes to the following files would be overwritten";
            static const char UNTRACKED[] = "untracked working tree files would be overwritten";
            string_t text = {said, (uint32_t)length};
            text::find_options_t options = {};
            uint32_t at = 0;
            if (said && text::find(text, string(LOCAL), 0, options, &at))
            {
                return switch_refusal_t::local_changes;
            }
            if (said && text::find(text, string(UNTRACKED), 0, options, &at))
            {
                return switch_refusal_t::untracked_overwritten;
            }
            return switch_refusal_t::failed;
        }

        bool _stash_list_parse(allocator_t *allocator, char *text, uint32_t length, uint32_t name_length, stash_list_t *stashes, char *words, size_t capacity, bool *refused)
        {
            *stashes = {};
            if (length && text[length - 1] != 0)
            {
                snprintf(words, capacity, "its last stash is not ended: the output was cut short");
                return false;
            }
            uint32_t records = 0;
            for (uint32_t at = 0; at < length; at++)
            {
                records += text[at] == 0;
            }
            uint32_t kept = minimum(records, STASH_LIST_MAXIMUM);
            uint32_t entry_capacity = kept ? kept : 1;
            stash_entry_t *entries = allocate_array<stash_entry_t>(allocator, entry_capacity);
            if (!entries)
            {
                return _room_refused(words, capacity, refused, "its stash entries");
            }
            uint32_t count = 0;
            for (uint32_t at = 0; at < length && count < kept; count++)
            {
                const char *record = text + at;
                uint32_t record_length = (uint32_t)strlen(record); // ended by the zero checked above
                at += record_length + 1;
                // stash@{n} US object name US seconds US subject - the subject the rest, a unit separator in it its own
                size_t walk = 7; // past "stash@{"
                uint32_t index = 0;
                int64_t seconds = 0;
                bool read = record_length > 9 && memcmp(record, "stash@{", 7) == 0;
                read = read && _number(record, record_length, &walk, &index) && walk + 1 < record_length && record[walk] == '}' && record[walk + 1] == 0x1f;
                walk += 2;
                string_t object_name = {record + walk, name_length};
                read = read && walk + name_length < record_length && _object_name_valid(object_name, name_length) && record[walk + name_length] == 0x1f;
                walk += name_length + 1;
                uint32_t digits = 0;
                while (read && walk < record_length && _digit(record[walk]) && digits < 18)
                {
                    seconds = seconds * 10 + (record[walk] - '0');
                    walk++;
                    digits++;
                }
                read = read && digits > 0 && walk < record_length && record[walk] == 0x1f && index == count;
                if (!read)
                {
                    char quoted[_QUOTED_BYTES];
                    snprintf(words, capacity, "stash %u is not stash list's: \"%s\"", count + 1, _quoted(quoted, sizeof(quoted), record, record_length, 60));
                    free(allocator, entries, sizeof(stash_entry_t) * entry_capacity);
                    *stashes = {};
                    return false;
                }
                entries[count].index = index;
                entries[count].time = seconds;
                entries[count].subject = {record + walk + 1, record_length - (uint32_t)walk - 1};
                entries[count].object_name = object_name;
            }
            stashes->entries = entries;
            stashes->entry_count = count;
            stashes->more = records > STASH_LIST_MAXIMUM;
            stashes->_allocator = allocator;
            stashes->_text = text;
            stashes->_text_bytes = length + 1;
            stashes->_entry_capacity = entry_capacity;
            return true;
        }

        marker_size_kind_t _marker_size_of(string_t value, uint32_t *size)
        {
            *size = 0;
            if (string_equals(value, string("unspecified")))
            {
                *size = text::CONFLICT_MARKER_SIZE;
                return marker_size_kind_t::unspecified;
            }
            // `atoi`'s reading: white space, a sign, then digits, and whatever follows them ignored - so "12x" is 12, as
            // in git. Counted only as far as the cap: past it is `too_large` whatever the rest says, never an overflow.
            uint32_t at = 0;
            while (at < value.length && (value.data[at] == ' ' || (value.data[at] >= '\t' && value.data[at] <= '\r')))
            {
                at++;
            }
            bool negative = at < value.length && value.data[at] == '-';
            at += at < value.length && (value.data[at] == '-' || value.data[at] == '+') ? 1 : 0;
            uint32_t number = 0;
            bool digits = false;
            bool past = false;
            for (; at < value.length && value.data[at] >= '0' && value.data[at] <= '9'; at++)
            {
                digits = true;
                number = past ? number : number * 10 + (uint32_t)(value.data[at] - '0');
                past = past || number > text::CONFLICT_MARKER_SIZE_MAXIMUM;
            }
            if (!digits || negative || number == 0)
            {
                *size = text::CONFLICT_MARKER_SIZE; // git's 7 for a value that is not above 0 - "set" and "unset" among them
                return marker_size_kind_t::not_a_size;
            }
            if (past)
            {
                return marker_size_kind_t::too_large; // no region looked for: `size` 0
            }
            *size = number;
            return marker_size_kind_t::sized;
        }

        bool _marker_sizes_parse(allocator_t *allocator, char *text, uint32_t length, string_t asked, uint32_t asked_count, marker_sizes_t *sizes, char *words, size_t capacity, bool *refused)
        {
            *sizes = {};
            if (!asked_count || (length && text[length - 1] != 0))
            {
                snprintf(words, capacity, !asked_count ? "no path was asked" : "its last record is not ended: the output was cut short");
                return false;
            }
            marker_size_t *answers = allocate_array<marker_size_t>(allocator, asked_count);
            if (!answers)
            {
                return _room_refused(words, capacity, refused, "its sizes");
            }
            uint32_t at = 0;
            uint32_t asked_at = 0;
            uint32_t count = 0;
            const char *wrong = nullptr;
            char quoted[_QUOTED_BYTES];
            while (at < length && !wrong)
            {
                string_t field[3] = {};
                for (uint32_t index = 0; index < 3; index++)
                {
                    field[index] = {text + at, at < length ? (uint32_t)strlen(text + at) : 0};
                    at += field[index].length + 1;
                }
                if (at > length)
                {
                    wrong = "a record of fewer than three fields";
                    break;
                }
                if (count == asked_count)
                {
                    wrong = "more records than paths asked";
                    break;
                }
                string_t expected = {asked.data + asked_at, (uint32_t)strlen(asked.data + asked_at)};
                asked_at += expected.length + 1;
                if (!string_equals(field[0], expected))
                {
                    snprintf(words, capacity, "record %u is for \"%s\", which was not the path asked there", count + 1, _quoted(quoted, sizeof(quoted), field[0].data, field[0].length, 60));
                    wrong = words;
                    break;
                }
                if (!string_equals(field[1], string("conflict-marker-size")))
                {
                    snprintf(words, capacity, "record %u names \"%s\", not conflict-marker-size", count + 1, _quoted(quoted, sizeof(quoted), field[1].data, field[1].length, 60));
                    wrong = words;
                    break;
                }
                marker_size_t &answer = answers[count++];
                answer = {};
                answer.path = field[0];
                answer.kind = _marker_size_of(field[2], &answer.size);
                _quoted(answer.value, sizeof(answer.value), field[2].data, field[2].length, MARKER_SIZE_VALUE_BYTES);
                answer.value_cut = field[2].length > MARKER_SIZE_VALUE_BYTES;
            }
            if (!wrong && count != asked_count)
            {
                wrong = "fewer records than paths asked";
            }
            if (wrong)
            {
                if (wrong != words)
                {
                    snprintf(words, capacity, "%s", wrong);
                }
                free(allocator, answers, sizeof(marker_size_t) * asked_count);
                return false;
            }
            sizes->sizes = answers;
            sizes->size_count = count;
            sizes->_allocator = allocator;
            sizes->_text = text;
            sizes->_text_bytes = length + 1;
            return true;
        }

        // ---- worktree list --porcelain -z ----

        bool _worktrees_parse(allocator_t *allocator, char *text, uint32_t length, uint32_t name_length, worktrees_t *worktrees, char *words, size_t capacity, bool *refused)
        {
            *worktrees = {};
            if (length && (text[length - 1] != 0 || length < 2 || text[length - 2] != 0))
            {
                snprintf(words, capacity, "its last worktree is not ended: the output was cut short");
                return false;
            }
            uint32_t records = 0;
            for (uint32_t at = 0; at + 1 < length; at++)
            {
                records += text[at] == 0 && text[at + 1] == 0;
            }
            uint32_t worktree_capacity = records ? records : 1;
            worktree_t *entries = allocate_array<worktree_t>(allocator, worktree_capacity);
            if (!entries)
            {
                return _room_refused(words, capacity, refused, "its worktrees");
            }
            uint32_t count = 0;
            bool open = false;
            bool read = true;
            for (uint32_t at = 0; at < length && read;)
            {
                string_t field = {text + at, (uint32_t)strlen(text + at)};
                at += field.length + 1;
                string_t value = {};
                if (!field.length)
                {
                    read = open; // a worktree's end
                    open = false;
                    count += read;
                    continue;
                }
                if (_tag(field, "worktree", &value))
                {
                    read = !open && count < worktree_capacity && value.length && _absolute(value);
                    if (read)
                    {
                        entries[count] = {};
                        entries[count].path = value;
                        open = true;
                    }
                    continue;
                }
                read = open;
                worktree_t *tree = read ? &entries[count] : nullptr;
                if (!read)
                {
                    break;
                }
                if (_tag(field, "HEAD", &value))
                {
                    read = _hex(value, name_length);
                    tree->head = value;
                }
                else if (_tag(field, "branch", &value))
                {
                    read = _starts(value, "refs/heads/");
                    tree->branch = value;
                }
                else if (_is(field, "detached"))
                {
                    tree->detached = true;
                }
                else if (_is(field, "bare"))
                {
                    tree->bare = true;
                }
                else if (_is(field, "locked") || _tag(field, "locked", &value))
                {
                    tree->locked = true;
                    tree->locked_reason = value;
                }
                else if (_is(field, "prunable") || _tag(field, "prunable", &value))
                {
                    tree->prunable = true;
                    tree->prunable_reason = value;
                }
                // any other field - one git adds later - skipped
            }
            if (!read || open)
            {
                snprintf(words, capacity, "worktree %u is not worktree list's", count + 1);
                free(allocator, entries, sizeof(worktree_t) * worktree_capacity);
                *worktrees = {};
                return false;
            }
            worktrees->worktrees = entries;
            worktrees->worktree_count = count;
            worktrees->_allocator = allocator;
            worktrees->_text = text;
            worktrees->_text_bytes = length + 1;
            worktrees->_worktree_capacity = worktree_capacity;
            return true;
        }

        // ---- one file's hunks: `git diff -p` ----

        // A decimal number of a hunk's "@@" line at `*at`, not past `end` and no larger than UINT32_MAX; `*at` moved past it.
        static bool _hunk_number(const char **at, const char *end, uint32_t *value)
        {
            uint64_t number = 0;
            uint32_t digits = 0;
            while (*at < end && **at >= '0' && **at <= '9')
            {
                number = number * 10 + (uint64_t)(**at - '0');
                if (number > UINT32_MAX)
                {
                    return false;
                }
                digits++;
                (*at)++;
            }
            *value = (uint32_t)number;
            return digits > 0;
        }

        // One side's "<sign>start[,count]": a count left out is 1.
        static bool _hunk_side(const char **at, const char *end, char sign, uint32_t *start, uint32_t *count)
        {
            if (*at >= end || **at != sign)
            {
                return false;
            }
            (*at)++;
            if (!_hunk_number(at, end, start))
            {
                return false;
            }
            *count = 1;
            if (*at < end && **at == ',')
            {
                (*at)++;
                return _hunk_number(at, end, count);
            }
            return true;
        }

        // "@@ -a[,b] +c[,d] @@" and whatever follows it on the line (the function git found).
        static bool _hunk_header(string_t line, hunk_t *hunk)
        {
            const char *at = line.data + 3;
            const char *end = line.data + line.length;
            if (!_hunk_side(&at, end, '-', &hunk->old_start, &hunk->old_count) || at >= end || *at != ' ')
            {
                return false;
            }
            at++;
            return _hunk_side(&at, end, '+', &hunk->new_start, &hunk->new_count) && end - at >= 3 && memcmp(at, " @@", 3) == 0;
        }

        static bool _line_starts(string_t line, const char *prefix) { return line.length >= strlen(prefix) && memcmp(line.data, prefix, strlen(prefix)) == 0; }

        // A header line naming a submodule: its mode, 160000, at the line's end ("index a..b 160000", "new mode 160000").
        static bool _submodule_line(string_t line) { return line.length >= 7 && memcmp(line.data + line.length - 7, " 160000", 7) == 0; }

        bool _hunks_parse(allocator_t *allocator, char *text, uint32_t length, side_t side, hunks_t *hunks, char *words, size_t capacity, bool *refused, bool cut_short)
        {
            *hunks = {};
            uint32_t whole = length; // the text's own length: what close gives back
            if (cut_short)
            {
                while (length && text[length - 1] != '\n')
                {
                    length--; // cut at the bound: read to its last whole line
                }
            }
            if (length && text[length - 1] != '\n')
            {
                snprintf(words, capacity, "its last line is not ended: the output was cut short");
                return false;
            }
            uint32_t hunk_capacity = 1;
            for (uint32_t at = 0; at < length; at = (uint32_t)((const char *)memchr(text + at, '\n', length - at) - text) + 1)
            {
                hunk_capacity += length - at >= 3 && memcmp(text + at, "@@ ", 3) == 0;
            }
            hunk_t *entries = allocate_array<hunk_t>(allocator, hunk_capacity);
            if (!entries)
            {
                return _room_refused(words, capacity, refused, "its hunks");
            }
            uint32_t count = 0;
            uint32_t files = 0;      // "diff --git", "diff --cc" or "diff --combined" lines
            uint32_t unmerged = 0;   // "* Unmerged path" lines: a conflict's, which a "diff --cc" of the same file may follow
            bool combined = false;   // a conflict's diff: its hunks are not read
            bool plain_file = false; // a "diff --git": a file whose hunks are read
            bool binary = false;
            bool whole_only = false;
            uint32_t header_begin = 0, header_end = 0;
            bool in_header = false;
            const char *wrong = nullptr;
            bool ended_by_cut = false; // the hunk the cut ended: left out, and nothing read after it
            uint32_t at = 0;
            while (at < length && !wrong && !ended_by_cut)
            {
                uint32_t line_end = (uint32_t)((const char *)memchr(text + at, '\n', length - at) - text);
                string_t line = {text + at, line_end - at};
                uint32_t next = line_end + 1;
                if (_line_starts(line, "diff --git ") || _line_starts(line, "diff --cc ") || _line_starts(line, "diff --combined "))
                {
                    files++;
                    combined = !_line_starts(line, "diff --git ");
                    plain_file = plain_file || !combined;
                    whole_only = whole_only || combined;
                    in_header = !combined;
                    header_begin = at;
                    header_end = next;
                    if (files > 1 || (unmerged && plain_file))
                    {
                        wrong = "more than one file's diff: hunks are asked of one file";
                    }
                    at = next;
                    continue;
                }
                if (_line_starts(line, "* Unmerged path "))
                {
                    unmerged++;
                    whole_only = true;
                    if (unmerged > 1 || plain_file)
                    {
                        wrong = "more than one file's diff: hunks are asked of one file";
                    }
                    at = next;
                    continue;
                }
                if (combined)
                {
                    at = next; // a conflict's lines, each led by two columns: never read
                    continue;
                }
                if (!files)
                {
                    wrong = "a line before its file's \"diff --git\"";
                    break;
                }
                if (_line_starts(line, "@@ "))
                {
                    if (count >= hunk_capacity || !_hunk_header(line, &entries[count]))
                    {
                        wrong = "a hunk's \"@@\" line is not git's";
                        break;
                    }
                    in_header = false;
                    hunk_t *hunk = &entries[count];
                    uint32_t old_left = hunk->old_count, new_left = hunk->new_count;
                    uint32_t lines_begin = next;
                    at = next;
                    bool after_line = false; // a "\" line follows a line of the hunk's
                    while (!wrong && (old_left || new_left || (at < length && text[at] == '\\')))
                    {
                        if (at >= length)
                        {
                            ended_by_cut = cut_short;
                            wrong = cut_short ? nullptr : "a hunk with fewer lines than its counts";
                            break;
                        }
                        uint32_t body_end = (uint32_t)((const char *)memchr(text + at, '\n', length - at) - text);
                        char kind = body_end == at ? ' ' : text[at]; // an empty line: a blank context's (diff.suppressBlankEmpty)
                        if (kind == '\\')
                        {
                            if (!after_line)
                            {
                                wrong = "a \"\\\" line with no line before it";
                            }
                            after_line = false;
                        }
                        else if (kind == ' ' && old_left && new_left)
                        {
                            old_left--;
                            new_left--;
                            after_line = true;
                        }
                        else if (kind == '-' && old_left)
                        {
                            old_left--;
                            after_line = true;
                        }
                        else if (kind == '+' && new_left)
                        {
                            new_left--;
                            after_line = true;
                        }
                        else
                        {
                            wrong = "a hunk's line past its counts, or of another kind";
                        }
                        at = body_end + 1;
                    }
                    if (ended_by_cut)
                    {
                        break;
                    }
                    hunk->lines = {text + lines_begin, at - lines_begin};
                    count++;
                    continue;
                }
                if (!in_header)
                {
                    wrong = "a line after a hunk's counts that is no hunk's";
                    break;
                }
                if (_line_starts(line, "Binary files "))
                {
                    binary = true;
                    whole_only = true;
                }
                else if (_line_starts(line, "new file mode ") || _line_starts(line, "deleted file mode ") || _submodule_line(line))
                {
                    whole_only = true;
                }
                header_end = next;
                at = next;
            }
            if (wrong)
            {
                snprintf(words, capacity, "%s (hunk %u)", wrong, count + 1);
                free(allocator, entries, sizeof(hunk_t) * hunk_capacity);
                *hunks = {};
                return false;
            }
            hunks->side = side;
            hunks->header = plain_file && !combined ? string_t{text + header_begin, header_end - header_begin} : string_t{};
            hunks->hunks = entries;
            hunks->hunk_count = count;
            hunks->binary = binary;
            hunks->whole_only = whole_only;
            hunks->cut = cut_short;
            hunks->_allocator = allocator;
            hunks->_text = text;
            hunks->_text_bytes = whole + 1;
            hunks->_hunk_capacity = hunk_capacity;
            return true;
        }

        // ---- git's two ignore sources ----

        bool _excludes_default(const char *xdg, const char *home, char *out, size_t capacity)
        {
            if (xdg && xdg[0])
            {
                return snprintf(out, capacity, "%s/git/ignore", xdg) < (int)capacity;
            }
            if (home)
            {
                return snprintf(out, capacity, "%s/.config/git/ignore", home) < (int)capacity;
            }
            out[0] = 0;
            return false;
        }

        bool _excludes_setting(string_t output, string_t *origin, string_t *value)
        {
            *origin = {};
            *value = {};
            const char *first = (const char *)memchr(output.data, 0, output.length);
            if (!first)
            {
                return false;
            }
            string_t named = {output.data, (uint32_t)(first - output.data)};
            uint32_t at = named.length + 1;
            const char *second = at < output.length ? (const char *)memchr(output.data + at, 0, output.length - at) : nullptr;
            if (!second || (uint32_t)(second - output.data) + 1 != output.length || !named.length)
            {
                return false; // one origin, one value, nothing after
            }
            *value = {output.data + at, (uint32_t)(second - (output.data + at))};
            *origin = _starts(named, "file:") ? string_t{named.data + 5, named.length - 5} : named;
            return value->length > 0;
        }

        // ---- sync (slice 2) ----

        // A line of the network part's error stream ended: a progress line (ended by \r) is the newest, escaped; any other
        // (ended by \n, not empty) goes to the ring's end, escaped, the ring's oldest lines let go to make room.
        static void _sync_line_ended(_sync_state_t *sync, bool progress)
        {
            if (!sync->line_length)
            {
                return;
            }
            if (progress)
            {
                _quoted(sync->progress, sizeof(sync->progress), sync->line, sync->line_length, UINT32_MAX);
            }
            else
            {
                char escaped[sizeof(sync->line) * 4 + 2];
                _quoted(escaped, sizeof(escaped) - 1, sync->line, sync->line_length, UINT32_MAX);
                uint32_t length = (uint32_t)strlen(escaped);
                length = minimum(length, (uint32_t)sizeof(sync->ring) - 2);
                escaped[length++] = '\n';
                if (sync->ring_length + length > sizeof(sync->ring))
                {
                    // the oldest lines let go, whole: from the first line end at or past what must go
                    uint32_t drop = sync->ring_length + length - (uint32_t)sizeof(sync->ring);
                    while (drop < sync->ring_length && sync->ring[drop - 1] != '\n')
                    {
                        drop++;
                    }
                    drop = minimum(drop, sync->ring_length);
                    memmove(sync->ring, sync->ring + drop, sync->ring_length - drop);
                    sync->ring_length -= drop;
                }
                memcpy(sync->ring + sync->ring_length, escaped, length);
                sync->ring_length += length;
            }
            sync->line_length = 0;
            sync->line_past = false;
        }

        void _sync_error_read(_sync_state_t *sync, const char *bytes, uint32_t length)
        {
            for (uint32_t index = 0; index < length; index++)
            {
                char byte = bytes[index];
                if (byte == '\r' || byte == '\n')
                {
                    _sync_line_ended(sync, byte == '\r');
                    continue;
                }
                if (sync->line_length < sizeof(sync->line))
                {
                    sync->line[sync->line_length++] = byte;
                }
                else
                {
                    sync->line_past = true; // a line past its room: cut, the rest of it let go
                }
            }
        }

        static bool _ring_has(const char *ring, uint32_t length, const char *marker)
        {
            size_t marker_length = strlen(marker);
            for (uint32_t at = 0; at + marker_length <= length; at++)
            {
                if (memcmp(ring + at, marker, marker_length) == 0)
                {
                    return true;
                }
            }
            return false;
        }

        sync_refusal_t _sync_words_refusal(const char *ring, uint32_t length)
        {
            // git's, curl's and OpenSSH's own words in the C locale: a miss is `failed`, never a wrong refusal - the words
            // are kept either way.
            static const char *const credentials[] = {"terminal prompts disabled", "Permission denied (publickey", "Authentication failed", "Host key verification failed", "could not read Username", "could not read Password"};
            static const char *const unreachable[] = {"Could not resolve host", "Could not resolve hostname", "Connection refused", "Network is unreachable", "Operation timed out", "Connection timed out", "No route to host"};
            for (uint32_t index = 0; index < PYCO_COUNT_OF(credentials); index++)
            {
                if (_ring_has(ring, length, credentials[index]))
                {
                    return sync_refusal_t::credentials;
                }
            }
            for (uint32_t index = 0; index < PYCO_COUNT_OF(unreachable); index++)
            {
                if (_ring_has(ring, length, unreachable[index]))
                {
                    return sync_refusal_t::unreachable;
                }
            }
            return sync_refusal_t::failed;
        }

        void _sync_words(const char *ring, uint32_t length, char *out, size_t capacity)
        {
            PYCO_ASSERT(capacity > 0);
            out[0] = 0;
            string_t chosen = {};
            string_t last = {};
            uint32_t begin = 0;
            for (uint32_t at = 0; at <= length; at++)
            {
                if (at < length && ring[at] != '\n')
                {
                    continue;
                }
                string_t line = {ring + begin, at - begin};
                if (line.length)
                {
                    last = line;
                    if (_starts(line, "fatal: ") || _starts(line, "error: "))
                    {
                        chosen = line;
                    }
                }
                begin = at + 1;
            }
            string_t words = chosen.length ? chosen : last;
            size_t kept = minimum((size_t)words.length, capacity - 1); // already escaped: copied as it is
            if (kept)
            {
                memcpy(out, words.data, kept);
            }
            out[kept] = 0;
        }

        bool _push_porcelain_parse(const char *text, uint32_t length, string_t to, sync_refusal_t *refusal, ref_change_t *change, bool *changed, char *reason, size_t capacity)
        {
            *refusal = sync_refusal_t::failed;
            *changed = false;
            *change = ref_change_t::moved;
            reason[0] = 0;
            uint32_t begin = 0;
            uint32_t lines = 0;
            for (uint32_t at = 0; at <= length && lines < 64; at++)
            {
                if (at < length && text[at] != '\n')
                {
                    continue;
                }
                string_t line = {text + begin, at - begin};
                begin = at + 1;
                lines++;
                // <flag>\t<from>:<to>\t<summary>: the flag, then two tabs; the line's to is the part after the last ':'
                // of the middle field (a from is a ref, never holding ':'; a deletion's from is empty)
                if (line.length < 4 || line.length > 4096 || line.data[1] != '\t')
                {
                    continue;
                }
                const char *second = (const char *)memchr(line.data + 2, '\t', line.length - 2);
                if (!second)
                {
                    continue;
                }
                string_t middle = {line.data + 2, (uint32_t)(second - (line.data + 2))};
                const char *colon = (const char *)memchr(middle.data, ':', middle.length);
                if (!colon)
                {
                    continue;
                }
                string_t line_to = {colon + 1, middle.length - (uint32_t)(colon + 1 - middle.data)};
                if (line_to.length != to.length || memcmp(line_to.data, to.data, to.length) != 0)
                {
                    continue;
                }
                string_t summary = {second + 1, line.length - (uint32_t)(second + 1 - line.data)};
                const char *open = (const char *)memchr(summary.data, '(', summary.length);
                if (open && summary.data[summary.length - 1] == ')')
                {
                    _quoted(reason, capacity, open + 1, (size_t)(summary.data + summary.length - 1 - (open + 1)), UINT32_MAX);
                }
                switch (line.data[0])
                {
                case ' ':
                    *refusal = sync_refusal_t::none;
                    *change = ref_change_t::moved;
                    *changed = true;
                    return true;
                case '*':
                    *refusal = sync_refusal_t::none;
                    *change = ref_change_t::added;
                    *changed = true;
                    return true;
                case '-':
                    *refusal = sync_refusal_t::none;
                    *change = ref_change_t::removed;
                    *changed = true;
                    return true;
                case '=':
                    *refusal = sync_refusal_t::none; // up to date: nothing moved
                    return true;
                case '!':
                    *refusal = _starts(summary, "[remote rejected]") ? sync_refusal_t::remote_rejected : _starts(summary, "[rejected]") ? sync_refusal_t::rejected
                                                                                                                                        : sync_refusal_t::failed;
                    return true;
                default:
                    *refusal = sync_refusal_t::failed; // '+' is a force, which this door never asks: not a form it reads
                    return true;
                }
            }
            return false;
        }

        // A for-each-ref `<object name> <ref name>` line: -> false where it is not that form.
        static bool _ref_line(string_t line, string_t *name, string_t *object)
        {
            const char *space = (const char *)memchr(line.data, ' ', line.length);
            if (!space || space == line.data || space + 1 == line.data + line.length)
            {
                return false;
            }
            *object = {line.data, (uint32_t)(space - line.data)};
            *name = {space + 1, line.length - (uint32_t)(space + 1 - line.data)};
            return _hex(*object, object->length) && (object->length == 40 || object->length == 64);
        }

        // The next line that is not empty: a symbolic ref's is (the format leaves it out).
        static bool _next_line(const char *text, uint32_t length, uint32_t *at, string_t *line)
        {
            while (*at < length)
            {
                const char *end = (const char *)memchr(text + *at, '\n', length - *at);
                uint32_t stop = end ? (uint32_t)(end - text) : length;
                *line = {text + *at, stop - *at};
                *at = stop + 1;
                if (line->length)
                {
                    return true;
                }
            }
            return false;
        }

        static bool _text_put(list_t<char> *text, string_t value, uint32_t *offset)
        {
            *offset = text->length;
            if (!list_resize(text, text->length + value.length + 1))
            {
                return false;
            }
            if (value.length)
            {
                memcpy(text->data + *offset, value.data, value.length);
            }
            text->data[*offset + value.length] = 0;
            return true;
        }

        static bool _change_put(list_t<_sync_change_span_t> *changes, list_t<char> *text, ref_change_t change, string_t name, string_t old_name, string_t new_name, bool *more, bool *refused)
        {
            if (changes->length >= SYNC_CHANGES_MAXIMUM)
            {
                *more = true;
                return true;
            }
            _sync_change_span_t span = {};
            span.change = change;
            span.name_length = name.length;
            span.old_length = old_name.length;
            span.new_length = new_name.length;
            if (!_text_put(text, name, &span.name) || !_text_put(text, old_name, &span.old_name) || !_text_put(text, new_name, &span.new_name) || !list_push(changes, span))
            {
                *refused = true;
                return false;
            }
            return true;
        }

        static int32_t _name_order(string_t first, string_t second)
        {
            int32_t order = memcmp(first.data, second.data, minimum(first.length, second.length));
            return order ? order : (first.length < second.length ? -1 : first.length > second.length ? 1
                                                                                                     : 0);
        }

        bool _refs_diff(const char *before, uint32_t before_length, const char *after, uint32_t after_length, list_t<_sync_change_span_t> *changes, list_t<char> *text, bool *more, bool *refused)
        {
            *refused = false;
            uint32_t at_before = 0;
            uint32_t at_after = 0;
            string_t line_before = {};
            string_t line_after = {};
            bool has_before = _next_line(before, before_length, &at_before, &line_before);
            bool has_after = _next_line(after, after_length, &at_after, &line_after);
            string_t last_name = {};
            while (has_before || has_after)
            {
                string_t name_before = {};
                string_t object_before = {};
                string_t name_after = {};
                string_t object_after = {};
                if ((has_before && !_ref_line(line_before, &name_before, &object_before)) || (has_after && !_ref_line(line_after, &name_after, &object_after)))
                {
                    return false;
                }
                // for-each-ref sorts by name, byte order: a name out of that order is not its form, and the walk below
                // would mismatch - refused
                int32_t order = !has_before ? 1 : !has_after ? -1
                                                             : _name_order(name_before, name_after);
                string_t name = order <= 0 ? name_before : name_after;
                if (last_name.data && _name_order(last_name, name) > 0)
                {
                    return false;
                }
                if (order < 0)
                {
                    if (!_change_put(changes, text, ref_change_t::removed, name_before, object_before, {}, more, refused))
                    {
                        return false;
                    }
                    last_name = name_before;
                    has_before = _next_line(before, before_length, &at_before, &line_before);
                }
                else if (order > 0)
                {
                    if (!_change_put(changes, text, ref_change_t::added, name_after, {}, object_after, more, refused))
                    {
                        return false;
                    }
                    last_name = name_after;
                    has_after = _next_line(after, after_length, &at_after, &line_after);
                }
                else
                {
                    if ((object_before.length != object_after.length || memcmp(object_before.data, object_after.data, object_before.length) != 0) &&
                        !_change_put(changes, text, ref_change_t::moved, name_after, object_before, object_after, more, refused))
                    {
                        return false;
                    }
                    last_name = name_after;
                    has_before = _next_line(before, before_length, &at_before, &line_before);
                    has_after = _next_line(after, after_length, &at_after, &line_after);
                }
            }
            return true;
        }

        bool _branch_line_parse(string_t line, string_t *ref, string_t *upstream, string_t *remote, string_t *merge, string_t *track)
        {
            string_t fields[5] = {};
            uint32_t field = 0;
            uint32_t begin = 0;
            for (uint32_t at = 0; at <= line.length; at++)
            {
                if (at < line.length && line.data[at] != 0)
                {
                    continue;
                }
                if (field >= PYCO_COUNT_OF(fields))
                {
                    return false;
                }
                fields[field++] = {line.data + begin, at - begin};
                begin = at + 1;
            }
            if (field != PYCO_COUNT_OF(fields) || !_starts(fields[0], "refs/heads/"))
            {
                return false;
            }
            *ref = fields[0];
            *upstream = fields[1];
            *remote = fields[2];
            *merge = fields[3];
            *track = fields[4];
            return true;
        }
    } // namespace git
} // namespace pyco
