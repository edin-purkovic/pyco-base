// walk.cpp - the walk: every entry under a directory, the ignore rules obeyed (pyco_base.h, filesystem).
//
// One directory is the unit of everything here: it is read whole - its names listed, its rule files parsed, each
// entry matched against the rules of the directories it is under - and handed over as one batch. On the calling
// thread a stack of directories still to read gives depth first; with a jobs context each directory is a job, and the
// jobs that cannot be queued wait in the walk's own pending list, which every job that ends drains: a job never reads
// a second directory itself, so none is held longer than one directory's reading.
//
// A directory is a record the walk keeps until it is closed: its paths, its rules, where it was entered from. Its
// children's jobs read it and never write it, so the records are shared without a lock once made.
//
// **At most WALK_DIRECTORIES_IN_FLIGHT directories are read at once**: past 4 readers a walk on this
// machine grows slower, whatever the pool's size - the configuration's comment has the numbers. **A listing gives each
// entry's status where the system can**, in place of a status asked per entry: macOS's getattrlistbulk when details
// are asked (3.4 times faster than readdir and an lstat each, which also recycles a vnode per file once the cache is
// full), Windows' FileIdExtdDirectoryInfo always. Linux has no such listing: readdir and a status per entry.
#include "internal.h"
#include <string.h>

#if !defined(_WIN32)
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif
#if defined(__APPLE__)
#include <CoreFoundation/CoreFoundation.h> // CFStringNormalize: a name the disk hands over decomposed, composed as git's precomposeUnicode does
#include <stddef.h>
#include <sys/attr.h> // getattrlistbulk: a directory's entries with their status
#include <sys/vnode.h>
#endif
#if defined(_WIN32)
#include <windows.h> // GetFileInformationByHandleEx: a directory's entries with their status
#endif

namespace pyco
{
    namespace filesystem
    {
        struct _walk_directory_t
        {
            _walk_state_t *state;
            _walk_directory_t *parent;
            string_t path;            // relative to root, the disk's bytes; "" at the root
            string_t composed;        // the same composed; == path where nothing differs
            uint32_t depth;           // the start directory's is 0
            file_identity_t identity; // follow_links: what a link must not lead back to
            ignore_rules_t *rules;    // the rule files read in it, in rule_files' order
            uint32_t rule_count;
            uint32_t rule_capacity;        // what `rules` was allocated for: given back by it
            uint32_t programs_chain;       // the program rules of every rule file a path in it asks: its own and the chain's above
            uint32_t program_tokens_chain; // ... and their tokens
            bool fresh;                    // a boundary entered fresh: the per-directory rules above it are not asked
            bool is_link;                  // entered through a link
            ignore_match_t ignore;         // what its parent's rules said of it: none or included
            // A `start` naming a file: the one name read in this directory - from its own status, the
            // directory never listed - and decided as any entry; empty for a directory read whole.
            string_t only;
        };

        // One directory's entries, handed over together. Strings are offsets into `strings` until the batch is
        // finished, then pointers.
        struct _walk_batch_t
        {
            _walk_batch_t *next;
            walk_entry_t *entries;
            uint32_t count;
            uint32_t capacity;
            char *strings;
            size_t strings_length;
            size_t strings_capacity;
        };

        struct _walk_state_t
        {
            allocator_t *allocator;
            walk_description_t description; // its strings the state's own copies
            char *root;
            size_t root_length;
            uint32_t extras_programs; // the caller's sources' program rules and tokens: every chain's root
            uint32_t extras_tokens;
            list_t<string_t> rule_names;
            _walk_names_t names; // skip_names, skip_hidden and maximum_depth: what is handed back and entered
            list_t<string_t> boundary_names;
            mutex_t mutex;
            condition_t changed;
            list_t<_walk_directory_t *> pending;     // still to read: a stack
            list_t<_walk_directory_t *> directories; // every one made, given back at close
            _walk_batch_t *first;                    // read and not yet handed over (with jobs)
            _walk_batch_t *last;
            _walk_batch_t *current; // being handed over
            uint32_t current_index;
            uint32_t in_flight;
            uint32_t in_flight_limit;
            uint32_t most_in_flight; // the most read at once: `_walk_most_in_flight`, a case's
            bool cancelled;
            bool threaded; // its mutex and condition made: what close takes down
            // **A refused allocation fails the walk**: the first, met on whichever thread, writes `failure` and
            // then sets `failed` - under the mutex where there is one - and from then `next` answers failed with those words
            // on the caller's thread. The walk's own: error() is the thread's, and a worker's would never reach `next`.
            atomic_int32_t failed;
            char failure[LOG_BUFFER_SIZE];
            bool start_refused; // a start reached through a link to a directory above it: a loop, never read
            // follow_links: the root's identity and every directory's above it up to "/". A link that leads to one of them
            // contains the walk - followed, it walks a superset of the tree and comes back to the root from above - so it is
            // a loop, refused as one; and a walk never reads past its root.
            list_t<file_identity_t> above;
            jobs::wait_group_t group;
            _walk_hook_t hook; // before each directory is listed, on the thread that lists it (`_walk_open_hooked`)
        };

        // ---- names ---------------------------------------------------------------------------

        // False where a name's room was refused: `out` holds those made, for the caller to free.
        static bool _split_names(allocator_t *allocator, const char *names, list_t<string_t> *out)
        {
            list_init(out, allocator);
            if (!names)
            {
                return true;
            }
            const char *at = names;
            while (*at)
            {
                const char *end = strchr(at, ';');
                uint32_t length = end ? (uint32_t)(end - at) : (uint32_t)strlen(at);
                if (length)
                {
                    char *copy = (char *)allocate(allocator, length + 1, 1);
                    if (!copy)
                    {
                        return false;
                    }
                    memcpy(copy, at, length);
                    copy[length] = 0;
                    if (!list_push(out, {copy, length}))
                    {
                        pyco::free(allocator, copy, length + 1);
                        return false;
                    }
                }
                at += length + (end ? 1 : 0);
            }
            return true;
        }

        static void _free_names(allocator_t *allocator, list_t<string_t> *names)
        {
            for (uint32_t index = 0; index < names->length; index++)
            {
                pyco::free(allocator, (void *)names->data[index].data, names->data[index].length + 1);
            }
            list_free(names);
        }

        static bool _named(const list_t<string_t> *names, string_t name)
        {
            for (uint32_t index = 0; index < names->length; index++)
            {
                if (string_equals(names->data[index], name))
                {
                    return true;
                }
            }
            return false;
        }

        // ---- what the walk hands back by names and depth (internal.h) --------------------------------------

        bool _walk_names_open(allocator_t *allocator, const walk_description_t &description, _walk_names_t *names)
        {
            *names = {};
            names->skip_hidden = description.skip_hidden;
            names->maximum_depth = description.maximum_depth;
            return _split_names(allocator, description.skip_names, &names->skip);
        }

        void _walk_names_close(allocator_t *allocator, _walk_names_t *names)
        {
            _free_names(allocator, &names->skip);
            *names = {};
        }

        bool _walk_skips_name(const _walk_names_t *names, string_t name) { return _named(&names->skip, name) || (names->skip_hidden && name.length && name.data[0] == '.'); }

        bool _walk_enters(const _walk_names_t *names, uint32_t depth) { return names->maximum_depth == 0 || depth < names->maximum_depth; }

        bool _walk_reads(const _walk_names_t *names, string_t directory)
        {
            uint32_t depth = 0;
            for (uint32_t start = 0; start < directory.length;)
            {
                uint32_t end = start;
                while (end < directory.length && directory.data[end] != '/')
                {
                    end++;
                }
                depth++;
                if (_walk_skips_name(names, {directory.data + start, end - start}) || !_walk_enters(names, depth))
                {
                    return false;
                }
                start = end + 1;
            }
            return true;
        }

        uint32_t _walk_most_in_flight(const walk_t *walk) { return walk && walk->_state ? walk->_state->most_in_flight : 0; }

        uint32_t _walk_reading(const walk_t *walk)
        {
            _walk_state_t *state = walk ? walk->_state : nullptr;
            if (!state || !state->threaded)
            {
                return 0;
            }
            lock(state->mutex);
            uint32_t reading = state->in_flight;
            unlock(state->mutex);
            return reading;
        }

        bool _walk_start_refused(const walk_t *walk) { return walk->_state && walk->_state->start_refused; }

        bool _walk_directory_readable(const char *path)
        {
#if defined(_WIN32)
            // **Written and not compiled on the machine this is developed on**: the handle `_list_names` lists by.
            wchar_t wide[MAXIMUM_PATH]; // on the stack: a room that cannot be refused, read as unreadable
            if (MultiByteToWideChar(CP_UTF8, 0, path, -1, wide, (int)MAXIMUM_PATH) <= 0)
            {
                return false;
            }
            HANDLE directory = CreateFileW(wide, FILE_LIST_DIRECTORY, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
            if (directory == INVALID_HANDLE_VALUE)
            {
                return false;
            }
            CloseHandle(directory);
            return true;
#else
            int descriptor = ::open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC); // as `_list_bulk` and opendir open one
            if (descriptor < 0)
            {
                return false;
            }
            ::close(descriptor);
            return true;
#endif
        }

        bool _walk_hands_back(const _walk_names_t *names, string_t path)
        {
            string_t name = path_file_name(path);
            string_t directory = path_directory(path);
            return _walk_reads(names, directory) && !_walk_skips_name(names, name);
        }

        // `{}` where its room was refused: every caller asks `.data`.
        static string_t _copy_string(allocator_t *allocator, const char *data, uint32_t length)
        {
            char *copy = (char *)allocate(allocator, length + 1, 1);
            if (!copy)
            {
                return {};
            }
            if (length)
            {
                memcpy(copy, data, length);
            }
            copy[length] = 0;
            return {copy, length};
        }

        // The composed (NFC) form of a name, where a byte of it is past ASCII and composing changes it: what git's
        // precomposeUnicode matches on macOS, where a disk may hand a name over decomposed. False where the name is
        // the same composed, or is not UTF-8 at all - then it is matched as it is.
        static bool _composed_name(string_t name, char *out, uint32_t capacity, uint32_t *length)
        {
#if defined(__APPLE__)
            bool beyond_ascii = false;
            for (uint32_t at = 0; at < name.length; at++)
            {
                beyond_ascii |= (uint8_t)name.data[at] >= 0x80;
            }
            if (!beyond_ascii)
            {
                return false;
            }
            CFStringRef source = CFStringCreateWithBytes(nullptr, (const UInt8 *)name.data, (CFIndex)name.length, kCFStringEncodingUTF8, false);
            if (!source)
            {
                return false;
            }
            CFMutableStringRef composed = CFStringCreateMutableCopy(nullptr, 0, source);
            CFRelease(source);
            if (!composed)
            {
                return false;
            }
            CFStringNormalize(composed, kCFStringNormalizationFormC);
            CFIndex used = 0;
            CFIndex converted = CFStringGetBytes(composed, CFRangeMake(0, CFStringGetLength(composed)), kCFStringEncodingUTF8, 0, false, (UInt8 *)out, (CFIndex)capacity, &used);
            bool whole = converted == CFStringGetLength(composed);
            CFRelease(composed);
            if (!whole || ((uint32_t)used == name.length && memcmp(out, name.data, name.length) == 0))
            {
                return false;
            }
            *length = (uint32_t)used;
            return true;
#else
            PYCO_UNUSED(name);
            PYCO_UNUSED(out);
            PYCO_UNUSED(capacity);
            PYCO_UNUSED(length);
            return false; // the name is the disk's: elsewhere a file system keeps a name as it was written
#endif
        }

        // ---- the disk ------------------------------------------------------------------------

        struct _walk_name_t
        {
            string_t name;
            path_kind_t kind; // as listed; none where the listing does not say
            bool is_link;
            bool has_status; // the listing gave its status - size, time, identity - as lstat would: no status asked of it
            uint64_t size;
            int64_t modified_time;
            file_identity_t identity;
        };

        // A directory's listing: read, unreadable, or a refused room - which is never "unreadable": that reads as
        // a directory whose entries are missing, and the walk would hand it back so.
        enum class _listing_t : uint32_t
        {
            unreadable = 0,
            listed,
            refused,
        };

        // A rule file: read, nothing there to parse, or a refused room - which is never "nothing to parse": the
        // directory's rules would read as none, and what they ignore would be walked.
        enum class _rule_file_t : uint32_t
        {
            absent = 0,
            read,
            refused,
        };

        static int _name_compare(const void *first, const void *second)
        {
            const _walk_name_t *a = (const _walk_name_t *)first;
            const _walk_name_t *b = (const _walk_name_t *)second;
            uint32_t length = a->name.length < b->name.length ? a->name.length : b->name.length;
            int order = memcmp(a->name.data, b->name.data, length);
            return order ? order : (a->name.length < b->name.length ? -1 : (a->name.length > b->name.length ? 1 : 0));
        }

        // A rule file of IGNORE_MAXIMUM_BYTES or more, said once at warn as the parse says a file past its rule bounds:
        // no rules from it - as git, which follows none of them either - and the walk goes on.
        static void _rule_file_too_large(const char *path, uint64_t size)
        {
            log_warn("filesystem::walk(%s): %llu bytes, past IGNORE_MAXIMUM_BYTES (%llu): its rules are not followed, as git follows none of them", path, (unsigned long long)size,
                     (unsigned long long)IGNORE_MAXIMUM_BYTES);
        }

#if !defined(_WIN32)
        static path_kind_t _kind_of_mode(mode_t mode) { return S_ISDIR(mode) ? path_kind_t::directory : (S_ISREG(mode) ? path_kind_t::file : path_kind_t::other); }

#if defined(__APPLE__)
        // getattrlistbulk's record as it is asked below, its attributes in the order of their bits, every one there
        // (FSOPT_PACK_INVAL_ATTRS: one the object has not is zero, and `returned` says which it has).
        struct __attribute__((packed)) _bulk_record_t
        {
            uint32_t length;
            attribute_set_t returned;
            attrreference_t name;
            dev_t device;
            fsobj_type_t kind;
            struct timespec modified;
            uint64_t file_id;
            off_t data_length;
        };

        // A directory's names with their status, as `lstat` gives it, in one call a batch: the kind,
        // the link, the size, the time to the nanosecond, the identity. A directory takes no status from it - the
        // listing has no size for one - so a directory listed is asked as before; a kind getattrlistbulk does not name
        // (VNON, VBAD) neither. The case `filesystem_walk_bulk_status` holds each kind's answer to lstat's.
        static _listing_t _list_bulk(allocator_t *allocator, const char *path, list_t<_walk_name_t> *names, file_identity_t *identity)
        {
            int descriptor = ::open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
            if (descriptor < 0)
            {
                return _listing_t::unreadable;
            }
            struct stat status = {};
            if (::fstat(descriptor, &status) == 0)
            {
                identity->device = (uint64_t)status.st_dev;
                identity->file_low = (uint64_t)status.st_ino;
            }
            struct attrlist attributes = {};
            attributes.bitmapcount = ATTR_BIT_MAP_COUNT;
            attributes.commonattr = ATTR_CMN_RETURNED_ATTRS | ATTR_CMN_NAME | ATTR_CMN_DEVID | ATTR_CMN_OBJTYPE | ATTR_CMN_MODTIME | ATTR_CMN_FILEID;
            attributes.fileattr = ATTR_FILE_DATALENGTH;
            alignas(8) char buffer[16 * 1024];
            for (;;)
            {
                int count = getattrlistbulk(descriptor, &attributes, buffer, sizeof(buffer), FSOPT_PACK_INVAL_ATTRS);
                if (count <= 0)
                {
                    break; // 0: the end; an error midway leaves what was read, as readdir's does
                }
                const char *at = buffer;
                for (int index = 0; index < count; index++)
                {
                    _bulk_record_t record;
                    memcpy(&record, at, sizeof(record));
                    const char *name_bytes = at + offsetof(_bulk_record_t, name) + record.name.attr_dataoffset;
                    uint32_t name_length = record.name.attr_length ? record.name.attr_length - 1 : 0;
                    at += record.length;
                    if ((name_length == 1 && name_bytes[0] == '.') || (name_length == 2 && name_bytes[0] == '.' && name_bytes[1] == '.'))
                    {
                        continue;
                    }
                    _walk_name_t name = {};
                    name.name = _copy_string(allocator, name_bytes, name_length);
                    if (!name.name.data)
                    {
                        ::close(descriptor);
                        return _listing_t::refused; // the names made so far are the caller's to free
                    }
                    switch (record.kind)
                    {
                    case VREG:
                        name.kind = path_kind_t::file;
                        break;
                    case VDIR:
                        name.kind = path_kind_t::directory;
                        break;
                    case VLNK:
                        name.is_link = true;
                        break;
                    case VNON:
                    case VBAD:
                        break;
                    default:
                        name.kind = path_kind_t::other; // a FIFO, a socket, a device
                        break;
                    }
                    name.has_status = record.kind != VDIR && record.kind != VNON && record.kind != VBAD;
                    name.size = (record.returned.fileattr & ATTR_FILE_DATALENGTH) ? (uint64_t)record.data_length : 0;
                    name.modified_time = (int64_t)record.modified.tv_sec * 1000000000 + record.modified.tv_nsec;
                    name.identity.device = (uint64_t)record.device;
                    name.identity.file_low = record.file_id;
                    if (!list_push(names, name))
                    {
                        pyco::free(allocator, (void *)name.name.data, name.name.length + 1);
                        ::close(descriptor);
                        return _listing_t::refused;
                    }
                }
            }
            ::close(descriptor);
            return _listing_t::listed;
        }
#endif

        // Every name in a directory but "." and "..", its kind where the listing says it (d_type), and the
        // directory's identity - with each entry's status as well where `details` asks and the system lists it
        // (macOS). False where it cannot be read.
        static _listing_t _list_names(allocator_t *allocator, const char *path, list_t<_walk_name_t> *names, file_identity_t *identity, bool details)
        {
#if defined(__APPLE__)
            if (details)
            {
                return _list_bulk(allocator, path, names, identity);
            }
#else
            PYCO_UNUSED(details); // read by macOS's, whose listing gives the status
#endif
            DIR *listing = ::opendir(path);
            if (!listing)
            {
                return _listing_t::unreadable;
            }
            struct stat status = {};
            if (::fstat(dirfd(listing), &status) == 0)
            {
                identity->device = (uint64_t)status.st_dev;
                identity->file_low = (uint64_t)status.st_ino;
            }
            for (struct dirent *entry = ::readdir(listing); entry; entry = ::readdir(listing))
            {
                if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0)
                {
                    continue;
                }
                _walk_name_t name = {};
                name.name = _copy_string(allocator, entry->d_name, (uint32_t)strlen(entry->d_name));
                if (!name.name.data)
                {
                    ::closedir(listing);
                    return _listing_t::refused; // the names made so far are the caller's to free
                }
                switch (entry->d_type)
                {
                case DT_DIR:
                    name.kind = path_kind_t::directory;
                    break;
                case DT_REG:
                    name.kind = path_kind_t::file;
                    break;
                case DT_LNK:
                    name.is_link = true;
                    break;
                case DT_UNKNOWN:
                    break;
                default:
                    name.kind = path_kind_t::other;
                    break;
                }
                if (!list_push(names, name))
                {
                    pyco::free(allocator, (void *)name.name.data, name.name.length + 1);
                    ::closedir(listing);
                    return _listing_t::refused;
                }
            }
            ::closedir(listing);
            return _listing_t::listed;
        }

        // What a path is - itself, or what it leads to when `follow` - with its identity, size and time. False where
        // nothing is there (a link to nothing, followed).
        static bool _status(const char *path, bool follow, path_kind_t *kind, bool *is_link, file_identity_t *identity, uint64_t *size, int64_t *modified_time)
        {
            struct stat status = {};
            if ((follow ? ::stat(path, &status) : ::lstat(path, &status)) != 0)
            {
                *kind = path_kind_t::none;
                return false;
            }
            *is_link = S_ISLNK(status.st_mode);
            *kind = *is_link ? path_kind_t::other : _kind_of_mode(status.st_mode);
            identity->device = (uint64_t)status.st_dev;
            identity->file_low = (uint64_t)status.st_ino;
            *size = (uint64_t)status.st_size;
#if defined(__APPLE__)
            *modified_time = (int64_t)status.st_mtimespec.tv_sec * 1000000000 + status.st_mtimespec.tv_nsec;
#else
            *modified_time = (int64_t)status.st_mtim.tv_sec * 1000000000 + status.st_mtim.tv_nsec;
#endif
            return true;
        }

        // A rule file's bytes, never through a link (O_NOFOLLOW, as git reads one), and nothing at all at
        // IGNORE_MAXIMUM_BYTES or more. `absent` where there is nothing to parse. **`*allocated` is what `*bytes` is
        // given back by**: `*size` is what the reads got, short of the room where the file shrank between
        // its status and its reads - an editor saving it - and `limit` (a case's, 0 for none) holds the reads to that
        // many bytes.
        static _rule_file_t _read_rule_file(allocator_t *allocator, const char *path, uint64_t limit, char **bytes, size_t *size, size_t *allocated)
        {
            int descriptor = ::open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
            if (descriptor < 0)
            {
                return _rule_file_t::absent;
            }
            struct stat status = {};
            if (::fstat(descriptor, &status) != 0 || !S_ISREG(status.st_mode))
            {
                ::close(descriptor);
                return _rule_file_t::absent;
            }
            if ((size_t)status.st_size >= IGNORE_MAXIMUM_BYTES)
            {
                ::close(descriptor);
                _rule_file_too_large(path, (uint64_t)status.st_size);
                return _rule_file_t::absent;
            }
            size_t length = (size_t)status.st_size;
            char *data = (char *)allocate(allocator, length + 1, 1);
            if (!data)
            {
                ::close(descriptor);
                return _rule_file_t::refused;
            }
            size_t wanted = limit && limit < length ? (size_t)limit : length;
            size_t done = 0;
            while (done < wanted)
            {
                ssize_t got = ::read(descriptor, data + done, wanted - done);
                if (got <= 0)
                {
                    if (got < 0 && errno == EINTR)
                    {
                        continue;
                    }
                    break;
                }
                done += (size_t)got;
            }
            ::close(descriptor);
            *bytes = data;
            *size = done;
            *allocated = length + 1;
            return _rule_file_t::read;
        }
#else
        // **Written and not compiled on the machine this is developed on**, like every Windows line here. A directory's
        // names with every entry's status in one call a batch: GetFileInformationByHandleEx's
        // FileIdExtdDirectoryInfo (Windows 8 and later) gives each its attributes, its reparse tag, its size, its
        // last-write time and its 128-bit file id - where a name alone and then `info` and `stamp`, two handles opened
        // an entry, gave the same. Its answers are `stamp`'s and `is_symbolic_link`'s: the volume's serial and the file
        // id for the identity, a symbolic link or a junction by its tag (a cloud file's placeholder is a reparse point
        // and no link), the time as SDL converts a FILETIME (100 ns from 1601).
        static _listing_t _list_names(allocator_t *allocator, const char *path, list_t<_walk_name_t> *names, file_identity_t *identity, bool details)
        {
            PYCO_UNUSED(details); // the listing gives every entry's status whether it is asked or not, at no cost more
            // The wide name on the stack: a walk's full path is never past MAXIMUM_PATH bytes, so never past as
            // many wide characters, and a room that cannot be refused is never asked for.
            wchar_t wide[MAXIMUM_PATH];
            int wide_count = MultiByteToWideChar(CP_UTF8, 0, path, -1, wide, (int)MAXIMUM_PATH);
            if (wide_count <= 0)
            {
                return _listing_t::unreadable;
            }
            HANDLE directory = CreateFileW(wide, FILE_LIST_DIRECTORY, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
            if (directory == INVALID_HANDLE_VALUE)
            {
                return _listing_t::unreadable;
            }
            uint64_t volume = 0;
            FILE_ID_INFO own = {};
            if (GetFileInformationByHandleEx(directory, FileIdInfo, &own, sizeof(own)))
            {
                volume = own.VolumeSerialNumber;
                identity->device = volume;
                memcpy(&identity->file_low, own.FileId.Identifier, 8);
                memcpy(&identity->file_high, own.FileId.Identifier + 8, 8);
            }
            constexpr DWORD buffer_size = 64 * 1024;
            uint8_t *buffer = (uint8_t *)allocate(allocator_temporary(), buffer_size, alignof(FILE_ID_EXTD_DIR_INFO));
            if (!buffer)
            {
                CloseHandle(directory);
                return _listing_t::refused;
            }
            bool read = true;
            for (bool first = true;; first = false)
            {
                if (!GetFileInformationByHandleEx(directory, first ? FileIdExtdDirectoryRestartInfo : FileIdExtdDirectoryInfo, buffer, buffer_size))
                {
                    read = GetLastError() == ERROR_NO_MORE_FILES;
                    break;
                }
                for (const uint8_t *at = buffer;;)
                {
                    const FILE_ID_EXTD_DIR_INFO *record = (const FILE_ID_EXTD_DIR_INFO *)at;
                    int wide_length = (int)(record->FileNameLength / sizeof(WCHAR));
                    bool dots = (wide_length == 1 && record->FileName[0] == L'.') || (wide_length == 2 && record->FileName[0] == L'.' && record->FileName[1] == L'.');
                    int length = dots ? 0 : WideCharToMultiByte(CP_UTF8, 0, record->FileName, wide_length, nullptr, 0, nullptr, nullptr);
                    if (length > 0)
                    {
                        char *copy = (char *)allocate(allocator, (size_t)length + 1, 1);
                        if (!copy)
                        {
                            CloseHandle(directory);
                            return _listing_t::refused;
                        }
                        WideCharToMultiByte(CP_UTF8, 0, record->FileName, wide_length, copy, length, nullptr, nullptr);
                        copy[length] = 0;
                        _walk_name_t name = {};
                        name.name = {copy, (uint32_t)length};
                        bool reparse = (record->FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
                        name.is_link = reparse && (record->ReparsePointTag == IO_REPARSE_TAG_SYMLINK || record->ReparsePointTag == IO_REPARSE_TAG_MOUNT_POINT);
                        if (!name.is_link)
                        {
                            name.kind = (record->FileAttributes & FILE_ATTRIBUTE_DIRECTORY) ? path_kind_t::directory : path_kind_t::file;
                        }
                        name.has_status = name.kind != path_kind_t::directory; // a directory is asked as on every system
                        name.size = (uint64_t)record->EndOfFile.QuadPart;
                        name.modified_time = (record->LastWriteTime.QuadPart - 116444736000000000ll) * 100;
                        name.identity.device = volume;
                        memcpy(&name.identity.file_low, record->FileId.Identifier, 8);
                        memcpy(&name.identity.file_high, record->FileId.Identifier + 8, 8);
                        if (!list_push(names, name))
                        {
                            pyco::free(allocator, copy, (size_t)length + 1);
                            CloseHandle(directory);
                            return _listing_t::refused;
                        }
                    }
                    if (record->NextEntryOffset == 0)
                    {
                        break;
                    }
                    at += record->NextEntryOffset;
                }
            }
            CloseHandle(directory);
            return read ? _listing_t::listed : _listing_t::unreadable;
        }

        static bool _status(const char *path, bool follow, path_kind_t *kind, bool *is_link, file_identity_t *identity, uint64_t *size, int64_t *modified_time)
        {
            *is_link = !follow && is_symbolic_link(path);
            if (*is_link)
            {
                *kind = path_kind_t::other;
                return true;
            }
            path_info_t path_info = {};
            file_stamp_t path_stamp = {};
            if (!info(path, &path_info) || path_info.kind == path_kind_t::none)
            {
                *kind = path_kind_t::none;
                return false;
            }
            stamp(path, &path_stamp);
            *kind = path_info.kind;
            *identity = path_stamp.identity;
            *size = path_info.size;
            *modified_time = path_info.modified_time;
            return true;
        }

        // Its room had here, not inside `read`: a refusal of it is told apart from a file that is not there to
        // parse, which `read`'s false would not tell.
        static _rule_file_t _read_rule_file(allocator_t *allocator, const char *path, uint64_t limit, char **bytes, size_t *size, size_t *allocated)
        {
            path_info_t found = {};
            if (is_symbolic_link(path) || !info(path, &found) || found.kind != path_kind_t::file)
            {
                return _rule_file_t::absent;
            }
            if (found.size >= IGNORE_MAXIMUM_BYTES)
            {
                _rule_file_too_large(path, found.size);
                return _rule_file_t::absent;
            }
            char *data = (char *)allocate(allocator, (size_t)found.size + 1, 1);
            if (!data)
            {
                return _rule_file_t::refused;
            }
            file_t file = open(path, file_mode_t::read);
            if (!is_open(file))
            {
                pyco::free(allocator, data, (size_t)found.size + 1);
                return _rule_file_t::absent;
            }
            size_t done = read(file, data, limit && limit < found.size ? (size_t)limit : (size_t)found.size);
            close(file);
            data[done] = 0;
            *bytes = data;
            *size = done;
            *allocated = (size_t)found.size + 1;
            return _rule_file_t::read;
        }
#endif

        // The seam beside the listing it asks (src/internal.h): a case's look at one entry's listed status.
        bool _walk_status_of(const char *directory, string_t name, path_kind_t *kind, bool *is_link, file_identity_t *identity, uint64_t *size, int64_t *modified_time)
        {
            list_t<_walk_name_t> names = {};
            list_init(&names, allocator_temporary());
            file_identity_t own = {};
            if (_list_names(allocator_temporary(), directory, &names, &own, true) != _listing_t::listed)
            {
                return false;
            }
            for (uint32_t index = 0; index < names.length; index++)
            {
                const _walk_name_t *listed = &names.data[index];
                if (listed->has_status && string_equals(listed->name, name))
                {
                    *kind = listed->is_link ? path_kind_t::other : listed->kind;
                    *is_link = listed->is_link;
                    *identity = listed->identity;
                    *size = listed->size;
                    *modified_time = listed->modified_time;
                    return true;
                }
            }
            return false;
        }

        static bool _same_file(const file_identity_t &first, const file_identity_t &second) { return first.device == second.device && first.file_low == second.file_low && first.file_high == second.file_high; }

        // The root's identity and those of the directories above it, up to "/", by the root's canonical path: what a
        // followed link must never lead to (`above`). A few stats a walk that follows links.
        // False where a room was refused: a directory above missing from `above` is a loop the walk would no
        // longer refuse, so the walk is not opened.
        static bool _record_above(_walk_state_t *state)
        {
            bool refused = false;
            char *canonical = _canonical_path(state->allocator, state->root, &refused);
            if (!canonical)
            {
                return !refused;
            }
            bool held = true;
            size_t length = strlen(canonical);
            for (size_t end = length; end > 0;)
            {
                char saved = canonical[end];
                canonical[end] = 0;
                path_kind_t kind = path_kind_t::none;
                bool is_link = false;
                file_identity_t identity = {};
                uint64_t size = 0;
                int64_t modified_time = 0;
                if (_status(end == 1 && canonical[0] == '/' ? "/" : canonical, true, &kind, &is_link, &identity, &size, &modified_time))
                {
                    held = list_push(&state->above, identity) != nullptr;
                }
                canonical[end] = saved;
                if (end == 1 || !held)
                {
                    break;
                }
                while (end > 1 && canonical[end - 1] != '/')
                {
                    end--;
                }
                end = end > 1 ? end - 1 : 1; // the separator off; "/" itself last
            }
            pyco::free(state->allocator, canonical, length + 1);
            return held;
        }

        static bool _contains_walk(const _walk_state_t *state, const file_identity_t &identity)
        {
            for (uint32_t index = 0; index < state->above.length; index++)
            {
                if (_same_file(state->above.data[index], identity))
                {
                    return true;
                }
            }
            return false;
        }

        // The full path of a name under a directory of the walk, into a buffer.
        static bool _full_path(const _walk_state_t *state, string_t directory, string_t name, char *out, size_t capacity)
        {
            int written;
            if (directory.length && name.length)
            {
                written = snprintf(out, capacity, "%s/%.*s/%.*s", state->root, (int)directory.length, directory.data, (int)name.length, name.data);
            }
            else if (directory.length || name.length)
            {
                string_t only = directory.length ? directory : name;
                written = snprintf(out, capacity, "%s/%.*s", state->root, (int)only.length, only.data);
            }
            else
            {
                written = snprintf(out, capacity, "%s", state->root);
            }
            return written > 0 && (size_t)written < capacity;
        }

        // `{}` where its room was refused.
        static string_t _joined(allocator_t *allocator, string_t directory, string_t name)
        {
            if (!directory.length)
            {
                return _copy_string(allocator, name.data, name.length);
            }
            uint32_t length = directory.length + 1 + name.length;
            char *joined = (char *)allocate(allocator, length + 1, 1);
            if (!joined)
            {
                return {};
            }
            memcpy(joined, directory.data, directory.length);
            joined[directory.length] = '/';
            memcpy(joined + directory.length + 1, name.data, name.length);
            joined[length] = 0;
            return {joined, length};
        }

        // ---- batches ---------------------------------------------------------------------------

        // False where the room was refused, the batch's block as it was.
        static bool _batch_string(allocator_t *allocator, _walk_batch_t *batch, string_t text, size_t *offset)
        {
            if (batch->strings_length + text.length + 1 > batch->strings_capacity)
            {
                size_t capacity = batch->strings_capacity ? batch->strings_capacity * 2 : 1024;
                while (capacity < batch->strings_length + text.length + 1)
                {
                    capacity *= 2;
                }
                char *grown = (char *)allocate(allocator, capacity, 1);
                if (!grown)
                {
                    return false;
                }
                if (batch->strings_length)
                {
                    memcpy(grown, batch->strings, batch->strings_length);
                }
                pyco::free(allocator, batch->strings, batch->strings_capacity);
                batch->strings = grown;
                batch->strings_capacity = capacity;
            }
            *offset = batch->strings_length;
            memcpy(batch->strings + *offset, text.data, text.length);
            batch->strings[*offset + text.length] = 0;
            batch->strings_length += text.length + 1;
            return true;
        }

        // An entry, its strings kept as offsets until the batch is finished (its block may still move). False where a
        // room was refused: the entry not in the batch, which a refusal fails whole.
        static bool _batch_push(allocator_t *allocator, _walk_batch_t *batch, walk_entry_t entry, string_t path, string_t composed)
        {
            if (batch->count == batch->capacity)
            {
                // Grown by the one rule: in 64 bits, clamped - `capacity * 2` in 32 bits was 0 past 2^31
                // entries, and the copy below wrote the whole batch into it.
                uint32_t capacity = 0;
                if (!_capacity_grow(batch->capacity, (uint64_t)batch->count + 1, 16, &capacity))
                {
                    return false; // UINT32_MAX entries in one folder: no batch holds one more
                }
                walk_entry_t *grown = (walk_entry_t *)allocate(allocator, sizeof(walk_entry_t) * capacity);
                if (!grown)
                {
                    return false;
                }
                if (batch->count)
                {
                    memcpy(grown, batch->entries, sizeof(walk_entry_t) * batch->count);
                }
                pyco::free(allocator, batch->entries, sizeof(walk_entry_t) * batch->capacity);
                batch->entries = grown;
                batch->capacity = capacity;
            }
            size_t path_offset = 0;
            size_t composed_offset = 0;
            if (!_batch_string(allocator, batch, path, &path_offset) || (composed.length && !_batch_string(allocator, batch, composed, &composed_offset)))
            {
                return false;
            }
            entry.path = {(const char *)(uintptr_t)path_offset, path.length};
            entry.composed = composed.length ? string_t{(const char *)(uintptr_t)composed_offset, composed.length} : string_t{};
            batch->entries[batch->count++] = entry;
            return true;
        }

        static void _batch_finish(_walk_batch_t *batch)
        {
            for (uint32_t index = 0; index < batch->count; index++)
            {
                walk_entry_t *entry = &batch->entries[index];
                entry->path.data = batch->strings + (uintptr_t)entry->path.data;
                if (entry->composed.length)
                {
                    entry->composed.data = batch->strings + (uintptr_t)entry->composed.data;
                }
            }
        }

        static void _batch_free(allocator_t *allocator, _walk_batch_t *batch)
        {
            if (!batch)
            {
                return;
            }
            pyco::free(allocator, batch->entries, sizeof(walk_entry_t) * batch->capacity);
            pyco::free(allocator, batch->strings, batch->strings_capacity);
            pyco::free(allocator, batch, sizeof(_walk_batch_t));
        }

        // ---- one directory -------------------------------------------------------------------------

        // The rules a directory's entries are asked of, highest first: its own rule files - the later named over the
        // earlier - then each directory's above it up to the root or a boundary entered fresh, then the caller's.
        static uint32_t _chain(const _walk_state_t *state, const _walk_directory_t *directory, const ignore_rules_t **chain, uint32_t capacity)
        {
            uint32_t count = 0;
            for (const _walk_directory_t *at = directory; at; at = at->parent)
            {
                for (uint32_t rule_index = at->rule_count; rule_index > 0;)
                {
                    rule_index--;
                    if (count < capacity)
                    {
                        chain[count++] = &at->rules[rule_index];
                    }
                }
                if (at->fresh)
                {
                    break;
                }
            }
            for (uint32_t extra = 0; extra < state->description.extra_count && count < capacity; extra++)
            {
                chain[count++] = state->description.extras[extra];
            }
            return count;
        }

        static ignore_match_t _match_chain(const ignore_rules_t *const *chain, uint32_t count, string_t path, bool is_directory)
        {
            for (uint32_t file = 0; file < count; file++)
            {
                ignore_match_t found = match(chain[file], path, is_directory);
                if (found.verdict != ignore_verdict_t::none || found.refused)
                {
                    return found; // refused: the question unanswered, no file below asked in its place
                }
            }
            return {};
        }

        static bool _is_boundary(const _walk_state_t *state, string_t path)
        {
            char probe[MAXIMUM_PATH];
            for (uint32_t index = 0; index < state->boundary_names.length; index++)
            {
                path_kind_t kind = path_kind_t::none;
                bool is_link = false;
                file_identity_t identity = {};
                uint64_t size = 0;
                int64_t modified_time = 0;
                if (_full_path(state, path, state->boundary_names.data[index], probe, sizeof(probe)) && _status(probe, false, &kind, &is_link, &identity, &size, &modified_time))
                {
                    return true;
                }
            }
            return false;
        }

        // **The caller's sources' program rules and tokens**: the root of every path's chain, under each
        // directory's rule files.
        static void _extras_programs(const ignore_rules_t *const *extras, uint32_t count, uint32_t *programs, uint32_t *tokens)
        {
            uint64_t program_sum = 0;
            uint64_t token_sum = 0;
            for (uint32_t extra = 0; extra < count; extra++)
            {
                program_sum += extras[extra] ? extras[extra]->programs : 0;
                token_sum += extras[extra] ? extras[extra]->program_tokens : 0;
            }
            *programs = program_sum < UINT32_MAX ? (uint32_t)program_sum : UINT32_MAX;
            *tokens = token_sum < UINT32_MAX ? (uint32_t)token_sum : UINT32_MAX;
        }

        // A rule file parsed with the chain's totals above it, and added to them: past the bounds, parse
        // makes it too_large and it adds nothing.
        static bool _parse_in_chain(allocator_t *allocator, const char *bytes, size_t size, string_t directory, string_t source, ignore_options_t options, uint32_t *programs, uint32_t *tokens,
                                    ignore_rules_t *rules)
        {
            options.programs_above = *programs;
            options.program_tokens_above = *tokens;
            if (!parse(allocator, bytes, size, directory, source, rules, options))
            {
                return false;
            }
            *programs += rules->programs; // within IGNORE_MAXIMUM_PROGRAMS: parse took it past none
            *tokens += rules->program_tokens;
            return true;
        }

        // A directory's rule files, in rule_files' order: those its listing holds, or with no listing (an ancestor of
        // `start`) whichever can be opened. Each parsed with the directory's composed path as its own. False where a
        // room was refused - the array, a file's bytes, its name, its parse: a directory whose rules are not
        // all read is not walked under the rest of them. What was read stays the record's, freed with it.
        static bool _read_rule_files(_walk_state_t *state, _walk_directory_t *directory, const list_t<_walk_name_t> *names)
        {
            allocator_t *allocator = state->allocator;
            if (!state->rule_names.length)
            {
                return true;
            }
            directory->rules = (ignore_rules_t *)allocate(allocator, sizeof(ignore_rules_t) * state->rule_names.length);
            if (!directory->rules)
            {
                return false;
            }
            directory->rule_capacity = state->rule_names.length;
            // The chain's totals start where its rules do: the parent's, or the caller's sources' alone at the root and at
            // a boundary entered fresh, as `_chain` asks.
            bool from_parent = directory->parent && !directory->fresh;
            directory->programs_chain = from_parent ? directory->parent->programs_chain : state->extras_programs;
            directory->program_tokens_chain = from_parent ? directory->parent->program_tokens_chain : state->extras_tokens;
            for (uint32_t rule_name = 0; rule_name < state->rule_names.length; rule_name++)
            {
                string_t file_name = state->rule_names.data[rule_name];
                bool present = names == nullptr;
                for (uint32_t index = 0; names && index < names->length && !present; index++)
                {
                    present = string_equals(names->data[index].name, file_name);
                }
                char rule_path[MAXIMUM_PATH];
                char *bytes = nullptr;
                size_t size = 0;
                size_t allocated = 0;
                if (!present || !_full_path(state, directory->path, file_name, rule_path, sizeof(rule_path)))
                {
                    continue;
                }
                _rule_file_t file = _read_rule_file(allocator, rule_path, state->hook.rule_read_limit, &bytes, &size, &allocated);
                if (file == _rule_file_t::refused)
                {
                    return false;
                }
                if (file == _rule_file_t::absent)
                {
                    continue;
                }
                ignore_rules_t *rules = &directory->rules[directory->rule_count];
                *rules = {};
                string_t source = _joined(allocator, directory->composed, file_name);
                // parse's false is a refused room and nothing else (`pyco_base.h`): never a file whose rules are let go
                bool parsed = source.data && _parse_in_chain(allocator, bytes, size, directory->composed, source, state->description.rule_options, &directory->programs_chain,
                                                             &directory->program_tokens_chain, rules);
                if (parsed)
                {
                    directory->rule_count++;
                }
                pyco::free(allocator, (void *)source.data, source.length + 1);
                pyco::free(allocator, bytes, allocated);
                if (!parsed)
                {
                    return false;
                }
            }
            return true;
        }

        // Reads one directory into a batch, and the directories it enters into `children`, by name. A directory
        // that cannot be read gives a batch of itself alone, unreadable.
        static void _status_listed(const _walk_name_t *name, walk_entry_t *entry, file_identity_t *identity)
        {
            entry->size = name->size;
            entry->modified_time = name->modified_time;
            *identity = name->identity;
        }

        // A start's one name as a listing would give it: its own status, as lstat - a link as itself, what it
        // leads to asked by the loop as for any listed link. Nothing where it has gone since the start was asked. False
        // where its room was refused.
        static bool _list_only(const _walk_state_t *state, const _walk_directory_t *directory, list_t<_walk_name_t> *names)
        {
            char full[MAXIMUM_PATH];
            if (!_full_path(state, directory->path, directory->only, full, sizeof(full)))
            {
                return true;
            }
            _walk_name_t name = {};
            name.is_link = is_symbolic_link(full);
            name.kind = path_kind_t::other;
            if (!name.is_link)
            {
                bool is_link = false;
                if (!_status(full, false, &name.kind, &is_link, &name.identity, &name.size, &name.modified_time))
                {
                    return true;
                }
                name.has_status = true;
            }
            name.name = _copy_string(state->allocator, directory->only.data, directory->only.length); // the listing's own, freed with it
            if (!name.name.data || !list_push(names, name))
            {
                pyco::free(state->allocator, (void *)name.name.data, name.name.length + 1);
                return false;
            }
            return true;
        }

        static void _free_directory(allocator_t *allocator, _walk_directory_t *directory);

        static void _names_free(allocator_t *allocator, list_t<_walk_name_t> *names)
        {
            for (uint32_t index = 0; index < names->length; index++)
            {
                pyco::free(allocator, (void *)names->data[index].name.data, names->data[index].name.length + 1);
            }
            list_free(names);
        }

        static void _strings_free(allocator_t *allocator, string_t path, string_t composed)
        {
            if (composed.data && composed.data != path.data)
            {
                pyco::free(allocator, (void *)composed.data, composed.length + 1);
            }
            if (path.data)
            {
                pyco::free(allocator, (void *)path.data, path.length + 1);
            }
        }

        // A directory's reading ended by a refused room: everything it made given back - its names, its batch,
        // the children it made and their strings, its long chain - and null, which fails the walk. Never a part of it
        // handed over: a directory is read whole or not at all.
        static _walk_batch_t *_read_refused(allocator_t *allocator, _walk_batch_t *batch, list_t<_walk_name_t> *names, list_t<_walk_directory_t *> *children, const ignore_rules_t **chain,
                                            const ignore_rules_t *const *chain_inline, uint32_t chain_capacity)
        {
            _batch_free(allocator, batch);
            _names_free(allocator, names);
            for (uint32_t index = 0; index < children->length; index++)
            {
                _free_directory(allocator, children->data[index]);
            }
            list_clear(children);
            if (chain && chain != chain_inline)
            {
                pyco::free(allocator, chain, sizeof(ignore_rules_t *) * chain_capacity);
            }
            return nullptr;
        }

        // Null where a room was refused (`_read_refused`): the caller fails the walk.
        static _walk_batch_t *_read_directory(_walk_state_t *state, _walk_directory_t *directory, list_t<_walk_directory_t *> *children)
        {
            allocator_t *allocator = state->allocator;
            const walk_description_t *description = &state->description;
            _walk_batch_t *batch = (_walk_batch_t *)allocate(allocator, sizeof(_walk_batch_t));
            if (!batch)
            {
                return nullptr;
            }
            *batch = {};
            char full[MAXIMUM_PATH];
            bool readable = _full_path(state, directory->path, {}, full, sizeof(full));
            list_t<_walk_name_t> names = {};
            list_init(&names, allocator);
            if (directory->only.length)
            {
                if (!_list_only(state, directory, &names)) // never listed: a file in a directory of thousands costs its own status
                {
                    return _read_refused(allocator, batch, &names, children, nullptr, nullptr, 0);
                }
            }
            else
            {
                if (readable && state->hook.before_listing)
                {
                    state->hook.before_listing(state->hook.user_data, directory->path, full); // before the listing: nothing made after it goes unheard
                }
                _listing_t listing = readable ? _list_names(allocator, full, &names, &directory->identity, description->with_details) : _listing_t::unreadable;
                if (listing == _listing_t::refused)
                {
                    return _read_refused(allocator, batch, &names, children, nullptr, nullptr, 0);
                }
                readable = listing == _listing_t::listed;
            }

            // The directory itself first, when it is not the start.
            if (directory->depth > 0)
            {
                walk_entry_t self = {};
                self.kind = path_kind_t::directory;
                self.is_link = directory->is_link;
                self.entered = true;
                self.unreadable = !readable;
                self.boundary = directory->fresh; // a boundary entered fresh is one still
                self.ignore = directory->ignore;
                if (description->with_details)
                {
                    path_kind_t kind = path_kind_t::none;
                    bool is_link = false;
                    file_identity_t identity = {};
                    _status(full, true, &kind, &is_link, &identity, &self.size, &self.modified_time);
                }
                // an entered directory is one, a followed link's target included: its own kind, and for a link
                // its status, which is the target's
                if (description->link_targets)
                {
                    self.target_kind = path_kind_t::directory;
                    if (self.is_link && description->with_details)
                    {
                        self.target_size = self.size;
                        self.target_modified_time = self.modified_time;
                    }
                }
                if (!_batch_push(allocator, batch, self, directory->path, directory->composed.data != directory->path.data ? directory->composed : string_t{}))
                {
                    return _read_refused(allocator, batch, &names, children, nullptr, nullptr, 0);
                }
            }
            if (!readable)
            {
                _names_free(allocator, &names);
                _batch_finish(batch);
                return batch;
            }
            if (names.length > 1)
            {
                qsort(names.data, names.length, sizeof(_walk_name_t), _name_compare);
            }

            const ignore_rules_t *chain_inline[64];
            const ignore_rules_t **chain = chain_inline;
            uint32_t chain_capacity = PYCO_COUNT_OF(chain_inline);
            if (!_read_rule_files(state, directory, directory->only.length ? nullptr : &names)) // before anything in it is asked: by name where there is no listing
            {
                return _read_refused(allocator, batch, &names, children, nullptr, nullptr, 0);
            }
            uint32_t needed = state->description.extra_count;
            for (const _walk_directory_t *at = directory; at; at = at->parent)
            {
                needed += at->rule_count;
            }
            if (needed > chain_capacity)
            {
                chain = (const ignore_rules_t **)allocate(allocator, sizeof(ignore_rules_t *) * needed);
                if (!chain)
                {
                    return _read_refused(allocator, batch, &names, children, nullptr, nullptr, 0);
                }
                chain_capacity = needed;
            }
            uint32_t chain_count = _chain(state, directory, chain, chain_capacity);

            for (uint32_t index = 0; index < names.length; index++)
            {
                _walk_name_t *name = &names.data[index];
                if (_walk_skips_name(&state->names, name->name))
                {
                    continue;
                }
                char composed_name[1024];
                uint32_t composed_length = 0;
                bool differs = _composed_name(name->name, composed_name, sizeof(composed_name), &composed_length);
                string_t path = _joined(allocator, directory->path, name->name);
                string_t composed = path.data && (differs || directory->composed.data != directory->path.data) ? _joined(allocator, directory->composed, differs ? string_t{composed_name, composed_length} : name->name) : path;
                if (!path.data || !composed.data)
                {
                    _strings_free(allocator, path, composed);
                    return _read_refused(allocator, batch, &names, children, chain, chain_inline, chain_capacity);
                }
                char entry_path[MAXIMUM_PATH];
                bool reachable = _full_path(state, directory->path, name->name, entry_path, sizeof(entry_path));

                // What it is: the listing's word where it gave one; else, and for a link, and for the details, the
                // disk's - a link as itself unless links are followed, then what it leads to (nothing, for a link to
                // nothing: `none`). A link not followed is `other`, never a directory: git does not enter one.
                walk_entry_t entry = {};
                entry.kind = name->kind;
                entry.is_link = name->is_link;
                file_identity_t identity = {};
                if (reachable && (name->kind == path_kind_t::none || name->is_link || description->with_details))
                {
                    if (!name->is_link && name->kind == path_kind_t::none)
                    {
                        _status(entry_path, false, &entry.kind, &entry.is_link, &identity, &entry.size, &entry.modified_time);
                    }
                    // The listing's status where it gave one (macOS asked for details, Windows always), as `lstat` would:
                    // a link followed alone still asks, for what it leads to is no listing's.
                    if (entry.is_link && description->follow_links)
                    {
                        bool target_is_link = false;
                        _status(entry_path, true, &entry.kind, &target_is_link, &identity, &entry.size, &entry.modified_time);
                    }
                    else if (entry.is_link)
                    {
                        if (name->has_status)
                        {
                            _status_listed(name, &entry, &identity);
                        }
                        else
                        {
                            bool own_is_link = false;
                            _status(entry_path, false, &entry.kind, &own_is_link, &identity, &entry.size, &entry.modified_time);
                        }
                        entry.kind = path_kind_t::other;
                    }
                    else if (description->with_details && name->kind != path_kind_t::none)
                    {
                        if (name->has_status)
                        {
                            _status_listed(name, &entry, &identity);
                        }
                        else
                        {
                            bool own_is_link = false;
                            _status(entry_path, false, &entry.kind, &own_is_link, &identity, &entry.size, &entry.modified_time);
                        }
                    }
                }
                // What it is or leads to, when asked: a link not followed asked once more, of what it leads to,
                // here on the walk's thread - a link to nothing or round a loop answers `none`; a followed link's target
                // and any other entry's are its kind, already known.
                if (description->link_targets)
                {
                    entry.target_kind = entry.kind;
                    if (entry.is_link && !description->follow_links)
                    {
                        entry.target_kind = path_kind_t::none;
                        bool target_is_link = false;
                        file_identity_t target_identity = {};
                        uint64_t target_size = 0;
                        int64_t target_modified_time = 0;
                        if (reachable && _status(entry_path, true, &entry.target_kind, &target_is_link, &target_identity, &target_size, &target_modified_time) && description->with_details)
                        {
                            entry.target_size = target_size;
                            entry.target_modified_time = target_modified_time;
                        }
                    }
                    else if (entry.is_link && description->with_details)
                    {
                        entry.target_size = entry.size; // followed: its status is the target's
                        entry.target_modified_time = entry.modified_time;
                    }
                }
                bool directory_entry = entry.kind == path_kind_t::directory;
                if (description->excludes)
                {
                    // The caller's exclusions first, over every rule file: an excluded entry is never handed back nor entered.
                    ignore_match_t excluded = match(description->excludes, composed, directory_entry);
                    if (excluded.refused)
                    {
                        _strings_free(allocator, path, composed);
                        return _read_refused(allocator, batch, &names, children, chain, chain_inline, chain_capacity);
                    }
                    if (excluded.verdict == ignore_verdict_t::ignored)
                    {
                        _strings_free(allocator, path, composed);
                        continue;
                    }
                }
                entry.ignore = _match_chain(chain, chain_count, composed, directory_entry);
                bool held = !entry.ignore.refused; // a match unanswered: the entry's verdict unknown, the directory not read
                if (held && entry.ignore.verdict == ignore_verdict_t::ignored)
                {
                    if (description->report_ignored)
                    {
                        held = _batch_push(allocator, batch, entry, path, differs || composed.data != path.data ? composed : string_t{});
                    }
                }
                else if (held && directory_entry)
                {
                    bool enter = _walk_enters(&state->names, directory->depth + 1);
                    bool fresh = false;
                    if (enter && _is_boundary(state, path))
                    {
                        entry.boundary = true;
                        enter = description->boundary_fresh;
                        fresh = true;
                    }
                    if (enter && entry.is_link)
                    {
                        // A link back to a directory above it - or to itself - is a loop: handed back, not entered. So is one
                        // to the root or to a directory above the root.
                        for (const _walk_directory_t *at = directory; at; at = at->parent)
                        {
                            if (_same_file(at->identity, identity))
                            {
                                enter = false;
                                break;
                            }
                        }
                        enter = enter && !_contains_walk(state, identity);
                    }
                    if (enter)
                    {
                        _walk_directory_t *child = (_walk_directory_t *)allocate(allocator, sizeof(_walk_directory_t));
                        if (!child)
                        {
                            _strings_free(allocator, path, composed);
                            return _read_refused(allocator, batch, &names, children, chain, chain_inline, chain_capacity);
                        }
                        *child = {};
                        child->state = state;
                        child->parent = directory;
                        child->path = path;
                        child->composed = composed;
                        child->depth = directory->depth + 1;
                        child->fresh = fresh;
                        child->is_link = entry.is_link;
                        child->ignore = entry.ignore;
                        if (!list_push(children, child))
                        {
                            _free_directory(allocator, child); // and the strings it took
                            return _read_refused(allocator, batch, &names, children, chain, chain_inline, chain_capacity);
                        }
                        continue; // its own batch hands it back, and the strings are its
                    }
                    held = _batch_push(allocator, batch, entry, path, differs || composed.data != path.data ? composed : string_t{});
                }
                else if (held)
                {
                    held = _batch_push(allocator, batch, entry, path, differs || composed.data != path.data ? composed : string_t{});
                }
                if (!held)
                {
                    _strings_free(allocator, path, composed);
                    return _read_refused(allocator, batch, &names, children, chain, chain_inline, chain_capacity);
                }
                if (composed.data != path.data)
                {
                    pyco::free(allocator, (void *)composed.data, composed.length + 1);
                }
                pyco::free(allocator, (void *)path.data, path.length + 1);
            }
            if (chain != chain_inline)
            {
                pyco::free(allocator, chain, sizeof(ignore_rules_t *) * chain_capacity);
            }
            _names_free(allocator, &names);
            _batch_finish(batch);
            return batch;
        }

        // ---- the cursor ----------------------------------------------------------------------------

        static void _dispatch(_walk_state_t *state);

        // The walk failed by a refused room: its words kept, then `failed` set - so `next`, which reads the flag
        // without the mutex, finds the words written - and nothing more read. Under the mutex where the walk has one.
        static void _walk_fail(_walk_state_t *state, const char *what)
        {
            if (!atomic_load(&state->failed))
            {
                snprintf(state->failure, sizeof(state->failure), "filesystem::next(walk %s): the room for %s was refused", state->root, what);
                atomic_store(&state->failed, 1);
            }
            state->cancelled = true;
            state->pending.length = 0; // the records stay in `directories`, given back at close
        }

        // A directory's children taken into the walk: their room in both lists had before the first is pushed, so they are
        // all the walk's or none of them is - and none, given back, fails the walk. Under the mutex where there is one.
        static bool _walk_take_children(_walk_state_t *state, list_t<_walk_directory_t *> *children)
        {
            if (!list_reserve_more(&state->directories, children->length) || !list_reserve_more(&state->pending, children->length))
            {
                for (uint32_t index = 0; index < children->length; index++)
                {
                    _free_directory(state->allocator, children->data[index]);
                }
                list_clear(children);
                return false;
            }
            for (uint32_t index = 0; index < children->length; index++)
            {
                list_push(&state->directories, children->data[index]); // into the room reserved above: never refused
            }
            for (uint32_t index = children->length; index > 0;)
            {
                index--;
                list_push(&state->pending, children->data[index]);
            }
            return true;
        }

        // One directory, a job: read, handed over, its children queued, and the pending list drained of what the
        // pool will take now - never a second directory read here.
        static void _walk_job(void *user_data, uint32_t worker_index)
        {
            PYCO_UNUSED(worker_index);
            _walk_directory_t *directory = (_walk_directory_t *)user_data;
            _walk_state_t *state = directory->state;
            lock(state->mutex);
            bool cancelled = state->cancelled;
            unlock(state->mutex);
            _walk_batch_t *batch = nullptr;
            list_t<_walk_directory_t *> children = {};
            list_init(&children, state->allocator);
            if (!cancelled)
            {
                batch = _read_directory(state, directory, &children);
            }
            lock(state->mutex);
            if (!cancelled && (!batch || !_walk_take_children(state, &children)))
            {
                _batch_free(state->allocator, batch); // never handed over: the walk failed with it
                batch = nullptr;
                _walk_fail(state, "a directory's entries");
            }
            if (batch)
            {
                if (state->last)
                {
                    state->last->next = batch;
                }
                else
                {
                    state->first = batch;
                }
                state->last = batch;
            }
            state->in_flight--;
            if (!state->cancelled)
            {
                _dispatch(state);
            }
            broadcast(state->changed);
            unlock(state->mutex);
            list_free(&children);
            if (batch && state->hook.listed)
            {
                state->hook.listed(state->hook.user_data); // `close` waits for this job, so the state is still there
            }
        }

        // Queues pending directories while the pool takes them, a few per worker at most. Under the mutex.
        static void _dispatch(_walk_state_t *state)
        {
            while (state->pending.length && state->in_flight < state->in_flight_limit)
            {
                _walk_directory_t *directory = state->pending.data[state->pending.length - 1];
                if (!jobs::run(state->description.jobs, {_walk_job, directory}, &state->group))
                {
                    return; // the pool is full: the next job to end, or the next `next`, tries again
                }
                state->pending.length--;
                state->in_flight++;
                state->most_in_flight = state->in_flight > state->most_in_flight ? state->in_flight : state->most_in_flight;
            }
        }

        static void _free_directory(allocator_t *allocator, _walk_directory_t *directory)
        {
            for (uint32_t rule_index = 0; rule_index < directory->rule_count; rule_index++)
            {
                free(&directory->rules[rule_index]);
            }
            if (directory->rules)
            {
                pyco::free(allocator, directory->rules, sizeof(ignore_rules_t) * directory->rule_capacity);
            }
            if (directory->composed.data && directory->composed.data != directory->path.data)
            {
                pyco::free(allocator, (void *)directory->composed.data, directory->composed.length + 1);
            }
            if (directory->path.data)
            {
                pyco::free(allocator, (void *)directory->path.data, directory->path.length + 1);
            }
            if (directory->only.data)
            {
                pyco::free(allocator, (void *)directory->only.data, directory->only.length + 1);
            }
            pyco::free(allocator, directory, sizeof(_walk_directory_t));
        }

        // Null where a room was refused: nothing kept.
        static _walk_directory_t *_record(_walk_state_t *state, _walk_directory_t *parent, string_t path)
        {
            _walk_directory_t *made = (_walk_directory_t *)allocate(state->allocator, sizeof(_walk_directory_t));
            if (!made)
            {
                return nullptr;
            }
            *made = {};
            made->state = state;
            made->parent = parent;
            made->path = _copy_string(state->allocator, path.data, path.length);
            made->composed = made->path;
            if (!made->path.data || !list_push(&state->directories, made))
            {
                _free_directory(state->allocator, made);
                return nullptr;
            }
            return made;
        }

        // The directories from the root down to `start`, each above it with its rule files read and its entries
        // never, so the walk starts under all of their rules.
        // Each with its identity, as a directory the walk reads gets its own: a start reached through a link to a
        // directory above it is a loop, which the walk refuses as it refuses one it meets (null then).
        // **And each a boundary or not, as the whole walk would find it**: a start at or under a
        // boundary the walk does not enter is refused too - the whole walk hands the boundary back and reads nothing in
        // it - and one entered fresh drops the rules above it from there, as the whole walk's does.
        // Null with `refused` where a room was refused: the walk is not opened.
        static _walk_directory_t *_start_directory(_walk_state_t *state, string_t start, bool *refused)
        {
            _walk_directory_t *directory = _record(state, nullptr, {start.data, 0});
            uint32_t at = 0;
            while (directory && at < start.length)
            {
                if (!_read_rule_files(state, directory, nullptr))
                {
                    *refused = true;
                    return nullptr;
                }
                uint32_t end = at;
                while (end < start.length && start.data[end] != '/')
                {
                    end++;
                }
                directory = _record(state, directory, {start.data, end});
                if (!directory)
                {
                    break;
                }
                if (_is_boundary(state, {start.data, end}))
                {
                    if (!state->description.boundary_fresh)
                    {
                        return nullptr;
                    }
                    directory->fresh = true;
                }
                if (state->description.excludes)
                {
                    // A start at or under an excluded directory: the whole walk never enters it, so nothing.
                    ignore_match_t excluded = match(state->description.excludes, {start.data, end}, true);
                    if (excluded.refused)
                    {
                        *refused = true;
                        return nullptr;
                    }
                    if (excluded.verdict == ignore_verdict_t::ignored)
                    {
                        return nullptr;
                    }
                }
                at = end + 1;
            }
            if (!directory)
            {
                *refused = true;
                return nullptr;
            }
            for (_walk_directory_t *record = directory; record && start.length; record = record->parent)
            {
                char full[MAXIMUM_PATH];
                path_kind_t kind = path_kind_t::none;
                bool is_link = false;
                uint64_t size = 0;
                int64_t modified_time = 0;
                if (_full_path(state, record->path, {}, full, sizeof(full)))
                {
                    _status(full, true, &kind, &is_link, &record->identity, &size, &modified_time);
                }
            }
            for (const _walk_directory_t *above = directory->parent; above && start.length; above = above->parent)
            {
                if (_same_file(above->identity, directory->identity) && (directory->identity.device | directory->identity.file_low) != 0)
                {
                    return nullptr;
                }
            }
            if (start.length && _contains_walk(state, directory->identity))
            {
                return nullptr;
            }
            return directory;
        }

        bool open(allocator_t *allocator, const walk_description_t &description, walk_t *walk) { return _walk_open_hooked(allocator, description, {}, walk); }

        // An open's false told to a caller that asks as a refused room, never a root that cannot be walked.
        static void _walk_room_refused(bool *room_refused)
        {
            if (room_refused)
            {
                *room_refused = true;
            }
        }

        bool _walk_open_hooked(allocator_t *allocator, const walk_description_t &description, _walk_hook_t hook, walk_t *walk, bool *room_refused)
        {
            close(walk);
            if (!description.root || !description.root[0])
            {
                set_error("filesystem::open(walk): a root is required");
                return false;
            }
            path_info_t root_info = {};
            if (!info(description.root, &root_info) || root_info.kind != path_kind_t::directory)
            {
                set_error("filesystem::open(walk %s): not a directory", description.root);
                return false;
            }
            allocator = allocator ? allocator : allocator_default();
            _walk_state_t *state = (_walk_state_t *)allocate(allocator, sizeof(_walk_state_t));
            if (!state)
            {
                set_error("filesystem::open(walk %s): the room for the walk was refused", description.root);
                _walk_room_refused(room_refused);
                return false;
            }
            *state = {};
            state->allocator = allocator;
            state->hook = hook;
            state->description = description;
            size_t root_length = strlen(description.root);
            while (root_length > 1 && _is_os_separator(description.root[root_length - 1])) // the platform's: `proj\\` is a name on POSIX
            {
                root_length--;
            }
            state->root = (char *)_copy_string(allocator, description.root, (uint32_t)root_length).data;
            state->root_length = root_length;
            state->description.root = state->root;
            _extras_programs(description.extras, description.extra_count, &state->extras_programs, &state->extras_tokens);
            state->description.start = nullptr;
            state->description.rule_files = nullptr;
            state->description.skip_names = nullptr;
            state->description.boundary_names = nullptr;
            list_init(&state->pending, allocator);
            list_init(&state->directories, allocator);
            list_init(&state->above, allocator);
            walk->_state = state; // from here a refused room is given back by `close`, which takes a half-made walk
            bool held = state->root && _split_names(allocator, description.rule_files, &state->rule_names);
            held = held && _walk_names_open(allocator, description, &state->names);
            held = held && _split_names(allocator, description.boundary_names, &state->boundary_names);
            held = held && (!description.follow_links || _record_above(state));
            if (!held)
            {
                close(walk);
                set_error("filesystem::open(walk %s): the room for its names and rules was refused", description.root);
                _walk_room_refused(room_refused);
                return false;
            }
            string_t start = string(description.start);
            while (start.length && start.data[start.length - 1] == '/')
            {
                start.length--;
            }
            // **A start naming what is no directory** - a file, or a link leading to none: its directory is the
            // start, every directory down to it under its rules as for any start, and it is read as a directory of that one
            // name. Followed to decide, so a link to a directory is today's start whatever `follow_links` says; one that
            // is not there is today's too.
            string_t only = {};
            char start_path[MAXIMUM_PATH];
            path_info_t start_info = {};
            if (start.length && _full_path(state, start, {}, start_path, sizeof(start_path)) && info(start_path, &start_info) && start_info.kind != path_kind_t::directory &&
                start_info.kind != path_kind_t::none)
            {
                uint32_t slash = start.length;
                while (slash > 0 && start.data[slash - 1] != '/')
                {
                    slash--;
                }
                only = _copy_string(allocator, start.data + slash, start.length - slash);
                held = only.data != nullptr;
                start.length = slash > 0 ? slash - 1 : 0;
            }
            bool refused = !held;
            _walk_directory_t *first = held ? _start_directory(state, start, &refused) : nullptr;
            if (first)
            {
                first->only = only;
                refused = !list_push(&state->pending, first); // the record stays in `directories`, given back by close
            }
            else if (only.data)
            {
                pyco::free(allocator, (void *)only.data, only.length + 1); // refused: no record to keep it
            }
            if (refused)
            {
                close(walk);
                set_error("filesystem::open(walk %s): the room for the directories to its start was refused", description.root);
                _walk_room_refused(room_refused);
                return false;
            }
            state->start_refused = !first;
            if (jobs::is_valid(description.jobs))
            {
                state->mutex = mutex_create();
                state->changed = condition_create();
                state->threaded = true;
                uint32_t workers_twice = jobs::worker_count(description.jobs) * 2; // a job queued behind each worker's
                state->in_flight_limit = workers_twice < WALK_DIRECTORIES_IN_FLIGHT ? workers_twice : WALK_DIRECTORIES_IN_FLIGHT;
                lock(state->mutex);
                _dispatch(state);
                unlock(state->mutex);
            }
            return true;
        }

        // The next directory, read on the calling thread: depth first, each one's subdirectories by name. Null where a
        // room was refused: the caller fails the walk.
        static _walk_batch_t *_read_next_here(_walk_state_t *state)
        {
            _walk_directory_t *directory = state->pending.data[--state->pending.length];
            list_t<_walk_directory_t *> children = {};
            list_init(&children, state->allocator);
            _walk_batch_t *batch = _read_directory(state, directory, &children);
            if (batch && !_walk_take_children(state, &children))
            {
                _batch_free(state->allocator, batch);
                batch = nullptr;
            }
            list_free(&children);
            return batch;
        }

        // A walk that failed answers so, in its own words, to the caller's thread: every `next` from the first refusal on.
        static walk_state_t _walk_failed(_walk_state_t *state)
        {
            bool threaded = state->threaded;
            if (threaded)
            {
                lock(state->mutex);
            }
            set_error("%s", state->failure);
            if (threaded)
            {
                unlock(state->mutex);
            }
            return walk_state_t::failed;
        }

        walk_state_t next(walk_t *walk, walk_entry_t *entry, bool wait)
        {
            _walk_state_t *state = walk->_state;
            if (!state)
            {
                return walk_state_t::done;
            }
            bool parallel = jobs::is_valid(state->description.jobs);
            for (;;)
            {
                if (atomic_load(&state->failed))
                {
                    return _walk_failed(state); // nothing more handed over, not even the rest of the batch in hand
                }
                if (state->current && state->current_index < state->current->count)
                {
                    *entry = state->current->entries[state->current_index++];
                    return walk_state_t::entry;
                }
                _batch_free(state->allocator, state->current);
                state->current = nullptr;
                state->current_index = 0;
                if (!parallel)
                {
                    if (!state->pending.length)
                    {
                        return walk_state_t::done;
                    }
                    state->current = _read_next_here(state);
                    if (!state->current)
                    {
                        _walk_fail(state, "a directory's entries");
                    }
                    continue;
                }
                lock(state->mutex);
                for (;;)
                {
                    if (atomic_load(&state->failed))
                    {
                        break; // the loop above answers it
                    }
                    if (state->first)
                    {
                        state->current = state->first;
                        state->first = state->first->next;
                        if (!state->first)
                        {
                            state->last = nullptr;
                        }
                        break;
                    }
                    if (!state->pending.length && state->in_flight == 0)
                    {
                        unlock(state->mutex);
                        return walk_state_t::done;
                    }
                    _dispatch(state);
                    if (state->first)
                    {
                        continue;
                    }
                    if (!wait)
                    {
                        unlock(state->mutex);
                        return walk_state_t::pending;
                    }
                    if (state->in_flight == 0)
                    {
                        // The pool would take none of them and nothing of ours is in it to drain the list: the
                        // caller's own thread reads one, which is no job's.
                        unlock(state->mutex);
                        _walk_batch_t *batch = _read_next_here(state);
                        lock(state->mutex);
                        if (!batch)
                        {
                            _walk_fail(state, "a directory's entries");
                        }
                        state->current = batch;
                        break;
                    }
                    pyco::wait(state->changed, state->mutex);
                }
                unlock(state->mutex);
            }
        }

        void close(walk_t *walk)
        {
            _walk_state_t *state = walk->_state;
            if (!state)
            {
                return;
            }
            allocator_t *allocator = state->allocator;
            if (state->threaded)
            {
                lock(state->mutex);
                state->cancelled = true;
                state->pending.length = 0; // the records stay in `directories`, given back below
                unlock(state->mutex);
                jobs::wait(state->description.jobs, &state->group);
                pyco::destroy(state->changed);
                pyco::destroy(state->mutex);
            }
            _batch_free(allocator, state->current);
            for (_walk_batch_t *batch = state->first; batch;)
            {
                _walk_batch_t *following = batch->next;
                _batch_free(allocator, batch);
                batch = following;
            }
            for (uint32_t index = 0; index < state->directories.length; index++)
            {
                _free_directory(allocator, state->directories.data[index]);
            }
            list_free(&state->directories);
            list_free(&state->above);
            list_free(&state->pending);
            _free_names(allocator, &state->rule_names);
            _walk_names_close(allocator, &state->names);
            _free_names(allocator, &state->boundary_names);
            pyco::free(allocator, state->root, state->root_length + 1);
            pyco::free(allocator, state, sizeof(_walk_state_t));
            walk->_state = nullptr;
        }

        // ---- the rules of one path at a time ---------------------------------------------------------

        // A directory the tree has been asked about: its rule files, read once, and whether it is a boundary.
        struct _ignore_tree_directory_t
        {
            string_t path; // relative to the root; the map's key is these characters
            ignore_rules_t *rules;
            uint32_t rule_count;
            uint32_t rule_capacity;  // what `rules` was allocated for: given back by it
            uint32_t programs_chain; // as the walk's record's
            uint32_t program_tokens_chain;
            bool boundary;
        };

        struct _ignore_tree_state_t
        {
            allocator_t *allocator;
            ignore_tree_description_t description; // its strings the state's own copies
            char *root;
            list_t<string_t> rule_names;
            list_t<string_t> boundary_names;
            map_t<string_t, _ignore_tree_directory_t *> directories;
            list_t<const ignore_rules_t *> chain; // one level's, kept between questions
            uint32_t extras_programs;             // as the walk's
            uint32_t extras_tokens;
            uint64_t rule_read_limit; // `_ignore_tree_limit_rule_reads`: a case's, 0 for every other tree
        };

        void _ignore_tree_limit_rule_reads(ignore_tree_t *tree, uint64_t bytes)
        {
            if (tree && tree->_state)
            {
                tree->_state->rule_read_limit = bytes;
            }
        }

        static bool _tree_path(const _ignore_tree_state_t *state, string_t directory, string_t name, char *out, size_t capacity)
        {
            int written = snprintf(out, capacity, "%s%s%.*s%s%.*s", state->root, directory.length ? "/" : "", (int)directory.length, directory.data, name.length ? "/" : "", (int)name.length, name.data);
            return written > 0 && (size_t)written < capacity;
        }

        static void _tree_directory_free(allocator_t *allocator, _ignore_tree_directory_t *directory)
        {
            for (uint32_t rule_index = 0; rule_index < directory->rule_count; rule_index++)
            {
                free(&directory->rules[rule_index]);
            }
            if (directory->rules)
            {
                pyco::free(allocator, directory->rules, sizeof(ignore_rules_t) * directory->rule_capacity);
            }
            pyco::free(allocator, (void *)directory->path.data, directory->path.length + 1);
            pyco::free(allocator, directory, sizeof(_ignore_tree_directory_t));
        }

        // A directory's record, read from disk the first time it is asked for. Null where a room was refused -
        // the record, its path, its rules, a rule file, its parse, its place in the map - with nothing kept: the next
        // question reads it all again, and is never answered from a record holding some of its rules.
        // `parent`: the record of the directory above, null at the root - its chain's totals this one's start, unless this
        // one is a boundary entered fresh.
        static _ignore_tree_directory_t *_tree_directory_make(_ignore_tree_state_t *state, string_t path, const _ignore_tree_directory_t *parent)
        {
            allocator_t *allocator = state->allocator;
            _ignore_tree_directory_t *directory = (_ignore_tree_directory_t *)allocate(allocator, sizeof(_ignore_tree_directory_t));
            if (!directory)
            {
                return nullptr;
            }
            *directory = {};
            directory->path = _copy_string(allocator, path.data, path.length);
            bool held = directory->path.data != nullptr;
            if (held && state->rule_names.length)
            {
                directory->rules = (ignore_rules_t *)allocate(allocator, sizeof(ignore_rules_t) * state->rule_names.length);
                held = directory->rules != nullptr;
                directory->rule_capacity = held ? state->rule_names.length : 0;
            }
            for (uint32_t index = 0; path.length && index < state->boundary_names.length && !directory->boundary; index++)
            {
                char probe[MAXIMUM_PATH];
                path_kind_t kind = path_kind_t::none;
                bool is_link = false;
                file_identity_t identity = {};
                uint64_t size = 0;
                int64_t modified_time = 0;
                directory->boundary = _tree_path(state, path, state->boundary_names.data[index], probe, sizeof(probe)) && _status(probe, false, &kind, &is_link, &identity, &size, &modified_time);
            }
            bool from_parent = parent && !(directory->boundary && state->description.boundary_fresh); // as `_tree_chain` stops
            directory->programs_chain = from_parent ? parent->programs_chain : state->extras_programs;
            directory->program_tokens_chain = from_parent ? parent->program_tokens_chain : state->extras_tokens;
            for (uint32_t rule_name = 0; held && rule_name < state->rule_names.length; rule_name++)
            {
                char rule_path[MAXIMUM_PATH];
                char *bytes = nullptr;
                size_t size = 0;
                size_t allocated = 0;
                string_t file_name = state->rule_names.data[rule_name];
                if (!_tree_path(state, path, file_name, rule_path, sizeof(rule_path)))
                {
                    continue;
                }
                _rule_file_t file = _read_rule_file(allocator, rule_path, state->rule_read_limit, &bytes, &size, &allocated);
                held = file != _rule_file_t::refused;
                if (file != _rule_file_t::read)
                {
                    continue;
                }
                string_t source = _joined(allocator, path, file_name);
                ignore_rules_t *rules = &directory->rules[directory->rule_count];
                *rules = {};
                held = source.data && _parse_in_chain(allocator, bytes, size, path, source, state->description.rule_options, &directory->programs_chain, &directory->program_tokens_chain,
                                                      rules); // false: a refused room alone
                if (held)
                {
                    directory->rule_count++;
                }
                pyco::free(allocator, (void *)source.data, source.length + 1);
                pyco::free(allocator, bytes, allocated);
            }
            if (!held)
            {
                _tree_directory_free(allocator, directory);
                return nullptr;
            }
            if (!map_set(&state->directories, directory->path, directory))
            {
                _tree_directory_free(allocator, directory); // never one used and not kept: it would be read again every time, and leak
                return nullptr;
            }
            return directory;
        }

        // **A directory's record, its ancestors' made first**: each from the top down, so each starts from
        // its parent's chain. The same reads as one at a time, in that order, and the same refusal: null with nothing kept
        // for the record refused - those above it made stay, whole.
        static _ignore_tree_directory_t *_tree_directory(_ignore_tree_state_t *state, string_t path)
        {
            _ignore_tree_directory_t **known = map_get(&state->directories, path);
            if (known)
            {
                return *known;
            }
            // The root's record ("") first, then each prefix ending before a '/' in turn, down to `path` - the keys
            // `_tree_chain` asks, whatever the bytes: a leading '/' makes "/name" (the root's "" before it), a doubled one
            // "a/" between "a" and "a//b", a trailing one "a/" after "a". **Every pass returns or moves `end` on**: the
            // next prefix's scan starts past the '/' that ended this one - from the root's "", past a leading '/' - so
            // `end` grows by one at least, and a path of '/' alone cannot hold it still.
            const _ignore_tree_directory_t *parent = nullptr;
            uint32_t end = 0;
            for (;;)
            {
                string_t prefix = {path.data, end};
                _ignore_tree_directory_t **made = map_get(&state->directories, prefix);
                _ignore_tree_directory_t *record = made ? *made : _tree_directory_make(state, prefix, parent);
                if (!record || end >= path.length)
                {
                    return record;
                }
                parent = record;
                uint32_t next = end || path.data[0] == '/' ? end + 1 : 0; // past this prefix's '/'; from "", past a leading one
                while (next < path.length && path.data[next] != '/')
                {
                    next++;
                }
                end = next; // past `end` always: from end + 1, or from 0 over a first byte that is not a separator
            }
        }

        bool open(allocator_t *allocator, const ignore_tree_description_t &description, ignore_tree_t *tree)
        {
            close(tree);
            path_info_t root_info = {};
            if (!description.root || !info(description.root, &root_info) || root_info.kind != path_kind_t::directory)
            {
                set_error("filesystem::open(ignore tree %s): not a directory", description.root ? description.root : "");
                return false;
            }
            allocator = allocator ? allocator : allocator_default();
            _ignore_tree_state_t *state = (_ignore_tree_state_t *)allocate(allocator, sizeof(_ignore_tree_state_t));
            if (!state)
            {
                set_error("filesystem::open(ignore tree %s): the room for the tree was refused", description.root);
                return false;
            }
            *state = {};
            state->allocator = allocator;
            state->description = description;
            size_t root_length = strlen(description.root);
            while (root_length > 1 && _is_os_separator(description.root[root_length - 1])) // the platform's: `proj\\` is a name on POSIX
            {
                root_length--;
            }
            state->root = (char *)_copy_string(allocator, description.root, (uint32_t)root_length).data;
            state->description.root = state->root;
            _extras_programs(description.extras, description.extra_count, &state->extras_programs, &state->extras_tokens);
            state->description.rule_files = nullptr;
            state->description.boundary_names = nullptr;
            map_init(&state->directories, allocator, 64); // a hint: refused, a zero map that grows on its first set
            list_init(&state->chain, allocator);
            tree->_state = state; // from here a refused room is given back by `close`
            bool held = state->root && _split_names(allocator, description.rule_files, &state->rule_names);
            held = held && _split_names(allocator, description.boundary_names, &state->boundary_names);
            if (!held)
            {
                close(tree);
                set_error("filesystem::open(ignore tree %s): the room for its names was refused", description.root);
                return false;
            }
            return true;
        }

        // The rules an entry of `directory` is asked of, highest first, as the walk's chain has them. False where a room was
        // refused: a record, or the chain's own - never a chain short of a file, which would answer as if it
        // had no rules.
        static bool _tree_chain(_ignore_tree_state_t *state, string_t directory)
        {
            list_clear(&state->chain);
            for (uint32_t length = directory.length;;)
            {
                _ignore_tree_directory_t *record = _tree_directory(state, {directory.data, length});
                if (!record || !list_reserve_more(&state->chain, record->rule_count))
                {
                    return false;
                }
                for (uint32_t rule_index = record->rule_count; rule_index > 0;)
                {
                    rule_index--;
                    list_push(&state->chain, (const ignore_rules_t *)&record->rules[rule_index]); // into the room reserved above
                }
                if ((record->boundary && state->description.boundary_fresh) || length == 0)
                {
                    break;
                }
                while (length > 0 && directory.data[length - 1] != '/')
                {
                    length--;
                }
                length = length ? length - 1 : 0;
            }
            if (!list_reserve_more(&state->chain, state->description.extra_count))
            {
                return false;
            }
            for (uint32_t extra = 0; extra < state->description.extra_count; extra++)
            {
                list_push(&state->chain, state->description.extras[extra]); // into the room reserved above
            }
            return true;
        }

        // A question of the tree that could not be answered: said, and `refused`.
        static ignore_match_t _tree_refused(string_t path)
        {
            set_error("filesystem::match(%.*s): the room for its rules was refused", (int)path.length, path.data);
            ignore_match_t unanswered = {};
            unanswered.refused = true;
            return unanswered;
        }

        ignore_match_t match(ignore_tree_t *tree, string_t path, bool is_directory, bool *beyond_boundary)
        {
            if (beyond_boundary)
            {
                *beyond_boundary = false;
            }
            _ignore_tree_state_t *state = tree->_state;
            if (!state)
            {
                return {};
            }
            // Level by level from the top, as the walk goes: an ignored directory answers for all under it, and a
            // boundary the walk does not enter ends the way down.
            uint32_t start = 0;
            for (;;)
            {
                uint32_t end = start;
                while (end < path.length && path.data[end] != '/')
                {
                    end++;
                }
                bool last = end >= path.length;
                string_t directory = {path.data, start ? start - 1 : 0};
                if (!_tree_chain(state, directory))
                {
                    return _tree_refused(path);
                }
                ignore_match_t found = _match_chain(state->chain.data, state->chain.length, {path.data, end}, last ? is_directory : true);
                if (last || found.verdict == ignore_verdict_t::ignored || found.refused)
                {
                    return found;
                }
                if (!state->description.boundary_fresh)
                {
                    const _ignore_tree_directory_t *below = _tree_directory(state, {path.data, end});
                    if (!below)
                    {
                        return _tree_refused(path);
                    }
                    if (below->boundary && beyond_boundary)
                    {
                        *beyond_boundary = true;
                    }
                }
                start = end + 1;
            }
        }

        // Every record at `directory` or under it, by whole components: a walk from a directory reads every rule file
        // below it again, so what the tree kept of them goes with it.
        void forget(ignore_tree_t *tree, string_t directory)
        {
            _ignore_tree_state_t *state = tree->_state;
            if (!state)
            {
                return;
            }
            // Removed as the map is walked, with no list of them (nothing to refuse): a removal leaves a tombstone
            // and moves no other entry, so every slot after it is still walked; the key is the record's own path, freed
            // only once its slot is let go.
            for (uint32_t slot = 0; map_next(&state->directories, &slot); slot++)
            {
                string_t path = state->directories.keys[slot];
                bool under = directory.length == 0 || (path.length >= directory.length && memcmp(path.data, directory.data, directory.length) == 0 && (path.length == directory.length || path.data[directory.length] == '/'));
                if (under)
                {
                    _ignore_tree_directory_t *gone = state->directories.values[slot];
                    map_remove(&state->directories, gone->path);
                    _tree_directory_free(state->allocator, gone);
                }
            }
        }

        void close(ignore_tree_t *tree)
        {
            _ignore_tree_state_t *state = tree->_state;
            if (!state)
            {
                return;
            }
            allocator_t *allocator = state->allocator;
            for (uint32_t slot = 0; map_next(&state->directories, &slot); slot++)
            {
                _tree_directory_free(allocator, state->directories.values[slot]);
            }
            map_free(&state->directories);
            list_free(&state->chain);
            _free_names(allocator, &state->rule_names);
            _free_names(allocator, &state->boundary_names);
            if (state->root)
            {
                pyco::free(allocator, state->root, strlen(state->root) + 1);
            }
            pyco::free(allocator, state, sizeof(_ignore_tree_state_t));
            tree->_state = nullptr;
        }
    } // namespace filesystem
} // namespace pyco
