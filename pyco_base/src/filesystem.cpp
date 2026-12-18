// filesystem.cpp - whole-file IO, directories, path strings, native dialogs (the watcher is watcher/).

#include "internal.h"
#include <stdarg.h> // va_list: why read_beneath did not read, said in words
#include <stdio.h>
#include <stdlib.h>
#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>  // canonical_path and is_symbolic_link: the two disk questions here that SDL has no call for
#include <winternl.h> // NtCreateFile's types: read_beneath opens each part from the handle above it
#include <shobjidl.h> // IFileOperation: move_to_trash's recycle
#else
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/file.h>   // flock: a save's own files are locked for as long as the save holds them
#include <sys/random.h> // getentropy: a staging name nobody can guess or race
#include <sys/stat.h>   // lstat: SDL's own path info is stat's, which answers about what a link points at
#include <time.h>       // localtime_r: a .trashinfo's DeletionDate (Linux)
#include <unistd.h>
#if defined(__APPLE__)
#include <copyfile.h> // fcopyfile: a file's ACL and extended attributes onto the file that replaces it
#include <sys/attr.h> // fsetattrlist: its creation date
#elif defined(__linux__)
#include <limits.h>        // PATH_MAX: realpath's answer
#include <linux/fs.h>      // RENAME_NOREPLACE: a trashed item never replaces one
#include <linux/openat2.h> // RESOLVE_NO_SYMLINKS: macOS's O_NOFOLLOW_ANY
#include <sys/syscall.h>
#include <sys/xattr.h>
#endif
#endif

namespace pyco
{
    namespace filesystem
    {
#if !defined(_WIN32)
        int _open_no_links(int directory, const char *path, int flags)
        {
#if defined(__APPLE__)
            return ::openat(directory, path, flags | O_NOFOLLOW_ANY | O_CLOEXEC);
#elif defined(__linux__)
            // **Written and not compiled on the machine this is developed on.** Where the kernel has no openat2 (before
            // 5.6) the call answers ENOSYS: refused, never opened through a link.
            struct open_how how = {};
            how.flags = (uint64_t)(flags | O_CLOEXEC);
            how.resolve = RESOLVE_NO_SYMLINKS;
            return (int)::syscall(SYS_openat2, directory, path, &how, sizeof(how));
#else
            return ::openat(directory, path, flags | O_NOFOLLOW | O_CLOEXEC); // the last name alone: no platform this builds on
#endif
        }
#endif

        static_assert((uint32_t)folder_t::home == SDL_FOLDER_HOME && (uint32_t)folder_t::videos == SDL_FOLDER_VIDEOS, "folder_t must mirror SDL_Folder");

        // **What the OS reads as a separator**: '/' everywhere, and '\\' on Windows alone - elsewhere that
        // is a byte of a name like any other. Every path helper here asks it, and a transfer's and the walk's (internal.h).
        bool _is_os_separator(char character)
        {
#if defined(_WIN32)
            return character == '/' || character == '\\';
#else
            return character == '/';
#endif
        }

        // **A trailing separator is not part of a name.** To the OS `link/` is what the link
        // leads to: `lstat`, `unlink` and `rmdir` each follow a name that ends in a separator -
        // which is how `rm -rf link/` empties the directory behind a link - and a path completed
        // by a shell ends in one. So the calls here that are about the name itself
        // (`is_symbolic_link` and `remove`, and `remove_recursive` through the two) take every
        // trailing separator off before they ask or act: here, and nowhere else. A path that is
        // nothing but separators is the root and stays the root; on Windows the separator behind
        // a drive's colon stays as well, `C:` being whatever directory is current on that drive
        // (written and not compiled, like every Windows line here). `path` itself where there is
        // nothing to take off, and else a copy in the temporary arena - null, error() said under
        // `who`'s name, where the arena refused the copy.
        static const char *_without_trailing_separators(const char *path, const char *who)
        {
            if (!path)
            {
                return nullptr;
            }
            size_t length = strlen(path);
            size_t kept = length;
            while (kept > 1 && _is_os_separator(path[kept - 1]))
            {
                kept--;
            }
#if defined(_WIN32)
            if (kept < length && path[kept - 1] == ':')
            {
                kept++;
            }
#endif
            if (kept == length)
            {
                return path;
            }
            char *copy = allocate_array<char>(allocator_temporary(), kept + 1);
            if (!copy)
            {
                set_error("%s(%s): the room for its name without its trailing separators was refused", who, path);
                return nullptr;
            }
            memcpy(copy, path, kept);
            copy[kept] = 0;
            return copy;
        }

#if defined(_WIN32)
        // '\\' made '/', Windows' alone: elsewhere it is a byte of a name.
        static void _normalize_separators(char *text)
        {
            for (char *cursor = text; *cursor; cursor++)
            {
                if (*cursor == '\\')
                {
                    *cursor = '/';
                }
            }
        }
#endif

        // Copy of an SDL-owned string into an allocator, with '/' separators. Frees the SDL string when asked - refused or
        // not. Null where the copy was refused, said by the caller, which knows what the path was for.
        static char *_copy_sdl_path(allocator_t *allocator, const char *sdl_path, bool free_sdl)
        {
            if (!sdl_path)
            {
                return nullptr;
            }
            char *copy = string_duplicate(allocator, sdl_path);
#if defined(_WIN32)
            if (copy)
            {
                _normalize_separators(copy); // Windows' '\\' made '/'; elsewhere the path as SDL gave it
            }
#endif
            if (free_sdl)
            {
                SDL_free((void *)sdl_path);
            }
            return copy;
        }

        static bool _join_into(char *buffer, size_t buffer_size, const char *directory, const char *name)
        {
            size_t directory_length = strlen(directory);
            bool needs_separator = directory_length > 0 && !_is_os_separator(directory[directory_length - 1]);
            int written = snprintf(buffer, buffer_size, "%s%s%s", directory, needs_separator ? "/" : "", name);
            return written > 0 && (size_t)written < buffer_size;
        }

        // ---- stamps: what a file is at one moment ---------------------------
        //
        // Asked of the OS here and not through SDL: SDL's path info has no identity, and fills its
        // creation time from POSIX's st_ctime, which is the change time (SDL_sysfsops.c:389, 394).

#if !defined(_WIN32)
        static int64_t _nanoseconds(const struct timespec &time) { return (int64_t)time.tv_sec * 1000000000 + (int64_t)time.tv_nsec; }

        // One question of the OS for everything a stamp holds, of a descriptor when there is one and
        // else of a path, its links followed - and the kind, from the mode. stat on macOS, which keeps
        // the birth in it; statx on Linux, which is where its birth is (written and not compiled on the
        // machine this is developed on); stat and no birth elsewhere. False with errno set.
        static bool _stat_stamp(int descriptor, const char *path, file_stamp_t *out, mode_t *mode)
        {
            *out = {};
#if defined(__linux__)
            struct statx extended = {};
            int asked = descriptor >= 0 ? ::statx(descriptor, "", AT_EMPTY_PATH, STATX_BASIC_STATS | STATX_BTIME, &extended) : ::statx(AT_FDCWD, path, 0, STATX_BASIC_STATS | STATX_BTIME, &extended);
            if (asked != 0)
            {
                return false;
            }
            out->identity.device = ((uint64_t)extended.stx_dev_major << 32) | extended.stx_dev_minor;
            out->identity.file_low = extended.stx_ino;
            out->size = extended.stx_size;
            out->modified_time = (int64_t)extended.stx_mtime.tv_sec * 1000000000 + extended.stx_mtime.tv_nsec;
            out->changed_time = (int64_t)extended.stx_ctime.tv_sec * 1000000000 + extended.stx_ctime.tv_nsec;
            if (extended.stx_mask & STATX_BTIME)
            {
                out->created_time = (int64_t)extended.stx_btime.tv_sec * 1000000000 + extended.stx_btime.tv_nsec;
            }
            *mode = extended.stx_mode;
#else
            struct stat status = {};
            if ((descriptor >= 0 ? ::fstat(descriptor, &status) : ::stat(path, &status)) != 0)
            {
                return false;
            }
            out->identity.device = (uint64_t)status.st_dev;
            out->identity.file_low = (uint64_t)status.st_ino;
            out->size = (uint64_t)status.st_size;
#if defined(__APPLE__)
            out->modified_time = _nanoseconds(status.st_mtimespec);
            out->changed_time = _nanoseconds(status.st_ctimespec);
            out->created_time = _nanoseconds(status.st_birthtimespec);
#else
            out->modified_time = _nanoseconds(status.st_mtim);
            out->changed_time = _nanoseconds(status.st_ctim);
#endif
            *mode = status.st_mode;
#endif
            return true;
        }

        // The file an SDL stream reads or writes, through the descriptor SDL holds for it.
        static bool _stamp_stream(SDL_IOStream *stream, file_stamp_t *out)
        {
            int descriptor = (int)SDL_GetNumberProperty(SDL_GetIOProperties(stream), SDL_PROP_IOSTREAM_FILE_DESCRIPTOR_NUMBER, -1);
            mode_t mode = 0;
            return descriptor >= 0 && _stat_stamp(descriptor, nullptr, out, &mode);
        }
#else
        // **Written and not compiled on the machine this is developed on**, like every Windows line
        // in the tree. Times are 100-nanosecond intervals since 1601; 0 is none.
        static int64_t _nanoseconds_from_windows(LARGE_INTEGER time) { return time.QuadPart ? (time.QuadPart - 116444736000000000LL) * 100 : 0; }

        static bool _stamp_handle(HANDLE handle, file_stamp_t *out, bool *directory)
        {
            *out = {};
            FILE_BASIC_INFO basic = {};
            FILE_STANDARD_INFO standard = {};
            FILE_ID_INFO identity = {};
            if (!GetFileInformationByHandleEx(handle, FileBasicInfo, &basic, sizeof(basic)) || !GetFileInformationByHandleEx(handle, FileStandardInfo, &standard, sizeof(standard)) ||
                !GetFileInformationByHandleEx(handle, FileIdInfo, &identity, sizeof(identity)))
            {
                return false;
            }
            out->identity.device = identity.VolumeSerialNumber;
            memcpy(&out->identity.file_low, identity.FileId.Identifier, 8);
            memcpy(&out->identity.file_high, identity.FileId.Identifier + 8, 8);
            out->size = (uint64_t)standard.EndOfFile.QuadPart;
            out->modified_time = _nanoseconds_from_windows(basic.LastWriteTime);
            out->changed_time = _nanoseconds_from_windows(basic.ChangeTime);
            out->created_time = _nanoseconds_from_windows(basic.CreationTime);
            *directory = standard.Directory != 0;
            return true;
        }

        // A handle that asks for the attributes alone, on a file or - FILE_FLAG_BACKUP_SEMANTICS - a
        // directory, sharing everything so that it stops nobody. The change time is only to be had
        // from a handle, so `info` opens one too.
        static HANDLE _open_for_stamp(const char *path, bool *missing)
        {
            *missing = false;
            int count = MultiByteToWideChar(CP_UTF8, 0, path, -1, nullptr, 0);
            if (count <= 0)
            {
                return INVALID_HANDLE_VALUE;
            }
            wchar_t *wide = allocate_array<wchar_t>(allocator_temporary(), (size_t)count);
            if (!wide)
            {
                SetLastError(ERROR_NOT_ENOUGH_MEMORY); // the room refused: said by the caller as any error is, never as missing
                return INVALID_HANDLE_VALUE;
            }
            MultiByteToWideChar(CP_UTF8, 0, path, -1, wide, count);
            HANDLE handle = CreateFileW(wide, FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
            DWORD code = GetLastError();
            *missing = handle == INVALID_HANDLE_VALUE && (code == ERROR_FILE_NOT_FOUND || code == ERROR_PATH_NOT_FOUND);
            return handle;
        }

        static bool _stamp_stream(SDL_IOStream *stream, file_stamp_t *out)
        {
            HANDLE handle = (HANDLE)SDL_GetPointerProperty(SDL_GetIOProperties(stream), SDL_PROP_IOSTREAM_WINDOWS_HANDLE_POINTER, nullptr);
            bool directory = false;
            return handle && _stamp_handle(handle, out, &directory);
        }
#endif

        bool stamp(const char *path, file_stamp_t *out)
        {
            *out = {};
#if !defined(_WIN32)
            mode_t mode = 0;
            if (!_stat_stamp(-1, path, out, &mode))
            {
                if (errno != ENOENT && errno != ENOTDIR)
                {
                    set_error("filesystem::stamp(%s): %s", path, strerror(errno));
                }
                return false; // nothing there: a normal answer, as info()'s is
            }
            return true;
#else
            bool missing = false;
            HANDLE handle = _open_for_stamp(path, &missing);
            if (handle == INVALID_HANDLE_VALUE)
            {
                if (!missing)
                {
                    set_error("filesystem::stamp(%s): error %lu", path, (unsigned long)GetLastError());
                }
                return false;
            }
            bool directory = false;
            bool asked = _stamp_handle(handle, out, &directory);
            if (!asked)
            {
                set_error("filesystem::stamp(%s): error %lu", path, (unsigned long)GetLastError());
            }
            CloseHandle(handle);
            return asked;
#endif
        }

        bool stamps_equal(const file_stamp_t &first, const file_stamp_t &second)
        {
            return first.identity.device == second.identity.device && first.identity.file_low == second.identity.file_low && first.identity.file_high == second.identity.file_high &&
                   first.size == second.size && first.modified_time == second.modified_time && first.changed_time == second.changed_time;
        }

        // ---- whole files ---------------------------------------------------------------

        bool read(allocator_t *allocator, const char *path, void **data, size_t *size, uint64_t maximum, file_stamp_t *stamp)
        {
            *data = nullptr;
            *size = 0;
            SDL_IOStream *stream = SDL_IOFromFile(path, "rb");
            if (!stream)
            {
                set_error("filesystem::read(%s): %s", path, SDL_GetError());
                return false;
            }
            if (stamp && !_stamp_stream(stream, stamp))
            {
                set_error("filesystem::read(%s): the file it read could not be stamped", path);
                SDL_CloseIO(stream);
                return false;
            }
            int64_t stream_size = SDL_GetIOSize(stream);
            if (stream_size < 0)
            {
                set_error("filesystem::read(%s): size unknown: %s", path, SDL_GetError());
                SDL_CloseIO(stream);
                return false;
            }
            // Asked of the open stream, so the size refused is the size that would be read - and
            // before anything is allocated: a file the reader cannot hold is not read to be refused.
            if (maximum && (uint64_t)stream_size > maximum)
            {
                set_error("filesystem::read(%s): %lld bytes, past the %llu this reader holds", path, (long long)stream_size, (unsigned long long)maximum);
                SDL_CloseIO(stream);
                return false;
            }
            uint8_t *bytes = (uint8_t *)allocate(allocator, (size_t)stream_size + 1, 1);
            if (!bytes)
            {
                set_error("filesystem::read(%s): the room for %lld bytes was refused", path, (long long)stream_size); // nothing read into a refusal
                SDL_CloseIO(stream);
                return false;
            }
            size_t total = 0;
            while (total < (size_t)stream_size)
            {
                size_t got = SDL_ReadIO(stream, bytes + total, (size_t)stream_size - total);
                if (got == 0)
                {
                    break;
                }
                total += got;
            }
            SDL_CloseIO(stream);
            if (total != (size_t)stream_size)
            {
                set_error("filesystem::read(%s): read %zu of %lld bytes", path, total, (long long)stream_size);
                pyco::free(allocator, bytes, (size_t)stream_size + 1);
                return false;
            }
            bytes[total] = 0;
            *data = bytes;
            *size = total;
            return true;
        }

        char *read_text(allocator_t *allocator, const char *path, size_t *length, uint64_t maximum, file_stamp_t *stamp)
        {
            void *data = nullptr;
            size_t size = 0;
            if (!read(allocator, path, &data, &size, maximum, stamp))
            {
                if (length)
                {
                    *length = 0;
                }
                return nullptr;
            }
            if (length)
            {
                *length = size;
            }
            return (char *)data;
        }

        // ---- read_beneath ------------------------------------------------------------------------
        // What a name `read_beneath` takes may not be: empty, or with an empty part (which an absolute path has first) or
        // a `..` part - split at the platform's separator. On Windows also a part holding `:` (a drive, a stream) or ending
        // in a dot or a space, which Win32 trims from a name and so could make `.. ` a climb. Null where it is a name.
        static const char *_beneath_name_refused(const char *name)
        {
            if (!name || !name[0])
            {
                return "is no name";
            }
            for (const char *part = name;;)
            {
                const char *end = part;
                while (*end && !_is_os_separator(*end))
                {
                    end++;
                }
                size_t length = (size_t)(end - part);
                if (length == 0)
                {
                    return "is not a name inside a folder: an absolute path, or an empty part";
                }
                if (length == 2 && part[0] == '.' && part[1] == '.')
                {
                    return "climbs out of its folder";
                }
#if defined(_WIN32)
                if (memchr(part, ':', length) || part[length - 1] == '.' || part[length - 1] == ' ')
                {
                    return "is not a name inside a folder: a drive or a stream, or a part ending in a dot or a space";
                }
#endif
                if (!*end)
                {
                    return nullptr;
                }
                part = end + 1;
            }
        }

#if defined(_WIN32)
        static bool _read_beneath_windows(allocator_t *allocator, const char *root, const char *name, void **data, size_t *size, uint64_t maximum, uint64_t head, uint64_t *out_file_size,
                                          read_failure_t *out_failure, const char *door);
#endif

        // **Why read_beneath did not read**: the reason told where the caller asked, and said in words - logged - unless
        // the caller asked and it is a fact of the tree, which the caller says in its own. -> false.
        static bool _beneath_not_read(read_failure_t *out_failure, read_failure_t reason, const char *format, ...) PYCO_PRINTF_LIKE(3, 4);
        static bool _beneath_not_read(read_failure_t *out_failure, read_failure_t reason, const char *format, ...)
        {
            bool fact = reason == read_failure_t::missing || reason == read_failure_t::link || reason == read_failure_t::not_regular || reason == read_failure_t::too_large ||
                        reason == read_failure_t::denied;
            if (out_failure)
            {
                *out_failure = reason;
            }
            if (!(out_failure && fact))
            {
                char words[2048];
                va_list arguments;
                va_start(arguments, format);
                vsnprintf(words, sizeof(words), format, arguments);
                va_end(arguments);
                set_error("%s", words);
            }
            return false;
        }

        // **Both doors' one body** (`read_beneath`, `read_beneath_head`): the name's rule, the open through no link and the
        // read are written once, so the head read can never open what the whole read would refuse. `head` 0 is the whole
        // file, refused past `maximum`; any other head reads at most that many bytes and is never refused for its size.
        // `door` names the one asked, in its words.
        static bool _read_beneath(allocator_t *allocator, const char *root, const char *name, void **data, size_t *size, uint64_t maximum, uint64_t head, uint64_t *out_file_size,
                                  read_failure_t *out_failure, const char *door)
        {
            *data = nullptr;
            *size = 0;
            if (out_file_size)
            {
                *out_file_size = 0;
            }
            if (out_failure)
            {
                *out_failure = read_failure_t::none;
            }
            const char *refused = _beneath_name_refused(name);
            if (refused)
            {
                return _beneath_not_read(out_failure, read_failure_t::bad_name, "filesystem::%s(%s, %s): %s", door, root ? root : "", name ? name : "", refused);
            }
#if defined(_WIN32)
            return _read_beneath_windows(allocator, root, name, data, size, maximum, head, out_file_size, out_failure, door);
#else
            // The root as given - the caller's word, a link to it followed - and the name from its own descriptor.
            int folder = ::open(root, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
            if (folder < 0)
            {
                return _beneath_not_read(out_failure, read_failure_t::failed, "filesystem::%s(%s, %s): the folder could not be opened: %s", door, root, name, strerror(errno));
            }
            // O_NONBLOCK: a FIFO with no writer would hold the open for ever; it is opened at once, and refused below.
            int file = _open_no_links(folder, name, O_RDONLY | O_NONBLOCK);
            int opened = errno;
            ::close(folder);
            if (file < 0)
            {
                // A file where a folder is named (ENOTDIR) is a name that cannot be there: missing, as git's stat says.
                read_failure_t reason = opened == ENOENT || opened == ENOTDIR ? read_failure_t::missing
                                        : opened == ELOOP                     ? read_failure_t::link
                                        : opened == EACCES || opened == EPERM ? read_failure_t::denied
                                                                              : read_failure_t::failed;
                return _beneath_not_read(out_failure, reason, "filesystem::%s(%s, %s): %s", door, root, name,
                                         opened == ELOOP    ? "a symbolic link on the way, not followed"
                                         : opened == ENOSYS ? "this system cannot open a file through no link (openat2, Linux 5.6), so it is not read"
                                                            : strerror(opened));
            }
            // **Asked of what was opened**: a link swapped in after a look would be what the look saw, not what is read.
            struct stat facts = {};
            if (::fstat(file, &facts) != 0)
            {
                int asked = errno;
                ::close(file);
                return _beneath_not_read(out_failure, read_failure_t::failed, "filesystem::%s(%s, %s): %s", door, root, name, strerror(asked));
            }
            if (!S_ISREG(facts.st_mode))
            {
                ::close(file);
                return _beneath_not_read(out_failure, read_failure_t::not_regular, "filesystem::%s(%s, %s): is not a regular file", door, root, name);
            }
            if (!head && maximum && (uint64_t)facts.st_size > maximum)
            {
                ::close(file);
                return _beneath_not_read(out_failure, read_failure_t::too_large, "filesystem::%s(%s, %s): %lld bytes, past the %llu this reader holds", door, root, name, (long long)facts.st_size,
                                         (unsigned long long)maximum);
            }
            // A head never asks for more than the file holds: what it allocates is bounded by the file, as the whole read's.
            size_t length = head ? (size_t)minimum((uint64_t)facts.st_size, head) : (size_t)facts.st_size;
            uint8_t *bytes = (uint8_t *)allocate(allocator, length + 1, 1);
            if (!bytes)
            {
                ::close(file);
                return _beneath_not_read(out_failure, read_failure_t::refused_room, "filesystem::%s(%s, %s): the room for %zu bytes was refused", door, root, name, length);
            }
            size_t total = 0;
            while (total < length)
            {
                ssize_t got = ::read(file, bytes + total, length - total);
                if (got < 0 && errno == EINTR)
                {
                    continue;
                }
                if (got <= 0)
                {
                    break;
                }
                total += (size_t)got;
            }
            ::close(file);
            if (total != length)
            {
                pyco::free(allocator, bytes, length + 1);
                return _beneath_not_read(out_failure, read_failure_t::failed, "filesystem::%s(%s, %s): read %zu of %zu bytes", door, root, name, total, length);
            }
            bytes[total] = 0;
            *data = bytes;
            *size = total;
            if (out_file_size)
            {
                *out_file_size = (uint64_t)facts.st_size;
            }
            return true;
#endif
        }

        bool read_beneath(allocator_t *allocator, const char *root, const char *name, void **data, size_t *size, uint64_t maximum, read_failure_t *out_failure)
        {
            return _read_beneath(allocator, root, name, data, size, maximum, 0, nullptr, out_failure, "read_beneath");
        }

        bool read_beneath_head(allocator_t *allocator, const char *root, const char *name, uint64_t head, void **data, size_t *size, uint64_t *out_file_size, read_failure_t *out_failure)
        {
            if (!head)
            {
                *data = nullptr;
                *size = 0;
                if (out_file_size)
                {
                    *out_file_size = 0;
                }
                return _beneath_not_read(out_failure, read_failure_t::failed, "filesystem::read_beneath_head(%s, %s): a head of 0 bytes reads nothing", root ? root : "", name ? name : "");
            }
            return _read_beneath(allocator, root, name, data, size, 0, head, out_file_size, out_failure, "read_beneath_head");
        }

        // A save: what a person's file is written with (file_mode_t::replace). A FIFO or
        // a device is written as it is by the same door, `open` telling the two apart.
        bool write(const char *path, const void *data, size_t size)
        {
            file_t file = open(path, file_mode_t::replace);
            if (!is_open(file))
            {
                return false; // open() set the error
            }
            if (size && write(file, data, size) != size)
            {
                close(file); // write() set the error; closing drops the staging file, and the path is as it was
                return false;
            }
            return commit(file);
        }

        bool write_text(const char *path, const char *text)
        {
            return write(path, text ? text : "", text ? strlen(text) : 0);
        }

        bool append_text(const char *path, const char *text)
        {
            file_t file = open(path, file_mode_t::append);
            if (!is_open(file))
            {
                return false;
            }
            bool written = write_text(file, text);
            close(file);
            return written;
        }

        // ---- saves ------------------------------------------------------------
        // What a `replace` handle holds besides its stream. **A save replaces a file's content and
        // nothing else about it** (the header says what that keeps and what each way costs). Before
        // this, `save_code` renamed a new file over the old - a script lost +x, a link became a
        // plain file, a hard link split, the ACLs and extended attributes went - and
        // `document::save` truncated the file in place, so a full disk left half a theme.
        //
        // Every write goes to the staging file whichever way the commit replaces, so a failure while
        // writing never touches the file. What the file is - its metadata, its links - is read at
        // the commit and not at the open, so a chmod made in between is kept.

        struct _replacement_t
        {
            allocator_t *allocator; // what it and its four names were made from (`_filesystem_allocator`), and are freed to
            char *target;           // the file the path names, every link followed: what is replaced
            char *directory;        // where the staging file and the copy are made: the target's own, or the saves directory
            char *stem;             // what their names are made from: the target's name, or a hash of its path
            char *staging;          // the staging file
            int descriptor;         // the staging file's, under flock for the handle's life; -1 = none
            bool staged;            // the staging file is there to remove: false once it has taken the target's name
            bool in_place;          // decided at the open, or at the commit by a rename refused or metadata that cannot be given
            bool direct;            // not a regular file (a FIFO, a device): written as it is, nothing staged
            bool failed;            // a write to the staging file failed: the commit refuses what it holds
        };
        static bool _replacement_drop(_replacement_t *replacement);

        constexpr uint32_t LINK_HOPS = 32; // links followed through one path by hand (`_link_destination`); more is a loop

#if !defined(_WIN32)
        constexpr uint32_t SAVE_STEM_BYTES = 200;     // a longer name is hashed, so every name a save makes stays inside NAME_MAX
        constexpr uint32_t SAVE_NAME_ATTEMPTS = 16;   // fresh names tried when one is taken
        constexpr uint32_t SAVE_HEX_DIGITS = 8;       // the random part of a name
        constexpr size_t SAVE_COPY_BUFFER = 1u << 16; // what an in-place save copies at a time
        constexpr const char *SAVE_STAGING_SUFFIX = ".pyco~";
        constexpr const char *SAVE_COPY_SUFFIX = ".pyco-old~";

        // A path's directory and name with no disk access: "a/b" -> "a" and "b", "b" -> "." and "b",
        // "/b" -> "/" and "b". False where the directory's room was refused, said by the caller.
        static bool _save_split(allocator_t *allocator, const char *path, char **directory, const char **name)
        {
            const char *slash = strrchr(path, '/');
            *name = slash ? slash + 1 : path;
            *directory = !slash ? string_duplicate(allocator, ".") : slash == path ? string_duplicate(allocator, "/")
                                                                                   : string_format(allocator, "%.*s", (int)(slash - path), path);
            return *directory != nullptr;
        }

        // The file a save of `path` replaces: the path with every link followed, as open(2) follows
        // them, by hand (`_link_destination`, the one loop that does) - so a link to nothing names the
        // file that will be made where its directory is, which realpath cannot answer. The name is the
        // one on the disk where it exists: a save replaces a file's content and nothing else, its name's
        // case included. `exists` and `status` are that file's. `failed` + error() for a loop of links,
        // a refused room and anything that stops the question being asked; a directory that is not
        // there is `failed` too, unless `quiet` (a question, where it is `absent`: only "nothing").
        enum class _target_answer_t : uint32_t
        {
            failed = 0, // said
            absent,     // its directory is not there, asked quietly: nothing said
            found,
        };

        static _target_answer_t _save_target(allocator_t *allocator, const char *path, const char *who, bool quiet, char **target, struct stat *status, bool *exists)
        {
            char *destination = nullptr;
            size_t existing = 0;
            if (!_link_destination(allocator, path, who, &destination, &existing))
            {
                return _target_answer_t::failed;
            }
            const char *last = strrchr(destination, '/');
            size_t directory_length = last == destination ? 1 : (size_t)(last - destination);
            if (existing < directory_length)
            {
                if (quiet)
                {
                    return _target_answer_t::absent;
                }
                set_error("%s(%s): its directory does not exist", who, path);
                return _target_answer_t::failed;
            }
            *target = destination;
            *exists = ::lstat(*target, status) == 0;
            if (!*exists && errno != ENOENT)
            {
                set_error("%s(%s): %s", who, path, strerror(errno));
                return _target_answer_t::failed;
            }
            return _target_answer_t::found;
        }

        // The names a save's files are made under: `.<stem>.<8 hex><suffix>`. The stem is the
        // file's name, or a hash of its whole path where the name is long - and always in the saves
        // directory, where the files of every directory meet. Null where its room was refused,
        // said by the caller.
        static char *_save_stem(allocator_t *allocator, const char *target, bool hashed)
        {
            const char *name = strrchr(target, '/') + 1; // a target is absolute
            if (!hashed && name[0] && strlen(name) <= SAVE_STEM_BYTES)
            {
                return string_duplicate(allocator, name);
            }
            return string_format(allocator, "%016llx", (unsigned long long)hash_fnv1a_64(target, strlen(target)));
        }

        static bool _save_name_matches(const char *name, const char *stem, const char *suffix)
        {
            size_t stem_length = strlen(stem);
            size_t suffix_length = strlen(suffix);
            if (strlen(name) != 1 + stem_length + 1 + SAVE_HEX_DIGITS + suffix_length || name[0] != '.' || memcmp(name + 1, stem, stem_length) != 0 || name[1 + stem_length] != '.')
            {
                return false;
            }
            const char *digits = name + 2 + stem_length;
            for (uint32_t digit = 0; digit < SAVE_HEX_DIGITS; digit++)
            {
                if (!((digits[digit] >= '0' && digits[digit] <= '9') || (digits[digit] >= 'a' && digits[digit] <= 'f')))
                {
                    return false;
                }
            }
            return strcmp(digits + SAVE_HEX_DIGITS, suffix) == 0;
        }

        // Where a save's files go when the file's own directory refuses them:
        // preferences_path("pyco", "saves") - pyco base knows no application, and the family's name
        // owns that folder. Asked without `create`, as interrupted_save asks, it is the same place by
        // SDL's own rule - the per-user root, with no names, which is there already - and nothing is
        // made: a question must not leave a folder in the person's Library. No trailing separator.
        // Null where there is none; with `create` preferences_path says why, and without it a
        // refused room is said here and `refused` set - a question that must not read
        // a refusal as "no copy".
        static char *_saves_directory(allocator_t *allocator, bool create, bool *refused)
        {
            char *directory = nullptr;
            if (create)
            {
                directory = preferences_path(allocator, "pyco", "saves");
            }
            else
            {
                char *root = SDL_GetPrefPath("", "");
                if (!root)
                {
                    return nullptr;
                }
                size_t length = strlen(root);
                while (length > 1 && root[length - 1] == '/')
                {
                    length--;
                }
                directory = string_format(allocator, "%.*s/pyco/saves", (int)length, root);
                SDL_free(root);
                if (!directory)
                {
                    set_error("filesystem: the room for the saves directory's name was refused");
                    *refused = true;
                    return nullptr;
                }
            }
            if (directory)
            {
                size_t length = strlen(directory);
                while (length > 1 && directory[length - 1] == '/')
                {
                    directory[--length] = 0;
                }
            }
            return directory;
        }

        // A file of the save's own, made exclusively under a fresh name and locked before any other
        // process can see it unlocked: O_EXLOCK where there is one, and elsewhere flock straight
        // after, a window of one system call in which another save's sweep could take a staging
        // file that is not yet locked - which fails that save's rename, and touches no file of the
        // person's. `mode` is what it is made with, under the umask: 0600 for anything that holds a
        // file's content before the commit has given it the file's mode - the staging file of a file
        // that exists, and the copy of its old content, always - so a private file's text is never
        // readable by others beside it, not while it is saved and not after a crash left the copy;
        // and 0666 for the staging file of a file still to be made, which is that file's mode as any
        // new file's is (mkstemp's 0600 would make every new file private). -1 with errno on failure:
        // ENOMEM where a name's room was refused, which each caller's strerror says.
        static int _save_create(allocator_t *allocator, const char *directory, const char *stem, const char *suffix, mode_t mode, char **path)
        {
            for (uint32_t attempt = 0; attempt < SAVE_NAME_ATTEMPTS; attempt++)
            {
                uint8_t random[SAVE_HEX_DIGITS / 2];
                if (::getentropy(random, sizeof(random)) != 0)
                {
                    return -1;
                }
                char *candidate = string_format(allocator, "%s/.%s.%02x%02x%02x%02x%s", strcmp(directory, "/") == 0 ? "" : directory, stem, random[0], random[1], random[2], random[3], suffix);
                if (!candidate)
                {
                    errno = ENOMEM;
                    return -1;
                }
#if defined(__APPLE__)
                int descriptor = ::open(candidate, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC | O_EXLOCK, mode);
#else
                int descriptor = ::open(candidate, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, mode);
                if (descriptor >= 0 && ::flock(descriptor, LOCK_EX | LOCK_NB) != 0)
                {
                    int code = errno;
                    ::unlink(candidate);
                    ::close(descriptor);
                    errno = code;
                    return -1;
                }
#endif
                if (descriptor >= 0)
                {
                    *path = candidate;
                    return descriptor;
                }
                if (errno != EEXIST)
                {
                    return -1;
                }
            }
            errno = EEXIST;
            return -1;
        }

        // The files of saves of `stem` in `directory` that nobody holds: a crash's. Each is taken
        // only under a lock got without waiting, so a save running now in another process - which
        // holds its own locked - is never broken. `own` is the caller's, and is skipped. With
        // `remove`, every one found is removed and null is answered; without, the first found is
        // answered, its lock let go - the answer is a name. **A refused room** ends the
        // look: a sweep (`remove`) is housekeeping that a later save does again, so it is only
        // logged and the save goes on; a question sets `failed` and says so, never reading as
        // "nothing left".
        static char *_save_leftovers(allocator_t *allocator, const char *directory, const char *stem, const char *suffix, const char *own, bool remove, bool *failed)
        {
            DIR *listing = ::opendir(directory);
            if (!listing)
            {
                return nullptr;
            }
            char *found = nullptr;
            for (struct dirent *entry = ::readdir(listing); entry && !found; entry = ::readdir(listing))
            {
                if (!_save_name_matches(entry->d_name, stem, suffix))
                {
                    continue;
                }
                char *full = string_format(allocator_temporary(), "%s/%s", strcmp(directory, "/") == 0 ? "" : directory, entry->d_name);
                if (!full && remove)
                {
                    log_warn("filesystem: the sweep of %s's leftover saves stopped: the room for a name was refused", directory);
                    break;
                }
                if (!full)
                {
                    set_error("filesystem: the room for the name of a save left in %s was refused", directory);
                    *failed = true;
                    break;
                }
                if (own && strcmp(full, own) == 0)
                {
                    continue;
                }
                int descriptor = ::open(full, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
                if (descriptor < 0)
                {
                    continue;
                }
                if (::flock(descriptor, LOCK_EX | LOCK_NB) == 0)
                {
                    if (!remove)
                    {
                        found = string_duplicate(allocator, full);
                        if (!found)
                        {
                            set_error("filesystem: the room for the name of the save left as %s was refused", full);
                            *failed = true;
                            ::close(descriptor);
                            break;
                        }
                    }
                    else if (::unlink(full) != 0 && failed)
                    {
                        set_error("filesystem: could not remove %s: %s", full, strerror(errno));
                        *failed = true;
                    }
                }
                ::close(descriptor); // and its lock with it
            }
            ::closedir(listing);
            return found;
        }

        // "Saved" means on the disk. On macOS fsync reaches only the drive's cache, which is why it
        // cost 0.15 ms a save where F_FULLFSYNC cost 9 (measured); a volume with no full
        // sync - a network one - answers ENOTSUP, and fsync is what it has.
        static bool _save_sync(int descriptor)
        {
#if defined(__APPLE__)
            if (::fcntl(descriptor, F_FULLFSYNC) == 0)
            {
                return true;
            }
            if (errno != ENOTSUP && errno != EINVAL)
            {
                return false;
            }
#endif
            int result = 0;
            do
            {
                result = ::fsync(descriptor);
            } while (result != 0 && errno == EINTR);
            return result == 0;
        }

        // A name made or replaced in a directory is the directory's to keep: synced, or a crash can
        // forget the rename that a save said it made.
        static bool _save_sync_directory(const char *directory)
        {
            int descriptor = ::open(directory, O_RDONLY | O_CLOEXEC | O_DIRECTORY);
            if (descriptor < 0)
            {
                return false;
            }
            bool synced = _save_sync(descriptor);
            int code = errno;
            ::close(descriptor);
            errno = code;
            return synced;
        }

        // Every byte of `from` over `to`, both from their start, and `to` cut to that length, through
        // `buffer` (SAVE_COPY_BUFFER bytes: the save's own, had before anything was made). False with errno.
        static bool _save_copy_content(int from, int to, uint8_t *buffer)
        {
            off_t offset = 0;
            for (;;)
            {
                ssize_t got = ::pread(from, buffer, SAVE_COPY_BUFFER, offset);
                if (got < 0 && errno == EINTR)
                {
                    continue;
                }
                if (got < 0)
                {
                    return false;
                }
                if (got == 0)
                {
                    break;
                }
                ssize_t put_total = 0;
                while (put_total < got)
                {
                    ssize_t put = ::pwrite(to, buffer + put_total, (size_t)(got - put_total), offset + put_total);
                    if (put < 0 && errno == EINTR)
                    {
                        continue;
                    }
                    if (put < 0)
                    {
                        return false;
                    }
                    put_total += put;
                }
                offset += got;
            }
            return ::ftruncate(to, offset) == 0;
        }

        // Would a rename split this file from its other names? That alone is known before the
        // staging file has its metadata. An owner or a group this process cannot give is found by
        // giving it (`_save_give_metadata`'s EPERM), not foretold: a new file here takes its
        // directory's group, as the staging file does - a file in /private/tmp is `wheel`'s, which
        // a person is not in, and a rename keeps it all the same.
        static bool _save_has_other_names(const struct stat &status) { return status.st_nlink > 1; }

        // The file's metadata onto the staging file, which is everything a rename would lose but the
        // inode: the ACL and every extended attribute (Finder's tags, the quarantine, a resource
        // fork), the owner and group, the mode, the flags a person sets, and the creation date.
        // **Not COPYFILE_METADATA**: its COPYFILE_STAT carries the old modification time too, and a
        // save make, git and every watcher cannot see is not a save. The owner and group go before
        // the mode, which a chown may clear the set-id bits of. `cannot_give` = an owner or a group
        // this process turned out not to be able to give: the commit goes in place.
        static bool _save_give_metadata(int from, int to, const struct stat &status, bool *cannot_give)
        {
#if defined(__APPLE__)
            if (::fcopyfile(from, to, nullptr, COPYFILE_ACL | COPYFILE_XATTR) != 0)
            {
                return false;
            }
#elif defined(__linux__)
            // **Written and not compiled on the machine this is developed on.** The extended
            // attributes, which carry the ACL here (system.posix_acl_access). security.* is the
            // kernel's to refuse an unprivileged process - an SELinux label the directory's default
            // then gives - and that refusal alone is let pass.
            ssize_t list_size = ::flistxattr(from, nullptr, 0);
            if (list_size < 0)
            {
                return errno == ENOTSUP;
            }
            char *names = (char *)allocate(allocator_temporary(), (size_t)list_size + 1, 1);
            if (!names)
            {
                errno = ENOMEM; // the room refused: said by the caller's strerror
                return false;
            }
            list_size = ::flistxattr(from, names, (size_t)list_size);
            for (ssize_t at = 0; list_size > 0 && at < list_size; at += (ssize_t)strlen(names + at) + 1)
            {
                const char *name = names + at;
                ssize_t value_size = ::fgetxattr(from, name, nullptr, 0);
                if (value_size < 0)
                {
                    return false;
                }
                void *value = allocate(allocator_temporary(), (size_t)value_size + 1, 1);
                if (!value)
                {
                    errno = ENOMEM;
                    return false;
                }
                value_size = ::fgetxattr(from, name, value, (size_t)value_size);
                if (value_size < 0 || (::fsetxattr(to, name, value, (size_t)value_size, 0) != 0 && !(errno == EPERM && strncmp(name, "security.", 9) == 0)))
                {
                    return false;
                }
            }
#endif
            struct stat staging_status;
            if (::fstat(to, &staging_status) != 0)
            {
                return false;
            }
            if ((staging_status.st_uid != status.st_uid || staging_status.st_gid != status.st_gid) && ::fchown(to, status.st_uid, status.st_gid) != 0)
            {
                *cannot_give = errno == EPERM;
                return false;
            }
            if (::fchmod(to, status.st_mode & 07777) != 0)
            {
                return false;
            }
#if defined(__APPLE__)
            uint32_t flags = status.st_flags & (UF_NODUMP | UF_OPAQUE | UF_HIDDEN); // a person's own: never the lock (refused at the open), never what the file system keeps
            if (flags && ::fchflags(to, flags) != 0)
            {
                return false;
            }
            struct attrlist attributes = {};
            attributes.bitmapcount = ATTR_BIT_MAP_COUNT;
            attributes.commonattr = ATTR_CMN_CRTIME;
            struct timespec created = status.st_birthtimespec;
            if (::fsetattrlist(to, &attributes, &created, sizeof(created), 0) != 0)
            {
                return false;
            }
#endif
            return true;
        }

        static bool _save_by_rename(_replacement_t *replacement, const char *who, const char *path, bool *go_in_place, const commit_check_t *check)
        {
            struct stat status;
            if (::lstat(replacement->target, &status) == 0 && S_ISREG(status.st_mode)) // as the file is now: a chmod made since the open is kept
            {
                if (_save_has_other_names(status))
                {
                    *go_in_place = true; // a second name made since the open
                    return false;
                }
                int source = ::open(replacement->target, O_RDONLY | O_CLOEXEC);
                bool cannot_give = false;
                bool given = source >= 0 && _save_give_metadata(source, replacement->descriptor, status, &cannot_give);
                int code = errno;
                if (source >= 0)
                {
                    ::close(source);
                }
                if (!given)
                {
                    if (cannot_give)
                    {
                        *go_in_place = true;
                        return false;
                    }
                    set_error("%s(%s): could not keep what the file is: %s", who, path, strerror(code));
                    return false;
                }
            }
            if (!_save_sync(replacement->descriptor))
            {
                set_error("%s(%s): could not write it to the disk: %s", who, path, strerror(errno));
                return false;
            }
            if (check && !check->unchanged(check->user_data, replacement->target))
            {
                return false; // the caller's refusal, in error(): nothing was renamed
            }
            if (::rename(replacement->staging, replacement->target) != 0)
            {
                if (errno == EBUSY)
                {
                    *go_in_place = true; // a mount point, or a file bound over another: only its content can change
                    return false;
                }
                set_error("%s(%s): could not replace it: %s", who, path, strerror(errno));
                return false;
            }
            replacement->staged = false;
            if (!_save_sync_directory(replacement->directory))
            {
                // The content is under the name; whether the name survives a power cut is the
                // directory's. Not a failure the caller can act on, and the file is saved.
                log_warn("%s(%s): saved, but its directory could not be synced: %s", who, path, strerror(errno));
            }
            return true;
        }

        // The old content copied aside and synced - the copy's name with it - the file overwritten
        // and synced, and the copy removed. A failure writes the copy back; a crash leaves it,
        // where interrupted_save finds it. No copy, no save.
        static bool _save_in_place(_replacement_t *replacement, const char *who, const char *path, file_stamp_t *stamp, const commit_check_t *check)
        {
            if (check && !check->unchanged(check->user_data, replacement->target))
            {
                return false; // the caller's refusal, in error(): nothing was overwritten
            }
            // The one buffer every copy below goes through, had before anything is made:
            // refused, no copy was made aside and the file is untouched - never a write-back of
            // content that never changed because its own buffer was refused half way.
            uint8_t *buffer = (uint8_t *)allocate(allocator_temporary(), SAVE_COPY_BUFFER, 1);
            if (!buffer)
            {
                set_error("%s(%s): the room to copy its old content aside was refused, so nothing was written", who, path);
                return false;
            }
            int target = ::open(replacement->target, O_RDWR | O_CLOEXEC);
            if (target < 0)
            {
                set_error("%s(%s): %s", who, path, strerror(errno));
                return false;
            }
            char *copy_path = nullptr;
            int copy = _save_create(allocator_temporary(), replacement->directory, replacement->stem, SAVE_COPY_SUFFIX, 0600, &copy_path);
            if (copy < 0)
            {
                set_error("%s(%s): the old content could not be kept aside (%s), so nothing was written", who, path, strerror(errno));
                ::close(target);
                return false;
            }
            if (!_save_copy_content(target, copy, buffer) || !_save_sync(copy) || !_save_sync_directory(replacement->directory))
            {
                set_error("%s(%s): the old content could not be kept aside (%s), so nothing was written", who, path, strerror(errno));
                ::unlink(copy_path);
                ::close(copy);
                ::close(target);
                return false;
            }
            bool saved = _save_copy_content(replacement->descriptor, target, buffer) && _save_sync(target);
            if (saved)
            {
                ::unlink(copy_path);
                mode_t mode = 0;
                if (stamp && !_stat_stamp(target, nullptr, stamp, &mode))
                {
                    *stamp = {}; // saved all the same: a stamp of nothing differs from every file, so the next check asks the content
                }
            }
            else
            {
                int code = errno;
                if (_save_copy_content(copy, target, buffer) && _save_sync(target))
                {
                    ::unlink(copy_path);
                    set_error("%s(%s): %s; the file is as it was", who, path, strerror(code));
                }
                else
                {
                    set_error("%s(%s): %s, and the old content could not be written back: it is in %s", who, path, strerror(code), copy_path);
                }
            }
            ::close(copy); // and its lock: a copy left behind is a crash's to find from here
            ::close(target);
            return saved;
        }

        // The staging stream: SDL's interface over the descriptor the replacement holds, so the
        // writers that stream into a file_t (save_code's chunks, document's sink, SDL_SavePNG_IO)
        // stream into a save unchanged. The descriptor is the replacement's, not the stream's: it
        // outlives the stream, until the save is made or dropped.
        static Sint64 SDLCALL _staging_size(void *user_data)
        {
            struct stat status;
            return ::fstat(((_replacement_t *)user_data)->descriptor, &status) == 0 ? (Sint64)status.st_size : -1;
        }

        static Sint64 SDLCALL _staging_seek(void *user_data, Sint64 offset, SDL_IOWhence whence)
        {
            int origin = whence == SDL_IO_SEEK_CUR ? SEEK_CUR : whence == SDL_IO_SEEK_END ? SEEK_END
                                                                                          : SEEK_SET;
            off_t at = ::lseek(((_replacement_t *)user_data)->descriptor, (off_t)offset, origin);
            if (at < 0)
            {
                SDL_SetError("%s", strerror(errno));
                return -1;
            }
            return (Sint64)at;
        }

        static size_t SDLCALL _staging_read(void *user_data, void *data, size_t size, SDL_IOStatus *status)
        {
            PYCO_UNUSED(user_data);
            PYCO_UNUSED(data);
            PYCO_UNUSED(size);
            *status = SDL_IO_STATUS_WRITEONLY;
            SDL_SetError("a file opened to replace is written, not read");
            return 0;
        }

        static size_t SDLCALL _staging_write(void *user_data, const void *data, size_t size, SDL_IOStatus *status)
        {
            _replacement_t *replacement = (_replacement_t *)user_data;
            size_t written = 0;
            while (written < size)
            {
                ssize_t put = ::write(replacement->descriptor, (const uint8_t *)data + written, size - written);
                if (put < 0 && errno == EINTR)
                {
                    continue;
                }
                if (put < 0)
                {
                    replacement->failed = true;
                    *status = SDL_IO_STATUS_ERROR;
                    SDL_SetError("%s", strerror(errno));
                    break;
                }
                written += (size_t)put;
            }
            return written;
        }

        static bool SDLCALL _staging_flush(void *user_data, SDL_IOStatus *status)
        {
            if (!_save_sync(((_replacement_t *)user_data)->descriptor))
            {
                *status = SDL_IO_STATUS_ERROR;
                return SDL_SetError("%s", strerror(errno));
            }
            return true;
        }

        static bool SDLCALL _staging_close(void *user_data)
        {
            PYCO_UNUSED(user_data);
            return true;
        }

        // The names a replacement keeps, held in its own allocator: the old pair given back first. False
        // where the room was refused - said by the caller - with the pair it held kept.
        static bool _replacement_hold(_replacement_t *replacement, const char *directory, const char *stem)
        {
            char *held_directory = string_duplicate(replacement->allocator, directory);
            char *held_stem = string_duplicate(replacement->allocator, stem);
            if (!held_directory || !held_stem)
            {
                pyco::free(replacement->allocator, held_directory, strlen(directory) + 1);
                pyco::free(replacement->allocator, held_stem, strlen(stem) + 1);
                return false;
            }
            if (replacement->directory)
            {
                pyco::free(replacement->allocator, replacement->directory, strlen(replacement->directory) + 1);
            }
            if (replacement->stem)
            {
                pyco::free(replacement->allocator, replacement->stem, strlen(replacement->stem) + 1);
            }
            replacement->directory = held_directory;
            replacement->stem = held_stem;
            return true;
        }

        // The save `path` names, begun: the target found, what can never succeed refused, and the
        // staging file made. Null + error() on failure, with nothing left behind. **Every name the
        // replacement keeps is held before the file it names is made**: a refused room
        // leaves no staging file behind, and the one name only known once its file is made - the
        // staging file's own - takes that file away again when its room is refused.
        static _replacement_t *_replacement_open(const char *path, SDL_IOStream **stream)
        {
            const char *who = "filesystem::open";
            allocator_t *scratch = allocator_temporary();
            char *target = nullptr;
            struct stat status = {};
            bool exists = false;
            if (_save_target(scratch, path, who, false, &target, &status, &exists) != _target_answer_t::found)
            {
                return nullptr;
            }
            allocator_t *lasting = _filesystem_allocator();
            _replacement_t *replacement = allocate_struct<_replacement_t>(lasting);
            if (!replacement)
            {
                set_error("%s(%s): the room for the save was refused", who, path);
                return nullptr;
            }
            replacement->allocator = lasting;
            replacement->descriptor = -1;
            replacement->target = string_duplicate(lasting, target);
            if (!replacement->target)
            {
                set_error("%s(%s): the room for the name of the file it saves was refused", who, path);
                _replacement_drop(replacement);
                return nullptr;
            }
            if (exists)
            {
                if (S_ISDIR(status.st_mode))
                {
                    set_error("%s(%s): it is a directory", who, path);
                    _replacement_drop(replacement);
                    return nullptr;
                }
                if (!S_ISREG(status.st_mode))
                {
                    // A FIFO, a device, a socket: nothing to keep and nothing to replace. Written as
                    // it is, as every write was before a save was a save.
                    *stream = SDL_IOFromFile(target, "wb");
                    if (!*stream)
                    {
                        set_error("%s(%s): %s", who, path, SDL_GetError());
                        _replacement_drop(replacement);
                        return nullptr;
                    }
                    replacement->direct = true;
                    return replacement;
                }
#if defined(__APPLE__)
                if (status.st_flags & (UF_IMMUTABLE | SF_IMMUTABLE | UF_APPEND | SF_APPEND))
                {
                    set_error("%s(%s): it is locked", who, path);
                    _replacement_drop(replacement);
                    return nullptr;
                }
#endif
                if (::faccessat(AT_FDCWD, target, W_OK, AT_EACCESS) != 0)
                {
                    set_error(errno == EACCES ? "%s(%s): it is read-only" : "%s(%s): %s", who, path, strerror(errno));
                    _replacement_drop(replacement);
                    return nullptr;
                }
                if (::faccessat(AT_FDCWD, target, R_OK, AT_EACCESS) != 0)
                {
                    set_error("%s(%s): it cannot be read, so what it is cannot be kept", who, path);
                    _replacement_drop(replacement);
                    return nullptr;
                }
                replacement->in_place = _save_has_other_names(status);
            }
            char *directory = nullptr;
            const char *name = nullptr;
            char *stem = _save_split(scratch, target, &directory, &name) ? _save_stem(scratch, target, false) : nullptr;
            if (!stem || !_replacement_hold(replacement, directory, stem))
            {
                set_error("%s(%s): the room for the names of its staging file was refused", who, path);
                _replacement_drop(replacement);
                return nullptr;
            }
            char *staging = nullptr;
            mode_t staging_mode = exists ? 0600 : 0666; // the commit gives an existing file's own mode
            int descriptor = _save_create(scratch, directory, stem, SAVE_STAGING_SUFFIX, staging_mode, &staging);
            if (descriptor < 0 && (errno == EACCES || errno == EPERM) && exists)
            {
                // The directory refuses a file of its own: the file is written in place, and what the
                // save makes goes where the person's files of every directory meet - held, as the
                // first pair was, before a file is made there.
                bool refused = false;
                directory = _saves_directory(scratch, true, &refused);
                if (!directory)
                {
                    _replacement_drop(replacement); // preferences_path said why
                    return nullptr;
                }
                stem = _save_stem(scratch, target, true);
                if (!stem || !_replacement_hold(replacement, directory, stem))
                {
                    set_error("%s(%s): the room for the names of its staging file was refused", who, path);
                    _replacement_drop(replacement);
                    return nullptr;
                }
                replacement->in_place = true;
                descriptor = _save_create(scratch, directory, stem, SAVE_STAGING_SUFFIX, staging_mode, &staging);
            }
            if (descriptor < 0)
            {
                set_error("%s(%s): no staging file could be made in %s: %s", who, path, directory, strerror(errno));
                _replacement_drop(replacement);
                return nullptr;
            }
            replacement->descriptor = descriptor;
            replacement->staging = string_duplicate(lasting, staging);
            if (!replacement->staging)
            {
                // the one name known only once its file is made: the file goes again, by its scratch name
                ::unlink(staging);
                set_error("%s(%s): the room for its staging file's name was refused", who, path);
                _replacement_drop(replacement);
                return nullptr;
            }
            replacement->staged = true;
            _save_leftovers(scratch, directory, stem, SAVE_STAGING_SUFFIX, staging, true, nullptr);

            SDL_IOStreamInterface interface;
            SDL_INIT_INTERFACE(&interface);
            interface.size = _staging_size;
            interface.seek = _staging_seek;
            interface.read = _staging_read;
            interface.write = _staging_write;
            interface.flush = _staging_flush;
            interface.close = _staging_close;
            *stream = SDL_OpenIO(&interface, replacement);
            if (!*stream)
            {
                set_error("%s(%s): %s", who, path, SDL_GetError());
                _replacement_drop(replacement);
                return nullptr;
            }
            return replacement;
        }

        static bool _replacement_commit(_replacement_t *replacement, const char *path, file_stamp_t *stamp, const commit_check_t *check)
        {
            const char *who = "filesystem::commit";
            if (replacement->direct)
            {
                if (stamp)
                {
                    filesystem::stamp(replacement->target, stamp); // a FIFO or a device, written as it is: nothing of the save's own to ask
                }
                return true; // closing the stream wrote it
            }
            if (replacement->failed)
            {
                set_error("%s(%s): a write to it failed, so nothing was saved", who, path);
                return false;
            }
            if (!replacement->in_place)
            {
                bool go_in_place = false;
                if (_save_by_rename(replacement, who, path, &go_in_place, check))
                {
                    // The staging file took the path, and its descriptor is still the save's: this is
                    // the file the path holds now, as this save left it, the rename's change time included.
                    mode_t mode = 0;
                    if (stamp && !_stat_stamp(replacement->descriptor, nullptr, stamp, &mode))
                    {
                        *stamp = {}; // saved all the same: a stamp of nothing differs from every file, so the next check asks the content
                    }
                    return true;
                }
                if (!go_in_place)
                {
                    return false;
                }
                replacement->in_place = true;
            }
            // A rename refused for what the file is goes in place, which asks again: the file may have
            // changed since the first asking, and nothing was written yet.
            return _save_in_place(replacement, who, path, stamp, check);
        }

        // The save's own files given back: the staging file removed while it is still the save's
        // (never once it has taken the target's name), its lock let go, the record freed. False
        // when a staging file could not be removed - a directory that lost its write permission
        // since the open - with error() naming it.
        static bool _replacement_drop(_replacement_t *replacement)
        {
            bool removed = true;
            if (replacement->staged && ::unlink(replacement->staging) != 0 && errno != ENOENT)
            {
                set_error("filesystem: the staging file %s could not be removed: %s", replacement->staging, strerror(errno));
                removed = false;
            }
            if (replacement->descriptor >= 0)
            {
                ::close(replacement->descriptor);
            }
            allocator_t *allocator = replacement->allocator; // what it was made from, whatever the seam says now
            const char *strings[] = {replacement->target, replacement->directory, replacement->stem, replacement->staging};
            for (uint32_t index = 0; index < PYCO_COUNT_OF(strings); index++)
            {
                if (strings[index])
                {
                    pyco::free(allocator, (void *)strings[index], strlen(strings[index]) + 1);
                }
            }
            pyco::free(allocator, replacement, sizeof(*replacement));
            return removed;
        }

        // The copy a save made in place left for `path`, found - and removed, for `discard`. Null
        // with `failed` set where it could not be asked - a loop of links, a refused room -
        // said: never "no copy" for a question that was never answered.
        static char *_interrupted(allocator_t *allocator, const char *path, bool discard, bool *failed)
        {
            const char *who = discard ? "filesystem::discard_interrupted_save" : "filesystem::interrupted_save";
            allocator_t *scratch = allocator_temporary();
            char *target = nullptr;
            struct stat status = {};
            bool exists = false;
            if (!path || !path[0])
            {
                return nullptr;
            }
            _target_answer_t answer = _save_target(scratch, path, who, true, &target, &status, &exists);
            if (answer != _target_answer_t::found)
            {
                *failed = answer == _target_answer_t::failed; // a directory that is not there holds no copy, quietly
                return nullptr;
            }
            char *directory = nullptr;
            const char *name = nullptr;
            char *stem = _save_split(scratch, target, &directory, &name) ? _save_stem(scratch, target, false) : nullptr;
            if (!stem)
            {
                set_error("%s(%s): the room for the names a copy is kept under was refused", who, path);
                *failed = true;
                return nullptr;
            }
            char *found = _save_leftovers(allocator, directory, stem, SAVE_COPY_SUFFIX, nullptr, false, failed);
            if (!found && !*failed)
            {
                // The saves directory in the file system's own spelling, as the target's is: one
                // answer whichever of the two places it came from (on macOS the per-user root is
                // given as /tmp where the file system says /private/tmp, under CFFIXED_USER_HOME).
                char *saves = _saves_directory(scratch, false, failed);
                char *hashed = saves ? _save_stem(scratch, target, true) : nullptr;
                if (saves && !hashed)
                {
                    set_error("%s(%s): the room for the names a copy is kept under was refused", who, path);
                    *failed = true;
                    return nullptr;
                }
                char *real_saves = saves ? ::realpath(saves, nullptr) : nullptr;
                found = real_saves ? _save_leftovers(allocator, real_saves, hashed, SAVE_COPY_SUFFIX, nullptr, false, failed) : nullptr;
                ::free(real_saves); // realpath's own, from malloc
            }
            if (found && discard && ::unlink(found) != 0)
            {
                set_error("%s(%s): could not remove %s: %s", who, path, found, strerror(errno));
                *failed = true;
            }
            return found;
        }
#else
        // **Written and not compiled on the machine this is developed on**, like every Windows
        // line in the tree, and narrower than the POSIX half: the staging file beside the file and
        // ReplaceFileW, which keeps the file's attributes, ACL, alternate streams and creation
        // date. No save in place and no copy: a file with a second name is split, and
        // interrupted_save finds nothing. The first Windows build is where that is finished.
        static wchar_t *_save_wide(const char *path)
        {
            int count = MultiByteToWideChar(CP_UTF8, 0, path, -1, nullptr, 0);
            if (count <= 0)
            {
                return nullptr;
            }
            wchar_t *wide = allocate_array<wchar_t>(allocator_temporary(), (size_t)count);
            if (!wide)
            {
                SetLastError(ERROR_NOT_ENOUGH_MEMORY); // the room refused: every caller says GetLastError's
                return nullptr;
            }
            MultiByteToWideChar(CP_UTF8, 0, path, -1, wide, count);
            return wide;
        }

        // **read_beneath's Windows half**, written and not compiled here as the rest of this block:
        // the root opened as given, then each part of the name opened from the handle of the one above it
        // (NtCreateFile's RootDirectory) without its reparse point followed (FILE_OPEN_REPARSE_POINT), and a part that is
        // one - a symbolic link, a junction - refused; the last a file on a disk (FILE_TYPE_DISK), read from its handle.
        static bool _read_beneath_windows(allocator_t *allocator, const char *root, const char *name, void **data, size_t *size, uint64_t maximum, uint64_t head, uint64_t *out_file_size,
                                          read_failure_t *out_failure, const char *door)
        {
            using nt_create_file_t = LONG(NTAPI *)(PHANDLE, ACCESS_MASK, POBJECT_ATTRIBUTES, PIO_STATUS_BLOCK, PLARGE_INTEGER, ULONG, ULONG, ULONG, ULONG, PVOID, ULONG);
            nt_create_file_t nt_create_file = (nt_create_file_t)(void *)GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtCreateFile");
            wchar_t *wide_root = _save_wide(root);
            if (!nt_create_file || !wide_root)
            {
                return _beneath_not_read(out_failure, read_failure_t::failed, "filesystem::%s(%s, %s): could not be asked (error %lu)", door, root, name, (unsigned long)GetLastError());
            }
            HANDLE parent = CreateFileW(wide_root, FILE_LIST_DIRECTORY | SYNCHRONIZE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                                        FILE_FLAG_BACKUP_SEMANTICS, nullptr);
            if (parent == INVALID_HANDLE_VALUE)
            {
                return _beneath_not_read(out_failure, read_failure_t::failed, "filesystem::%s(%s, %s): the folder could not be opened (error %lu)", door, root, name, (unsigned long)GetLastError());
            }
            for (const char *part = name;;)
            {
                const char *end = part;
                while (*end && !_is_os_separator(*end))
                {
                    end++;
                }
                bool last = !*end;
                int count = MultiByteToWideChar(CP_UTF8, 0, part, (int)(end - part), nullptr, 0);
                wchar_t *wide = count > 0 ? allocate_array<wchar_t>(allocator_temporary(), (size_t)count) : nullptr;
                if (!wide)
                {
                    CloseHandle(parent);
                    return _beneath_not_read(out_failure, read_failure_t::refused_room, "filesystem::%s(%s, %s): the room for its name was refused", door, root, name);
                }
                MultiByteToWideChar(CP_UTF8, 0, part, (int)(end - part), wide, count);
                UNICODE_STRING unicode = {(USHORT)(count * sizeof(wchar_t)), (USHORT)(count * sizeof(wchar_t)), wide};
                OBJECT_ATTRIBUTES attributes = {};
                InitializeObjectAttributes(&attributes, &unicode, OBJ_CASE_INSENSITIVE, parent, nullptr);
                IO_STATUS_BLOCK status_block = {};
                HANDLE child = nullptr;
                LONG status = nt_create_file(&child, (last ? GENERIC_READ : FILE_LIST_DIRECTORY) | SYNCHRONIZE | FILE_READ_ATTRIBUTES, &attributes, &status_block, nullptr, 0,
                                             FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, FILE_OPEN,
                                             (last ? FILE_NON_DIRECTORY_FILE : FILE_DIRECTORY_FILE) | FILE_SYNCHRONOUS_IO_NONALERT | FILE_OPEN_REPARSE_POINT, nullptr, 0);
                CloseHandle(parent);
                constexpr LONG object_name_not_found = (LONG)0xC0000034; // STATUS_OBJECT_NAME_NOT_FOUND
                constexpr LONG object_path_not_found = (LONG)0xC000003A; // STATUS_OBJECT_PATH_NOT_FOUND
                constexpr LONG not_a_directory = (LONG)0xC0000103;       // STATUS_NOT_A_DIRECTORY: a file where a folder is named
                constexpr LONG access_denied = (LONG)0xC0000022;         // STATUS_ACCESS_DENIED
                constexpr LONG file_is_a_directory = (LONG)0xC00000BA;   // STATUS_FILE_IS_A_DIRECTORY: the last part a folder
                if (status < 0)
                {
                    read_failure_t reason = status == object_name_not_found || status == object_path_not_found || status == not_a_directory ? read_failure_t::missing
                                            : status == access_denied                                                                       ? read_failure_t::denied
                                            : status == file_is_a_directory                                                                 ? read_failure_t::not_regular
                                                                                                                                            : read_failure_t::failed;
                    return _beneath_not_read(out_failure, reason, "filesystem::%s(%s, %s): could not be opened (status 0x%08lx)", door, root, name, (unsigned long)status);
                }
                FILE_ATTRIBUTE_TAG_INFO tag = {};
                bool tagged = GetFileInformationByHandleEx(child, FileAttributeTagInfo, &tag, sizeof(tag)) != 0;
                if (!tagged || (tag.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT))
                {
                    CloseHandle(child);
                    return _beneath_not_read(out_failure, tagged ? read_failure_t::link : read_failure_t::failed, "filesystem::%s(%s, %s): %s", door, root, name,
                                             tagged ? "a symbolic link on the way, not followed" : "its attributes could not be asked");
                }
                parent = child;
                if (last)
                {
                    break;
                }
                part = end + 1;
            }
            LARGE_INTEGER length = {};
            if (GetFileType(parent) != FILE_TYPE_DISK || !GetFileSizeEx(parent, &length))
            {
                CloseHandle(parent);
                return _beneath_not_read(out_failure, read_failure_t::not_regular, "filesystem::%s(%s, %s): is not a regular file", door, root, name);
            }
            if (!head && maximum && (uint64_t)length.QuadPart > maximum)
            {
                CloseHandle(parent);
                return _beneath_not_read(out_failure, read_failure_t::too_large, "filesystem::%s(%s, %s): %lld bytes, past the %llu this reader holds", door, root, name,
                                         (long long)length.QuadPart, (unsigned long long)maximum);
            }
            size_t wanted = head ? (size_t)minimum((uint64_t)length.QuadPart, head) : (size_t)length.QuadPart; // a head bounded by the file
            uint8_t *bytes = (uint8_t *)allocate(allocator, wanted + 1, 1);
            if (!bytes)
            {
                CloseHandle(parent);
                return _beneath_not_read(out_failure, read_failure_t::refused_room, "filesystem::%s(%s, %s): the room for %zu bytes was refused", door, root, name, wanted);
            }
            size_t total = 0;
            while (total < wanted)
            {
                DWORD got = 0;
                DWORD asked = (DWORD)minimum(wanted - total, (size_t)(1u << 30));
                if (!ReadFile(parent, bytes + total, asked, &got, nullptr) || got == 0)
                {
                    break;
                }
                total += got;
            }
            CloseHandle(parent);
            if (total != wanted)
            {
                pyco::free(allocator, bytes, wanted + 1);
                return _beneath_not_read(out_failure, read_failure_t::failed, "filesystem::%s(%s, %s): read %zu of %zu bytes", door, root, name, total, wanted);
            }
            bytes[total] = 0;
            *data = bytes;
            *size = total;
            if (out_file_size)
            {
                *out_file_size = (uint64_t)length.QuadPart;
            }
            return true;
        }

        static _replacement_t *_replacement_open(const char *path, SDL_IOStream **stream)
        {
            allocator_t *lasting = _filesystem_allocator();
            _replacement_t *replacement = allocate_struct<_replacement_t>(lasting);
            if (!replacement)
            {
                set_error("filesystem::open(%s): the room for the save was refused", path);
                return nullptr;
            }
            replacement->allocator = lasting;
            replacement->descriptor = -1;
            replacement->target = string_duplicate(lasting, path);
            if (!replacement->target)
            {
                set_error("filesystem::open(%s): the room for the name of the file it saves was refused", path);
                _replacement_drop(replacement);
                return nullptr;
            }
            DWORD attributes = GetFileAttributesA(path);
            if (attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY))
            {
                set_error("filesystem::open(%s): it is a directory", path);
                _replacement_drop(replacement);
                return nullptr;
            }
            uint32_t random = (uint32_t)GetTickCount() ^ (uint32_t)GetCurrentProcessId();
            replacement->staging = string_format(lasting, "%s.%08x.pyco~", path, random);
            if (!replacement->staging)
            {
                set_error("filesystem::open(%s): the room for its staging file's name was refused", path);
                _replacement_drop(replacement);
                return nullptr;
            }
            *stream = SDL_IOFromFile(replacement->staging, "wb");
            if (!*stream)
            {
                set_error("filesystem::open(%s): %s", path, SDL_GetError());
                _replacement_drop(replacement);
                return nullptr;
            }
            replacement->staged = true;
            return replacement;
        }

        static bool _replacement_commit(_replacement_t *replacement, const char *path, file_stamp_t *stamp, const commit_check_t *check)
        {
            if (replacement->failed)
            {
                set_error("filesystem::commit(%s): a write to it failed, so nothing was saved", path);
                return false;
            }
            if (check && !check->unchanged(check->user_data, replacement->target))
            {
                return false; // the caller's refusal, in error(): nothing was replaced
            }
            wchar_t *target = _save_wide(replacement->target);
            wchar_t *staging = _save_wide(replacement->staging);
            bool replaced = target && staging &&
                            (GetFileAttributesW(target) == INVALID_FILE_ATTRIBUTES ? MoveFileExW(staging, target, MOVEFILE_WRITE_THROUGH) != 0
                                                                                   : ReplaceFileW(target, staging, nullptr, REPLACEFILE_IGNORE_MERGE_ERRORS, nullptr, nullptr) != 0);
            if (!replaced)
            {
                set_error("filesystem::commit(%s): could not replace it: error %lu", path, (unsigned long)GetLastError());
                return false;
            }
            replacement->staged = false;
            if (stamp)
            {
                // The path's, taken just after: the one stamp here not of the save's own handle, until the
                // first Windows build settles whose file id ReplaceFileW leaves at the path.
                filesystem::stamp(replacement->target, stamp);
            }
            return true;
        }

        static bool _replacement_drop(_replacement_t *replacement)
        {
            bool removed = !replacement->staged || DeleteFileA(replacement->staging) != 0 || GetLastError() == ERROR_FILE_NOT_FOUND;
            if (!removed)
            {
                set_error("filesystem: the staging file %s could not be removed: error %lu", replacement->staging, (unsigned long)GetLastError());
            }
            allocator_t *allocator = replacement->allocator; // what it was made from, whatever the seam says now
            const char *strings[] = {replacement->target, replacement->staging};
            for (uint32_t index = 0; index < PYCO_COUNT_OF(strings); index++)
            {
                if (strings[index])
                {
                    pyco::free(allocator, (void *)strings[index], strlen(strings[index]) + 1);
                }
            }
            pyco::free(allocator, replacement, sizeof(*replacement));
            return removed;
        }

        static char *_interrupted(allocator_t *allocator, const char *path, bool discard, bool *failed)
        {
            PYCO_UNUSED(allocator);
            PYCO_UNUSED(path);
            PYCO_UNUSED(discard);
            PYCO_UNUSED(failed);
            return nullptr;
        }
#endif

        char *interrupted_save(allocator_t *allocator, const char *path)
        {
            bool failed = false;
            return _interrupted(allocator, path, false, &failed);
        }

        bool discard_interrupted_save(const char *path)
        {
            bool failed = false;
            char *removed = _interrupted(allocator_temporary(), path, true, &failed);
            if (!removed && !failed)
            {
                set_error("filesystem::discard_interrupted_save(%s): no copy is left for it", path ? path : "");
            }
            return removed && !failed;
        }

        // ---- file handles ----------------------------------------------------------------
        // The registry pool is the only static; alloc / release take a mutex so files can be
        // opened and closed from any thread. Reads and writes on a slot are not serialised:
        // one file, one thread at a time, like any stream.

        struct file_slot_t
        {
            SDL_IOStream *stream;
            char *path;                  // for messages
            allocator_t *path_allocator; // what `path` was made from (`_filesystem_allocator`), and is freed to
            _replacement_t *replacement; // a save's, for a `replace` handle; null otherwise
        };

        static pool_t<file_slot_t> g_files; // made at the first open, from `_filesystem_allocator`; let go only by a case (`_files_table_reset`)
        static SDL_Mutex *g_files_mutex;
        static allocator_t *g_filesystem_allocator; // the seam: null is the default

        allocator_t *_filesystem_allocator() { return g_filesystem_allocator ? g_filesystem_allocator : allocator_default(); }

        void _filesystem_allocator_set(allocator_t *allocator) { g_filesystem_allocator = allocator; }

        // The table goes only when it holds nothing: a handle of it still open would name freed slots. Every handle the old
        // table gave is stale after it, and the new table's generations begin again - so a case keeps none across a reset.
        bool _files_table_reset()
        {
            if (!g_files_mutex)
            {
                return true; // no table was ever made
            }
            SDL_LockMutex(g_files_mutex);
            uint32_t open_count = g_files.count;
            if (open_count == 0 && g_files.items)
            {
                pool_free(&g_files);
                g_files = {};
            }
            SDL_UnlockMutex(g_files_mutex);
            if (open_count != 0)
            {
                set_error("filesystem::_files_table_reset: %u file(s) open, so the table stays", open_count);
                return false;
            }
            return true;
        }

        static file_slot_t *_file_slot(file_t file)
        {
            if (!g_files.items)
            {
                return nullptr;
            }
            file_slot_t *slot = pool_get(&g_files, file.handle);
            return slot && slot->stream ? slot : nullptr;
        }

        // ---- an exclusive create: `file_mode_t::create` ---------------------------------------------------------
        // The file is made by the system call that checks the name, and its stream is pyco base's own over the descriptor
        // (or handle) that call gave. SDL_IOFromFile is not used: its Windows mode parser knows no 'x', and a create
        // through it would truncate what is there. The stream writes and seeks; a flush is nothing, as nothing is
        // buffered. The descriptor is set as the stream's SDL property, so whatever asks a stream for it finds it.

#if defined(_WIN32)
        // **Written and not compiled on the machine this is developed on.** CreateFileW with CREATE_NEW fails with
        // ERROR_FILE_EXISTS where any name is there, a reparse point too, and follows nothing at the last name.
        static Sint64 SDLCALL _created_size(void *user_data)
        {
            LARGE_INTEGER size = {};
            return GetFileSizeEx((HANDLE)user_data, &size) ? (Sint64)size.QuadPart : -1;
        }

        static Sint64 SDLCALL _created_seek(void *user_data, Sint64 offset, SDL_IOWhence whence)
        {
            DWORD origin = whence == SDL_IO_SEEK_CUR ? FILE_CURRENT : whence == SDL_IO_SEEK_END ? FILE_END
                                                                                                : FILE_BEGIN;
            LARGE_INTEGER distance = {};
            distance.QuadPart = offset;
            LARGE_INTEGER at = {};
            if (!SetFilePointerEx((HANDLE)user_data, distance, &at, origin))
            {
                SDL_SetError("the seek was refused (error %lu)", (unsigned long)GetLastError());
                return -1;
            }
            return (Sint64)at.QuadPart;
        }

        static size_t SDLCALL _created_write(void *user_data, const void *data, size_t size, SDL_IOStatus *status)
        {
            size_t written = 0;
            while (written < size)
            {
                DWORD chunk = size - written > 0x40000000u ? 0x40000000u : (DWORD)(size - written);
                DWORD put = 0;
                if (!WriteFile((HANDLE)user_data, (const uint8_t *)data + written, chunk, &put, nullptr) || put == 0)
                {
                    *status = SDL_IO_STATUS_ERROR;
                    SDL_SetError("the write was refused (error %lu)", (unsigned long)GetLastError());
                    break;
                }
                written += put;
            }
            return written;
        }

        static bool SDLCALL _created_close(void *user_data) { return CloseHandle((HANDLE)user_data) != 0; }
#else
        static Sint64 SDLCALL _created_size(void *user_data)
        {
            struct stat status;
            return ::fstat((int)(intptr_t)user_data, &status) == 0 ? (Sint64)status.st_size : -1;
        }

        static Sint64 SDLCALL _created_seek(void *user_data, Sint64 offset, SDL_IOWhence whence)
        {
            int origin = whence == SDL_IO_SEEK_CUR ? SEEK_CUR : whence == SDL_IO_SEEK_END ? SEEK_END
                                                                                          : SEEK_SET;
            off_t at = ::lseek((int)(intptr_t)user_data, (off_t)offset, origin);
            if (at < 0)
            {
                SDL_SetError("%s", strerror(errno));
                return -1;
            }
            return (Sint64)at;
        }

        static size_t SDLCALL _created_write(void *user_data, const void *data, size_t size, SDL_IOStatus *status)
        {
            size_t written = 0;
            while (written < size)
            {
                ssize_t put = ::write((int)(intptr_t)user_data, (const uint8_t *)data + written, size - written);
                if (put < 0 && errno == EINTR)
                {
                    continue;
                }
                if (put <= 0)
                {
                    *status = SDL_IO_STATUS_ERROR;
                    SDL_SetError("%s", put < 0 ? strerror(errno) : "nothing was written");
                    break;
                }
                written += (size_t)put;
            }
            return written;
        }

        static bool SDLCALL _created_close(void *user_data) { return ::close((int)(intptr_t)user_data) == 0; }
#endif

        static size_t SDLCALL _created_read(void *user_data, void *data, size_t size, SDL_IOStatus *status)
        {
            PYCO_UNUSED(user_data);
            PYCO_UNUSED(data);
            PYCO_UNUSED(size);
            *status = SDL_IO_STATUS_WRITEONLY;
            SDL_SetError("a file opened to be created is written, not read");
            return 0;
        }

        static bool SDLCALL _created_flush(void *user_data, SDL_IOStatus *status)
        {
            PYCO_UNUSED(user_data);
            PYCO_UNUSED(status);
            return true; // nothing is buffered
        }

        // The file `path` names, made exclusively, and its stream. Null + error() and `cause` where it was refused.
        static SDL_IOStream *_created_open(const char *path, open_cause_t *cause)
        {
            const char *who = "filesystem::open";
#if defined(_WIN32)
            wchar_t *wide = _save_wide(path);
            if (!wide)
            {
                set_error("%s(%s): not UTF-8, or the room for its wide name was refused", who, path);
                *cause = open_cause_t::other;
                return nullptr;
            }
            HANDLE handle = CreateFileW(wide, GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (handle == INVALID_HANDLE_VALUE)
            {
                DWORD failure = GetLastError();
                set_error("%s(%s): it could not be made (error %lu)", who, path, (unsigned long)failure);
                *cause = failure == ERROR_FILE_EXISTS || failure == ERROR_ALREADY_EXISTS    ? open_cause_t::exists
                         : failure == ERROR_PATH_NOT_FOUND                                  ? open_cause_t::missing
                         : failure == ERROR_ACCESS_DENIED || failure == ERROR_WRITE_PROTECT ? open_cause_t::permission
                                                                                            : open_cause_t::other;
                return nullptr;
            }
            void *user_data = (void *)handle;
#else
            int descriptor = ::open(path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0666); // O_EXCL: any link at the name is "there", followed or not
            if (descriptor < 0)
            {
                int failure = errno;
                set_error("%s(%s): it could not be made: %s", who, path, strerror(failure));
                *cause = failure == EEXIST                                           ? open_cause_t::exists
                         : failure == ENOENT || failure == ENOTDIR                   ? open_cause_t::missing
                         : failure == EACCES || failure == EPERM || failure == EROFS ? open_cause_t::permission
                                                                                     : open_cause_t::other;
                return nullptr;
            }
            void *user_data = (void *)(intptr_t)descriptor;
#endif
            SDL_IOStreamInterface interface;
            SDL_INIT_INTERFACE(&interface);
            interface.size = _created_size;
            interface.seek = _created_seek;
            interface.read = _created_read;
            interface.write = _created_write;
            interface.flush = _created_flush;
            interface.close = _created_close;
            SDL_IOStream *stream = SDL_OpenIO(&interface, user_data);
            if (!stream)
            {
                set_error("%s(%s): its stream could not be made: %s", who, path, SDL_GetError());
                // The file this call made goes again: a create that answers false leaves nothing it made.
                _created_close(user_data);
#if defined(_WIN32)
                DeleteFileW(wide);
#else
                ::unlink(path);
#endif
                *cause = open_cause_t::other;
                return nullptr;
            }
#if defined(_WIN32)
            SDL_SetPointerProperty(SDL_GetIOProperties(stream), SDL_PROP_IOSTREAM_WINDOWS_HANDLE_POINTER, user_data);
#else
            SDL_SetNumberProperty(SDL_GetIOProperties(stream), SDL_PROP_IOSTREAM_FILE_DESCRIPTOR_NUMBER, (Sint64)(intptr_t)user_data);
#endif
            return stream;
        }

        file_t open(const char *path, file_mode_t mode, open_cause_t *cause)
        {
            open_cause_t ignored = open_cause_t::none;
            open_cause_t *said = cause ? cause : &ignored;
            *said = open_cause_t::none;
            const char *sdl_mode = "rb";
            switch (mode)
            {
            case file_mode_t::read:
                sdl_mode = "rb";
                break;
            case file_mode_t::write:
                sdl_mode = "wb";
                break;
            case file_mode_t::append:
                sdl_mode = "ab";
                break;
            case file_mode_t::read_write:
                sdl_mode = "r+b";
                break;
            case file_mode_t::replace:
                sdl_mode = nullptr; // a save's own stream, over its staging file
                break;
            case file_mode_t::create:
                sdl_mode = nullptr; // pyco base's own stream, over the descriptor the exclusive create made
                break;
            }
            SDL_IOStream *stream = nullptr;
            _replacement_t *replacement = nullptr;
            if (mode == file_mode_t::replace)
            {
                replacement = _replacement_open(path, &stream);
                if (!replacement)
                {
                    *said = open_cause_t::other;
                    return {}; // _replacement_open set the error and left nothing behind
                }
            }
            else if (mode == file_mode_t::create)
            {
                stream = _created_open(path, said);
                if (!stream)
                {
                    return {}; // _created_open set the error and the cause, and left nothing behind
                }
            }
            else
            {
                stream = SDL_IOFromFile(path, sdl_mode);
                if (!stream)
                {
                    set_error("filesystem::open(%s): %s", path, SDL_GetError());
                    *said = open_cause_t::other;
                    return {};
                }
            }
            if (!g_files_mutex)
            {
                g_files_mutex = SDL_CreateMutex(); // first open happens on the main thread in practice
            }
            // The slot's name held before a slot is taken, and the table made where there is none:
            // a refusal of either gives back what was opened and is said as itself - never
            // as "too many open files", and never a slot with no name.
            allocator_t *lasting = _filesystem_allocator();
            char *held_path = string_duplicate(lasting, path);
            SDL_LockMutex(g_files_mutex);
            bool table = held_path && (g_files.items || pool_init(&g_files, lasting, handle_type_t::file, MAXIMUM_OPEN_FILES));
            handle_t handle = table ? pool_alloc(&g_files) : INVALID_HANDLE;
            if (handle_is_valid(handle))
            {
                file_slot_t *slot = pool_get(&g_files, handle);
                slot->stream = stream;
                slot->path = held_path;
                slot->path_allocator = lasting;
                slot->replacement = replacement;
            }
            SDL_UnlockMutex(g_files_mutex);
            if (!handle_is_valid(handle))
            {
                SDL_CloseIO(stream);
                if (replacement)
                {
                    _replacement_drop(replacement);
                }
                if (mode == file_mode_t::create)
                {
                    SDL_RemovePath(path); // the empty file this call made goes again: an open that answers false leaves nothing it made
                }
                *said = open_cause_t::other;
                if (held_path)
                {
                    pyco::free(lasting, held_path, strlen(held_path) + 1);
                }
                if (!held_path)
                {
                    set_error("filesystem::open(%s): the room for its name was refused", path);
                }
                else if (!table)
                {
                    set_error("filesystem::open(%s): the open-file table could not be made: its room was refused", path);
                }
                else
                {
                    set_error("filesystem::open(%s): too many open files (MAXIMUM_OPEN_FILES = %u)", path, MAXIMUM_OPEN_FILES);
                }
                return {};
            }
            return {handle};
        }

        // The slot let go and what it held handed back: the generation bumped, so every copy of the
        // handle is stale from here, whatever is then done with what it held.
        static bool _file_take(file_t file, SDL_IOStream **stream, char **path, allocator_t **path_allocator, _replacement_t **replacement)
        {
            SDL_LockMutex(g_files_mutex);
            file_slot_t *slot = _file_slot(file);
            if (slot)
            {
                *stream = slot->stream;
                *path = slot->path;
                *path_allocator = slot->path_allocator;
                *replacement = slot->replacement;
                pool_release(&g_files, file.handle);
            }
            SDL_UnlockMutex(g_files_mutex);
            return slot != nullptr;
        }

        // A `replace` handle closed without a commit is a save cancelled: its staging file goes,
        // and the path is as it was.
        void close(file_t file)
        {
            SDL_IOStream *stream = nullptr;
            char *path = nullptr;
            allocator_t *path_allocator = nullptr;
            _replacement_t *replacement = nullptr;
            if (!_file_take(file, &stream, &path, &path_allocator, &replacement))
            {
                return;
            }
            if (!SDL_CloseIO(stream))
            {
                set_error("filesystem::close(%s): %s", path, SDL_GetError());
            }
            if (replacement)
            {
                _replacement_drop(replacement);
            }
            pyco::free(path_allocator, path, strlen(path) + 1);
        }

        bool commit(file_t file, file_stamp_t *stamp, const commit_check_t *check)
        {
            if (stamp)
            {
                *stamp = {};
            }
            file_slot_t *slot = _file_slot(file);
            if (!slot)
            {
                set_error("filesystem::commit: invalid file handle");
                return false;
            }
            if (!slot->replacement)
            {
                set_error("filesystem::commit(%s): the file was not opened to replace", slot->path);
                return false; // and it stays open: the caller's to close
            }
            SDL_IOStream *stream = nullptr;
            char *path = nullptr;
            allocator_t *path_allocator = nullptr;
            _replacement_t *replacement = nullptr;
            if (!_file_take(file, &stream, &path, &path_allocator, &replacement))
            {
                set_error("filesystem::commit: invalid file handle");
                return false;
            }
            bool closed = SDL_CloseIO(stream);
            if (!closed)
            {
                set_error("filesystem::commit(%s): %s", path, SDL_GetError());
            }
            bool saved = closed && _replacement_commit(replacement, path, stamp, check);
            if (!_replacement_drop(replacement) && saved)
            {
                log_warn("filesystem::commit(%s): saved, but %s", path, error()); // the content is the file's; the leftover is named
            }
            pyco::free(path_allocator, path, strlen(path) + 1);
            return saved;
        }

        bool is_open(file_t file) { return _file_slot(file) != nullptr; }

        bool stamp(file_t file, file_stamp_t *out)
        {
            *out = {};
            file_slot_t *slot = _file_slot(file);
            if (!slot)
            {
                set_error("filesystem::stamp: invalid file handle");
                return false;
            }
            bool asked = false;
#if !defined(_WIN32)
            mode_t mode = 0;
            asked = slot->replacement && slot->replacement->descriptor >= 0 ? _stat_stamp(slot->replacement->descriptor, nullptr, out, &mode) : _stamp_stream(slot->stream, out);
#else
            asked = _stamp_stream(slot->stream, out);
#endif
            if (!asked)
            {
                set_error("filesystem::stamp(%s): its file could not be asked", slot->path);
            }
            return asked;
        }

        size_t read(file_t file, void *buffer, size_t size)
        {
            file_slot_t *slot = _file_slot(file);
            if (!slot)
            {
                set_error("filesystem::read: invalid file handle");
                return 0;
            }
            if (slot->replacement)
            {
                set_error("filesystem::read(%s): a file opened to replace is written, not read", slot->path);
                return 0;
            }
            size_t got = SDL_ReadIO(slot->stream, buffer, size);
            if (got == 0 && size > 0 && SDL_GetIOStatus(slot->stream) == SDL_IO_STATUS_ERROR)
            {
                set_error("filesystem::read(%s): %s", slot->path, SDL_GetError());
            }
            return got;
        }

        bool hash_file(hash_function_t function, const char *path, digest_t *out_digest, uint64_t seed)
        {
            file_t file = open(path, file_mode_t::read);
            if (!is_open(file))
            {
                return false; // open() set the error
            }
            hasher_t hasher = hash_begin(function, seed);
            uint8_t buffer[16384];
            bool ok = true;
            for (;;)
            {
                size_t got = read(file, buffer, sizeof(buffer));
                if (got == 0)
                {
                    file_slot_t *slot = _file_slot(file); // the end of the file, or a failed read (read() set the error)
                    ok = slot && SDL_GetIOStatus(slot->stream) != SDL_IO_STATUS_ERROR;
                    break;
                }
                hash_update(&hasher, buffer, got);
            }
            close(file);
            if (!ok)
            {
                return false;
            }
            *out_digest = hash_end(&hasher);
            return true;
        }

        size_t write(file_t file, const void *data, size_t size)
        {
            file_slot_t *slot = _file_slot(file);
            if (!slot)
            {
                set_error("filesystem::write: invalid file handle");
                return 0;
            }
            size_t written = size ? SDL_WriteIO(slot->stream, data, size) : 0;
            if (written < size)
            {
                set_error("filesystem::write(%s): wrote %zu of %zu bytes: %s", slot->path, written, size, SDL_GetError());
            }
            return written;
        }

        bool write_text(file_t file, const char *text)
        {
            size_t length = text ? strlen(text) : 0;
            return write(file, text ? text : "", length) == length;
        }

        bool seek(file_t file, int64_t offset, seek_origin_t origin)
        {
            file_slot_t *slot = _file_slot(file);
            if (!slot)
            {
                set_error("filesystem::seek: invalid file handle");
                return false;
            }
            SDL_IOWhence whence = origin == seek_origin_t::current ? SDL_IO_SEEK_CUR : origin == seek_origin_t::end ? SDL_IO_SEEK_END
                                                                                                                    : SDL_IO_SEEK_SET;
            if (SDL_SeekIO(slot->stream, offset, whence) < 0)
            {
                set_error("filesystem::seek(%s): %s", slot->path, SDL_GetError());
                return false;
            }
            return true;
        }

        int64_t position(file_t file)
        {
            file_slot_t *slot = _file_slot(file);
            return slot ? SDL_TellIO(slot->stream) : -1;
        }

        int64_t size(file_t file)
        {
            file_slot_t *slot = _file_slot(file);
            return slot ? SDL_GetIOSize(slot->stream) : -1;
        }

        bool flush(file_t file)
        {
            file_slot_t *slot = _file_slot(file);
            if (!slot)
            {
                return false;
            }
            if (!SDL_FlushIO(slot->stream))
            {
                set_error("filesystem::flush(%s): %s", slot->path, SDL_GetError());
                return false;
            }
            return true;
        }

        SDL_IOStream *sdl_stream(file_t file)
        {
            file_slot_t *slot = _file_slot(file);
            return slot ? slot->stream : nullptr;
        }

        // ---- paths on disk --------------------------------------------------------------

        // One question of the OS, as a stamp is asked, and not SDL's: SDL's creation time is POSIX's
        // st_ctime, the change time, so `created_time` meant two things. A
        // directory's size is 0, as SDL gave it.
        bool info(const char *path, path_info_t *out)
        {
            *out = {};
            file_stamp_t stamped = {};
#if !defined(_WIN32)
            mode_t mode = 0;
            if (!_stat_stamp(-1, path, &stamped, &mode))
            {
                return false; // not an error(): "does not exist" is a normal answer
            }
            out->kind = S_ISREG(mode) ? path_kind_t::file : S_ISDIR(mode) ? path_kind_t::directory
                                                                          : path_kind_t::other;
#else
            bool missing = false;
            HANDLE handle = _open_for_stamp(path, &missing);
            if (handle == INVALID_HANDLE_VALUE)
            {
                return false;
            }
            bool directory = false;
            bool asked = _stamp_handle(handle, &stamped, &directory);
            CloseHandle(handle);
            if (!asked)
            {
                return false;
            }
            out->kind = directory ? path_kind_t::directory : path_kind_t::file;
#endif
            out->size = out->kind == path_kind_t::directory ? 0 : stamped.size;
            out->modified_time = stamped.modified_time;
            out->changed_time = stamped.changed_time;
            out->created_time = stamped.created_time;
            return true;
        }

        bool exists(const char *path)
        {
            path_info_t path_info;
            return info(path, &path_info) && path_info.kind != path_kind_t::none;
        }

        // The one disk call here that is not SDL's, SDL having none for it: `realpath`, and on
        // Windows the final path of a handle on the thing itself. "Not there" is a normal answer
        // and says nothing to error(), as info()'s does; anything else that stops the question
        // being asked is a failure and does - a refused room among them, which sets
        // `refused` as well, for a caller that must not take it for "not there".
        char *_canonical_path(allocator_t *allocator, const char *path, bool *refused)
        {
            *refused = false;
            if (!path || !path[0])
            {
                return nullptr; // it names nothing
            }
#if defined(_WIN32)
            // **Written and not compiled on the machine this is developed on**, like every
            // Windows line in the tree. A handle that asks for no access, on a file or - which is
            // what FILE_FLAG_BACKUP_SEMANTICS is for - a directory; its final path, normalized,
            // with a drive letter; and the "\\?\" it comes back under taken off again.
            int wide_count = MultiByteToWideChar(CP_UTF8, 0, path, -1, nullptr, 0);
            if (wide_count <= 0)
            {
                set_error("filesystem::canonical_path(%s): not UTF-8", path);
                return nullptr;
            }
            wchar_t *wide = allocate_array<wchar_t>(allocator_temporary(), (size_t)wide_count);
            if (!wide)
            {
                set_error("filesystem::canonical_path(%s): the room for its wide name was refused", path);
                *refused = true;
                return nullptr;
            }
            MultiByteToWideChar(CP_UTF8, 0, path, -1, wide, wide_count);
            HANDLE handle = CreateFileW(wide, 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
            if (handle == INVALID_HANDLE_VALUE)
            {
                DWORD code = GetLastError();
                if (code != ERROR_FILE_NOT_FOUND && code != ERROR_PATH_NOT_FOUND)
                {
                    set_error("filesystem::canonical_path(%s): error %lu", path, (unsigned long)code);
                }
                return nullptr;
            }
            DWORD needed = GetFinalPathNameByHandleW(handle, nullptr, 0, FILE_NAME_NORMALIZED | VOLUME_NAME_DOS); // with its terminator
            wchar_t *final_path = needed ? allocate_array<wchar_t>(allocator_temporary(), (size_t)needed + 1) : nullptr;
            if (needed && !final_path)
            {
                CloseHandle(handle);
                set_error("filesystem::canonical_path(%s): the room for its final path was refused", path);
                *refused = true;
                return nullptr;
            }
            DWORD written = needed ? GetFinalPathNameByHandleW(handle, final_path, needed + 1, FILE_NAME_NORMALIZED | VOLUME_NAME_DOS) : 0;
            CloseHandle(handle);
            if (!written || written > needed)
            {
                set_error("filesystem::canonical_path(%s): error %lu", path, (unsigned long)GetLastError());
                return nullptr;
            }
            wchar_t *start = final_path;
            if (wcsncmp(start, L"\\\\?\\UNC\\", 8) == 0)
            {
                start += 6; // "\\?\UNC\server\share" is "\\server\share": the two that are left, with the C made the first of them
                start[0] = L'\\';
            }
            else if (wcsncmp(start, L"\\\\?\\", 4) == 0)
            {
                start += 4;
            }
            int length = WideCharToMultiByte(CP_UTF8, 0, start, -1, nullptr, 0, nullptr, nullptr); // with its terminator
            if (length <= 0)
            {
                set_error("filesystem::canonical_path(%s): error %lu", path, (unsigned long)GetLastError());
                return nullptr;
            }
            char *copy = (char *)allocate(allocator, (size_t)length, 1);
            if (!copy)
            {
                set_error("filesystem::canonical_path(%s): the room for %d bytes was refused", path, length);
                *refused = true;
                return nullptr;
            }
            WideCharToMultiByte(CP_UTF8, 0, start, -1, copy, length, nullptr, nullptr);
            _normalize_separators(copy);
            return copy;
#else
            char *resolved = realpath(path, nullptr);
            if (!resolved)
            {
                if (errno != ENOENT && errno != ENOTDIR)
                {
                    set_error("filesystem::canonical_path(%s): %s", path, strerror(errno));
                }
                return nullptr;
            }
            char *copy = string_duplicate(allocator, resolved);
            if (!copy)
            {
                set_error("filesystem::canonical_path(%s): the room for %zu bytes was refused", path, strlen(resolved) + 1);
                *refused = true;
            }
            ::free(resolved); // realpath's own, from malloc
            return copy;
#endif
        }

        char *canonical_path(allocator_t *allocator, const char *path)
        {
            bool refused = false;
            return _canonical_path(allocator, path, &refused);
        }

        // `lstat`, where everything else here is SDL's `stat`: the name is asked, not what it
        // leads to - and the name is what is left with its trailing separators off, `lstat`
        // itself following a name that ends in one. A refused room is the one false
        // with error() said.
        bool is_symbolic_link(const char *path)
        {
            if (!path || !path[0])
            {
                return false;
            }
            path = _without_trailing_separators(path, "filesystem::is_symbolic_link");
            if (!path)
            {
                return false;
            }
#if defined(_WIN32)
            // **Written and not compiled on the machine this is developed on.** A symbolic link
            // and a junction are both reparse points, and the tag is what tells them from the
            // other kinds - a cloud file's placeholder is one too and is no link. FindFirstFileW
            // answers about the name itself and follows nothing.
            int wide_count = MultiByteToWideChar(CP_UTF8, 0, path, -1, nullptr, 0);
            if (wide_count <= 0)
            {
                return false;
            }
            wchar_t *wide = allocate_array<wchar_t>(allocator_temporary(), (size_t)wide_count);
            if (!wide)
            {
                set_error("filesystem::is_symbolic_link(%s): the room for its wide name was refused", path);
                return false;
            }
            MultiByteToWideChar(CP_UTF8, 0, path, -1, wide, wide_count);
            WIN32_FIND_DATAW found = {};
            HANDLE handle = FindFirstFileW(wide, &found);
            if (handle == INVALID_HANDLE_VALUE)
            {
                return false;
            }
            FindClose(handle);
            return (found.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0 && (found.dwReserved0 == IO_REPARSE_TAG_SYMLINK || found.dwReserved0 == IO_REPARSE_TAG_MOUNT_POINT);
#else
            struct stat status;
            return ::lstat(path, &status) == 0 && S_ISLNK(status.st_mode);
#endif
        }

        // ---- where a link leads, followed by hand ------------------------------------------------

#if defined(_WIN32)
        // A reparse point's data as FSCTL_GET_REPARSE_POINT answers it, for the two kinds that are links - ntifs.h's
        // REPARSE_DATA_BUFFER, which user mode's headers do not declare. A junction's has no `flags`.
        struct _reparse_link_t
        {
            ULONG tag;
            USHORT data_length;
            USHORT reserved;
            USHORT substitute_offset; // bytes into the names, as is every offset here
            USHORT substitute_length;
            USHORT print_offset;
            USHORT print_length;
        };
        constexpr ULONG _SYMLINK_FLAG_RELATIVE = 1;

        // Where the link at `candidate` leads, as written, '/' separators: false where it is no link (another kind of
        // reparse point - a cloud file's placeholder - is the entry itself) or cannot be read - and false with `refused`
        // where the room to read it was refused, which must never pass for "no link".
        static bool _windows_link_text(const char *candidate, char *out, size_t capacity, bool *relative, bool *refused)
        {
            *refused = false;
            int wide_count = MultiByteToWideChar(CP_UTF8, 0, candidate, -1, nullptr, 0);
            if (wide_count <= 0)
            {
                return false;
            }
            wchar_t *wide = allocate_array<wchar_t>(allocator_temporary(), (size_t)wide_count);
            uint8_t *data = (uint8_t *)allocate(allocator_temporary(), MAXIMUM_REPARSE_DATA_BUFFER_SIZE, 8);
            if (!wide || !data)
            {
                *refused = true;
                return false;
            }
            MultiByteToWideChar(CP_UTF8, 0, candidate, -1, wide, wide_count);
            HANDLE handle = CreateFileW(wide, 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, nullptr);
            if (handle == INVALID_HANDLE_VALUE)
            {
                return false;
            }
            DWORD returned = 0;
            BOOL read = DeviceIoControl(handle, FSCTL_GET_REPARSE_POINT, nullptr, 0, data, MAXIMUM_REPARSE_DATA_BUFFER_SIZE, &returned, nullptr);
            CloseHandle(handle);
            if (!read || returned < sizeof(_reparse_link_t))
            {
                return false;
            }
            const _reparse_link_t *link = (const _reparse_link_t *)data;
            size_t names_at = sizeof(_reparse_link_t);
            *relative = false;
            if (link->tag == IO_REPARSE_TAG_SYMLINK)
            {
                ULONG flags = 0;
                memcpy(&flags, data + names_at, sizeof(flags));
                *relative = (flags & _SYMLINK_FLAG_RELATIVE) != 0;
                names_at += sizeof(ULONG);
            }
            else if (link->tag != IO_REPARSE_TAG_MOUNT_POINT)
            {
                return false;
            }
            if (names_at + (size_t)link->substitute_offset + link->substitute_length > returned)
            {
                return false; // a length past what came back: not a name to follow
            }
            const wchar_t *name = (const wchar_t *)(data + names_at + link->substitute_offset);
            int name_count = (int)(link->substitute_length / sizeof(wchar_t));
            if (name_count >= 4 && wcsncmp(name, L"\\??\\", 4) == 0)
            {
                name += 4; // the object manager's prefix; "\??\UNC\server" is "\\server" below
                name_count -= 4;
            }
            int length = WideCharToMultiByte(CP_UTF8, 0, name, name_count, out, (int)capacity - 1, nullptr, nullptr);
            if (length <= 0)
            {
                return false;
            }
            out[length] = 0;
            if (strncmp(out, "UNC\\", 4) == 0)
            {
                memmove(out + 1, out + 3, strlen(out + 3) + 1); // "UNC\server" -> "\\server"
                out[0] = '\\';
            }
            _normalize_separators(out);
            return true;
        }

        // The root a Windows path begins with - "C:", or "//server/share" - its length; 0 for a relative one.
        static size_t _windows_root_length(const char *path)
        {
            if (((path[0] >= 'a' && path[0] <= 'z') || (path[0] >= 'A' && path[0] <= 'Z')) && path[1] == ':')
            {
                return 2;
            }
            if (path[0] == '/' && path[1] == '/')
            {
                const char *server_end = strchr(path + 2, '/');
                const char *share_end = server_end ? strchr(server_end + 1, '/') : nullptr;
                return share_end ? (size_t)(share_end - path) : strlen(path);
            }
            return 0;
        }
#endif

        // A refusal of `_link_destination`'s: said under `who`'s name - or, where the caller only asks (a native watch's
        // links, where a loop of them in a person's tree must not fill the log), nothing said.
        static bool _destination_refused(const char *who, const char *path, const char *why)
        {
            if (who)
            {
                set_error("%s(%s): %s", who, path, why);
            }
            return false;
        }

        // A refused room of `_link_destination`'s: said as its other failures are, and told to a caller that
        // asks - a native watch's dormant link, which tells a refusal (a link it must still hear) from a loop (none).
        static bool _destination_room_refused(const char *who, const char *path, const char *why, bool *refused)
        {
            if (refused)
            {
                *refused = true;
            }
            return _destination_refused(who, path, why);
        }

        bool _link_destination(allocator_t *allocator, const char *path, const char *who, char **destination, size_t *existing_length, bool *refused)
        {
            char resolved[MAXIMUM_PATH]; // what exists, every link in it followed: "" is the root
            size_t resolved_length = 0;
            char remaining[MAXIMUM_PATH]; // the names still to take, '/' between them
            char rest[MAXIMUM_PATH];      // the names past what exists, as written
            size_t rest_length = 0;
            resolved[0] = 0;
            rest[0] = 0;
#if defined(_WIN32)
            // **Written and not compiled on the machine this is developed on.**
            char given[MAXIMUM_PATH];
            snprintf(given, sizeof(given), "%s", path);
            _normalize_separators(given);
            size_t root = _windows_root_length(given);
            if (root == 0)
            {
                wchar_t working[MAXIMUM_PATH];
                DWORD length = GetCurrentDirectoryW(MAXIMUM_PATH, working);
                char narrow[MAXIMUM_PATH];
                int written = length && length < MAXIMUM_PATH ? WideCharToMultiByte(CP_UTF8, 0, working, -1, narrow, (int)sizeof(narrow), nullptr, nullptr) : 0;
                if (written <= 0 || snprintf(given, sizeof(given), "%s/%s", narrow, path) >= (int)sizeof(given))
                {
                    return _destination_refused(who, path, "the working directory cannot be asked");
                }
                _normalize_separators(given);
                root = _windows_root_length(given);
            }
            memcpy(resolved, given, root);
            resolved[root] = 0;
            resolved_length = root;
            snprintf(remaining, sizeof(remaining), "%s", given + root);
#else
            if (path[0] == '/')
            {
                if (snprintf(remaining, sizeof(remaining), "%s", path) >= (int)sizeof(remaining))
                {
                    return _destination_refused(who, path, "too long");
                }
            }
            else
            {
                char *working = ::getcwd(nullptr, 0);
                int written = working ? snprintf(remaining, sizeof(remaining), "%s/%s", working, path) : -1;
                ::free(working); // getcwd's own, from malloc
                if (written < 0 || written >= (int)sizeof(remaining))
                {
                    return _destination_refused(who, path, "the working directory cannot be asked");
                }
            }
#endif
            uint32_t hops = 0;
            bool missing = false;
            size_t at = 0;
            for (;;)
            {
                while (remaining[at] == '/')
                {
                    at++;
                }
                if (!remaining[at])
                {
                    break;
                }
                size_t name_length = strcspn(remaining + at, "/");
                const char *name = remaining + at;
                at += name_length;
                if (missing)
                {
                    // Past what exists, every name as written - a '..' too, resolved by a later asking once the
                    // directory before it exists.
                    if (rest_length + 1 + name_length >= sizeof(rest))
                    {
                        return _destination_refused(who, path, "too long");
                    }
                    rest[rest_length++] = '/';
                    memcpy(rest + rest_length, name, name_length);
                    rest_length += name_length;
                    rest[rest_length] = 0;
                    continue;
                }
                if (name_length == 1 && name[0] == '.')
                {
                    continue;
                }
                if (name_length == 2 && name[0] == '.' && name[1] == '.')
                {
                    // What exists has every link in it followed already, so its parent is its own last name off.
                    char *last = strrchr(resolved, '/');
#if defined(_WIN32)
                    size_t floor = _windows_root_length(resolved);
#else
                    size_t floor = 0;
#endif
                    if (last && (size_t)(last - resolved) >= floor)
                    {
                        resolved_length = (size_t)(last - resolved);
                        resolved[resolved_length] = 0;
                    }
                    continue;
                }
                char candidate[MAXIMUM_PATH];
                if (snprintf(candidate, sizeof(candidate), "%s/%.*s", resolved, (int)name_length, name) >= (int)sizeof(candidate))
                {
                    return _destination_refused(who, path, "too long");
                }
                char target[MAXIMUM_PATH];
                bool link = false;
                bool relative = false;
#if defined(_WIN32)
                int wide_count = MultiByteToWideChar(CP_UTF8, 0, candidate, -1, nullptr, 0);
                wchar_t *wide = wide_count > 0 ? allocate_array<wchar_t>(allocator_temporary(), (size_t)wide_count) : nullptr;
                if (wide_count > 0 && !wide)
                {
                    return _destination_room_refused(who, path, "the room for a wide name was refused", refused); // never read as missing
                }
                DWORD attributes = wide ? (MultiByteToWideChar(CP_UTF8, 0, candidate, -1, wide, wide_count), GetFileAttributesW(wide)) : INVALID_FILE_ATTRIBUTES;
                if (attributes == INVALID_FILE_ATTRIBUTES)
                {
                    DWORD code = GetLastError();
                    if (code != ERROR_FILE_NOT_FOUND && code != ERROR_PATH_NOT_FOUND && code != ERROR_DIRECTORY)
                    {
                        return _destination_refused(who, path, "the system will not answer");
                    }
                    missing = true;
                }
                else if (attributes & FILE_ATTRIBUTE_REPARSE_POINT)
                {
                    bool text_refused = false;
                    link = _windows_link_text(candidate, target, sizeof(target), &relative, &text_refused);
                    if (text_refused)
                    {
                        return _destination_room_refused(who, path, "the room to read a link was refused", refused); // never read as no link
                    }
                    relative = relative || _windows_root_length(target) == 0;
                }
#else
                struct stat status;
                if (::lstat(candidate, &status) != 0)
                {
                    if (errno != ENOENT && errno != ENOTDIR)
                    {
                        return _destination_refused(who, path, strerror(errno));
                    }
                    missing = true;
                }
                else if (S_ISLNK(status.st_mode))
                {
                    ssize_t length = ::readlink(candidate, target, sizeof(target) - 1);
                    if (length < 0)
                    {
                        return _destination_refused(who, path, strerror(errno));
                    }
                    target[length] = 0;
                    link = true;
                    relative = target[0] != '/';
                }
#endif
                if (missing)
                {
                    if (name_length + 2 >= sizeof(rest))
                    {
                        return _destination_refused(who, path, "too long");
                    }
                    rest[0] = '/'; // every name past what exists comes with its separator
                    memcpy(rest + 1, name, name_length);
                    rest_length = name_length + 1;
                    rest[rest_length] = 0;
                    continue;
                }
                if (!link)
                {
                    memcpy(resolved, candidate, strlen(candidate) + 1);
                    resolved_length = strlen(resolved);
                    continue;
                }
                if (++hops > LINK_HOPS)
                {
                    return _destination_refused(who, path, "a loop of symbolic links");
                }
                // The link's text, then what was left after it: a relative one from the link's own directory, which
                // is what exists so far; an absolute one from its root.
                char spliced[MAXIMUM_PATH];
#if defined(_WIN32)
                size_t target_root = relative ? 0 : _windows_root_length(target);
#else
                size_t target_root = 0;
#endif
                if (snprintf(spliced, sizeof(spliced), "%s/%s", target + target_root, remaining + at) >= (int)sizeof(spliced))
                {
                    return _destination_refused(who, path, "too long");
                }
                if (!relative)
                {
                    memcpy(resolved, target, target_root);
                    resolved[target_root] = 0;
                    resolved_length = target_root;
                }
                memcpy(remaining, spliced, strlen(spliced) + 1);
                at = 0;
            }
            // What exists, canonical - gone since the hand found it, as the hand found it - then the rest, each name of
            // which brings its own separator: the root's own is not doubled.
            // A refused room is a failure, never the spelling as written in place of the disk's,
            // and never true with no destination.
            bool canonical_refused = false;
            char *existing = resolved_length ? _canonical_path(allocator_temporary(), resolved, &canonical_refused) : nullptr;
            if (canonical_refused)
            {
                return _destination_room_refused(who, path, "the room for its canonical spelling was refused", refused);
            }
            const char *named = existing ? existing : (resolved_length ? resolved : "/");
            size_t named_length = strlen(named);
            size_t joined_length = rest_length && named[named_length - 1] == '/' ? named_length - 1 : named_length;
            char *joined = string_format(allocator, "%.*s%s", (int)joined_length, named, rest);
            if (!joined)
            {
                return _destination_room_refused(who, path, "the room for where it leads was refused", refused);
            }
            *existing_length = named_length;
            *destination = joined;
            return true;
        }

        bool make_directory(const char *path)
        {
            if (!SDL_CreateDirectory(path))
            {
                set_error("filesystem::make_directory(%s): %s", path, SDL_GetError());
                return false;
            }
            return true;
        }

        bool remove(const char *path)
        {
            const char *named = path;
            path = _without_trailing_separators(path, "filesystem::remove"); // `link/` is removed as `link`: the link, where the OS would remove the directory behind it
            if (named && !path)
            {
                return false; // the room for the name was refused, said: nothing removed
            }
            if (!SDL_RemovePath(path))
            {
                set_error("filesystem::remove(%s): %s", path, SDL_GetError());
                return false;
            }
            return true;
        }

        struct remove_context_t
        {
            bool ok;
        };

        static SDL_EnumerationResult SDLCALL _remove_entry(void *user_data, const char *directory, const char *name)
        {
            remove_context_t *context = (remove_context_t *)user_data;
            char child[MAXIMUM_PATH];
            if (!_join_into(child, sizeof(child), directory, name))
            {
                context->ok = false;
                return SDL_ENUM_FAILURE;
            }
            if (!remove_recursive(child))
            {
                context->ok = false;
            }
            return SDL_ENUM_CONTINUE;
        }

        // **A link is removed as itself.** `info` follows one, so where this did not ask, a link to a
        // directory was a directory: it was listed through and emptied, wherever it led - files
        // outside the tree that was named, gone - and a link to nothing was "not there", left
        // where it stood, its directory then never empty. A link named
        // with a trailing separator is a link all the same: this asks `is_symbolic_link` and acts
        // through `remove`, each of which takes the separator off, so there is none to take off
        // here - and a directory named with one is, to `info` and the listing, that directory.
        bool remove_recursive(const char *path)
        {
            if (is_symbolic_link(path))
            {
                return remove(path);
            }
            path_info_t path_info;
            if (!info(path, &path_info) || path_info.kind == path_kind_t::none)
            {
                return true;
            }
            if (path_info.kind == path_kind_t::directory)
            {
                remove_context_t context = {true};
                if (!SDL_EnumerateDirectory(path, _remove_entry, &context) || !context.ok)
                {
                    set_error("filesystem::remove_recursive(%s): %s", path, SDL_GetError());
                    return false;
                }
            }
            return remove(path);
        }

        bool rename(const char *from, const char *to)
        {
            if (!SDL_RenamePath(from, to))
            {
                set_error("filesystem::rename(%s -> %s): %s", from, to, SDL_GetError());
                return false;
            }
            return true;
        }

        // ---- the system's Trash --------------------------------------------------------------------------

        const char *_system_path_checked(const char *who, const char *path, bool root_refused, trash_cause_t *cause)
        {
            *cause = trash_cause_t::none;
            if (!path || !path[0])
            {
                set_error("%s: an empty path names nothing", who);
                *cause = trash_cause_t::invalid;
                return nullptr;
            }
            size_t length = strnlen(path, MAXIMUM_PATH);
            if (length >= MAXIMUM_PATH)
            {
                set_error("%s: the path is %u bytes or more, past what a path may have", who, MAXIMUM_PATH);
                *cause = trash_cause_t::too_long;
                return nullptr;
            }
#if defined(_WIN32)
            // `C:name` and `\name` lean on a current directory: a drive with its separator, or `\\` (a share, or `\\?\`).
            bool drive = (path[0] >= 'a' && path[0] <= 'z') || (path[0] >= 'A' && path[0] <= 'Z');
            bool absolute = (length >= 3 && drive && path[1] == ':' && _is_os_separator(path[2])) || (length >= 2 && _is_os_separator(path[0]) && _is_os_separator(path[1]));
#else
            bool absolute = path[0] == '/';
#endif
            if (!absolute)
            {
                set_error("%s: a relative path leans on a current directory: refused", who);
                *cause = trash_cause_t::invalid;
                return nullptr;
            }
            const char *named = _without_trailing_separators(path, who);
            if (!named)
            {
                *cause = trash_cause_t::other; // the room for the name was refused, said
                return nullptr;
            }
            size_t named_length = strlen(named);
#if defined(_WIN32)
            bool root = named_length == 3 && named[1] == ':';
#else
            bool root = named_length == 1;
#endif
            if (root_refused && root)
            {
                set_error("%s: the root is not a thing to move: refused", who);
                *cause = trash_cause_t::invalid;
                return nullptr;
            }
#if defined(_WIN32)
            // **Written and not compiled on the machine this is developed on.** GetFileAttributesW answers about the name
            // itself: a link's own attributes, never its target's.
            wchar_t *wide = _save_wide(named);
            if (!wide)
            {
                set_error("%s: the path is not UTF-8, or the room for its wide spelling was refused", who);
                *cause = trash_cause_t::other;
                return nullptr;
            }
            if (GetFileAttributesW(wide) == INVALID_FILE_ATTRIBUTES)
            {
                DWORD failure = GetLastError();
                bool gone = failure == ERROR_FILE_NOT_FOUND || failure == ERROR_PATH_NOT_FOUND;
                if (gone)
                {
                    set_error("%s: nothing is there", who);
                }
                else
                {
                    set_error("%s: it could not be asked about (error %lu)", who, (unsigned long)failure);
                }
                *cause = gone ? trash_cause_t::missing : failure == ERROR_ACCESS_DENIED ? trash_cause_t::permission
                                                                                        : trash_cause_t::other;
                return nullptr;
            }
#else
            struct stat status;
            if (::lstat(named, &status) != 0)
            {
                int failure = errno;
                bool gone = failure == ENOENT || failure == ENOTDIR;
                if (gone)
                {
                    set_error("%s: nothing is there", who);
                }
                else
                {
                    set_error("%s: it could not be asked about: %s", who, strerror(failure));
                }
                *cause = gone ? trash_cause_t::missing : failure == EACCES ? trash_cause_t::permission
                                                                           : trash_cause_t::other;
                return nullptr;
            }
#endif
            return named;
        }

#if defined(__linux__)
        // ---- the Trash, Linux: the freedesktop.org Trash specification (1.0) -------------------------------------
        // **Written and not compiled on the machine this is developed on.** An item on the home's volume goes to the home
        // trash, `$XDG_DATA_HOME/Trash` (or `~/.local/share/Trash`), made where missing. An item on another volume goes to
        // that volume's `$topdir/.Trash/$uid` where `.Trash` is a directory, not a link, with its sticky bit - the checks
        // the specification makes a MUST - else to `$topdir/.Trash-$uid`, each made owner-only where missing and used only
        // when it is a directory of this user's and not a link. The `.trashinfo` file is made first, exclusively, under a
        // name free in `info/` and `files/`; then the item is renamed into `files/` with RENAME_NOREPLACE, so nothing
        // already there is ever replaced; a rename that fails takes the info file back. Never a copy and never a delete:
        // where no trash on the item's own volume can be had, false and `no_trash`.

        constexpr uint32_t TRASH_NAME_TRIES = 1000; // `name`, `name.2` ... `name.1000`: past it, refused as `other`

        // `text` percent-encoded as Path= wants (RFC 2396's escaping): every byte but the unreserved ones and '/' as %XX.
        // False where it does not fit `capacity`.
        static bool _trash_escaped(char *out, size_t capacity, const char *text)
        {
            static const char HEX[] = "0123456789ABCDEF";
            size_t at = 0;
            for (const unsigned char *byte = (const unsigned char *)text; *byte; byte++)
            {
                bool plain = (*byte >= 'a' && *byte <= 'z') || (*byte >= 'A' && *byte <= 'Z') || (*byte >= '0' && *byte <= '9') || *byte == '-' || *byte == '_' || *byte == '.' || *byte == '~' || *byte == '/';
                if (at + (plain ? 1 : 3) >= capacity)
                {
                    return false;
                }
                if (plain)
                {
                    out[at++] = (char)*byte;
                }
                else
                {
                    out[at++] = '%';
                    out[at++] = HEX[*byte >> 4];
                    out[at++] = HEX[*byte & 15];
                }
            }
            out[at] = 0;
            return true;
        }

        // A directory of this user's, not a link, made owner-only where missing.
        static bool _trash_directory(const char *path)
        {
            if (::mkdir(path, 0700) != 0 && errno != EEXIST)
            {
                return false;
            }
            struct stat status;
            return ::lstat(path, &status) == 0 && S_ISDIR(status.st_mode) && status.st_uid == ::getuid();
        }

        // A trash directory with its `files` and `info`, each checked as above.
        static bool _trash_prepared(const char *trash)
        {
            char files[MAXIMUM_PATH];
            char info[MAXIMUM_PATH];
            if (snprintf(files, sizeof(files), "%s/files", trash) >= (int)sizeof(files) || snprintf(info, sizeof(info), "%s/info", trash) >= (int)sizeof(info))
            {
                return false;
            }
            return _trash_directory(trash) && _trash_directory(files) && _trash_directory(info);
        }

        static bool _linux_move_to_trash(const char *path, trash_cause_t *cause)
        {
            const char *who = "filesystem::move_to_trash";
            struct stat item;
            if (::lstat(path, &item) != 0)
            {
                set_error("%s: nothing is there", who);
                *cause = trash_cause_t::missing;
                return false;
            }
            // The item's own name kept, its folder canonical: a link at the last name is trashed as itself, and the
            // folder is where the item is on the disk, which decides its volume and its Path=.
            const char *separator = strrchr(path, '/');
            const char *name = separator + 1;
            char parent[MAXIMUM_PATH];
            size_t parent_length = separator == path ? 1 : (size_t)(separator - path);
            memcpy(parent, path, parent_length);
            parent[parent_length] = 0;
            char parent_real[PATH_MAX];
            if (!::realpath(parent, parent_real))
            {
                set_error("%s: the folder that holds it could not be read: %s", who, strerror(errno));
                *cause = trash_cause_t::other;
                return false;
            }
            char original[MAXIMUM_PATH];
            if (snprintf(original, sizeof(original), "%s/%s", strcmp(parent_real, "/") == 0 ? "" : parent_real, name) >= (int)sizeof(original))
            {
                set_error("%s: the path is too long once its folder is spelled out", who);
                *cause = trash_cause_t::too_long;
                return false;
            }
            struct stat folder;
            if (::stat(parent_real, &folder) != 0 || folder.st_dev != item.st_dev)
            {
                set_error("%s: a volume's own root is not moved to the Trash", who);
                *cause = trash_cause_t::no_trash;
                return false;
            }

            char trash[MAXIMUM_PATH] = {};
            const char *topdir = nullptr; // the volume's root for a volume's trash; null for the home trash (Path= absolute)
            char topdir_text[MAXIMUM_PATH];
            const char *data_home = ::getenv("XDG_DATA_HOME");
            const char *home = ::getenv("HOME");
            const char *home_base = data_home && data_home[0] == '/' ? data_home : home && home[0] == '/' ? home
                                                                                                          : nullptr;
            struct stat home_status;
            bool home_volume = home_base && ::stat(home_base, &home_status) == 0 && home_status.st_dev == item.st_dev;
            if (home_volume)
            {
                int written = home_base == data_home ? snprintf(trash, sizeof(trash), "%s/Trash", data_home) : snprintf(trash, sizeof(trash), "%s/.local/share/Trash", home);
                if (written >= (int)sizeof(trash) || !make_directory(trash) || !_trash_prepared(trash))
                {
                    set_error("%s: the home trash could not be made or is not this user's folder", who);
                    *cause = trash_cause_t::no_trash;
                    return false;
                }
            }
            else
            {
                // The volume's root: the highest folder above the item still on its device. `parent_real` is canonical:
                // no trailing separator, no `.` or `..`, no link.
                size_t top_length = strlen(parent_real);
                memcpy(topdir_text, parent_real, top_length + 1);
                while (top_length > 1)
                {
                    size_t above_length = top_length;
                    while (above_length > 0 && topdir_text[above_length - 1] != '/')
                    {
                        above_length--;
                    }
                    above_length = above_length > 1 ? above_length - 1 : 1; // "/a/b" -> "/a", "/a" -> "/"
                    char above_text[MAXIMUM_PATH];
                    memcpy(above_text, topdir_text, above_length);
                    above_text[above_length] = 0;
                    struct stat above;
                    if (::stat(above_text, &above) != 0 || above.st_dev != item.st_dev)
                    {
                        break;
                    }
                    top_length = above_length;
                    topdir_text[top_length] = 0;
                }
                topdir = topdir_text;
                const char *root = strcmp(topdir, "/") == 0 ? "" : topdir;
                char shared[MAXIMUM_PATH];
                struct stat shared_status;
                bool found = false;
                if (snprintf(shared, sizeof(shared), "%s/.Trash", root) < (int)sizeof(shared) && ::lstat(shared, &shared_status) == 0 && S_ISDIR(shared_status.st_mode) && (shared_status.st_mode & S_ISVTX))
                {
                    found = snprintf(trash, sizeof(trash), "%s/%u", shared, (unsigned)::getuid()) < (int)sizeof(trash) && _trash_prepared(trash);
                }
                if (!found)
                {
                    found = snprintf(trash, sizeof(trash), "%s/.Trash-%u", root, (unsigned)::getuid()) < (int)sizeof(trash) && _trash_prepared(trash);
                }
                if (!found)
                {
                    set_error("%s: the item's volume has no trash this user may use", who);
                    *cause = trash_cause_t::no_trash;
                    return false;
                }
            }

            // Path=: absolute for the home trash, relative to the volume's root for a volume's.
            const char *recorded = original;
            if (topdir && strcmp(topdir, "/") != 0)
            {
                recorded = original + strlen(topdir) + 1;
            }
            else if (topdir)
            {
                recorded = original + 1;
            }
            size_t escaped_capacity = strlen(recorded) * 3 + 1;
            char *escaped = allocate_array<char>(allocator_temporary(), escaped_capacity);
            if (!escaped || !_trash_escaped(escaped, escaped_capacity, recorded))
            {
                set_error("%s: the room for its recorded place was refused", who);
                *cause = trash_cause_t::other;
                return false;
            }
            time_t now = ::time(nullptr);
            struct tm local = {};
            char date[32];
            if (!::localtime_r(&now, &local) || ::strftime(date, sizeof(date), "%Y-%m-%dT%H:%M:%S", &local) == 0)
            {
                set_error("%s: the date could not be written", who);
                *cause = trash_cause_t::other;
                return false;
            }
            char *record = string_format(allocator_temporary(), "[Trash Info]\nPath=%s\nDeletionDate=%s\n", escaped, date);
            if (!record)
            {
                set_error("%s: the room for its .trashinfo was refused", who);
                *cause = trash_cause_t::other;
                return false;
            }
            size_t record_length = strlen(record);

            for (uint32_t attempt = 1; attempt <= TRASH_NAME_TRIES; attempt++)
            {
                char trashed[MAXIMUM_PATH];
                char info_path[MAXIMUM_PATH];
                char files_path[MAXIMUM_PATH];
                int named = attempt == 1 ? snprintf(trashed, sizeof(trashed), "%s", name) : snprintf(trashed, sizeof(trashed), "%s.%u", name, attempt);
                if (named >= (int)sizeof(trashed) || snprintf(info_path, sizeof(info_path), "%s/info/%s.trashinfo", trash, trashed) >= (int)sizeof(info_path) ||
                    snprintf(files_path, sizeof(files_path), "%s/files/%s", trash, trashed) >= (int)sizeof(files_path))
                {
                    set_error("%s: its place in the trash is past what a path may have", who);
                    *cause = trash_cause_t::too_long;
                    return false;
                }
                struct stat taken;
                if (::lstat(files_path, &taken) == 0)
                {
                    continue; // an item with no .trashinfo holds the name: the specification lets one be
                }
                int descriptor = ::open(info_path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
                if (descriptor < 0)
                {
                    int failure = errno;
                    if (failure == EEXIST)
                    {
                        continue;
                    }
                    set_error("%s: its .trashinfo could not be made: %s", who, strerror(failure));
                    *cause = failure == EACCES || failure == EPERM || failure == EROFS ? trash_cause_t::permission : trash_cause_t::other;
                    return false;
                }
                size_t written = 0;
                while (written < record_length)
                {
                    ssize_t wrote = ::write(descriptor, record + written, record_length - written);
                    if (wrote < 0 && errno == EINTR)
                    {
                        continue;
                    }
                    if (wrote <= 0)
                    {
                        break;
                    }
                    written += (size_t)wrote;
                }
                bool recorded_whole = written == record_length && ::fsync(descriptor) == 0;
                ::close(descriptor);
                if (!recorded_whole)
                {
                    ::unlink(info_path);
                    set_error("%s: its .trashinfo could not be written", who);
                    *cause = trash_cause_t::other;
                    return false;
                }
                // RENAME_NOREPLACE: an item that took the name in between is never replaced - the next name is tried.
                if (::syscall(SYS_renameat2, AT_FDCWD, path, AT_FDCWD, files_path, RENAME_NOREPLACE) == 0)
                {
                    return true;
                }
                int failure = errno;
                ::unlink(info_path);
                if (failure == EEXIST)
                {
                    continue;
                }
                set_error("%s: it could not be moved into the trash: %s", who, strerror(failure));
                *cause = failure == EXDEV ? trash_cause_t::no_trash : failure == EACCES || failure == EPERM || failure == EROFS ? trash_cause_t::permission
                                                                                                                                : trash_cause_t::other;
                return false;
            }
            set_error("%s: the trash already holds %u items of this name", who, TRASH_NAME_TRIES);
            *cause = trash_cause_t::other;
            return false;
        }
#endif

#if defined(_WIN32)
        // ---- the Trash, Windows: IFileOperation -----------------------------------------------------------------
        // **Written and not compiled on the machine this is developed on.** One DeleteItem with FOFX_RECYCLEONDELETE and
        // FOF_ALLOWUNDO, silent and asking nothing. **A permanent delete is refused by the progress sink**: the shell calls
        // PreDeleteItem with TSF_DELETE_RECYCLE_IF_POSSIBLE when the item goes to the Recycle Bin, and without it when it
        // would be destroyed - a volume with no Recycle Bin, an item past its size - and the sink then answers E_ABORT,
        // so nothing is deleted and the answer is `no_trash` [remembered from the shell's documentation, not run here].
        //
        // The sink is COM's binary layout written by hand, never a class, as text/system_face.cpp's analysis source is: a
        // struct whose first member is its function table, in IFileOperationProgressSink's order - IUnknown's three, then
        // the interface's sixteen. It lives on the caller's stack for the one operation, so AddRef and Release count
        // nothing.

        struct _trash_sink_table_t
        {
            HRESULT(STDMETHODCALLTYPE *query_interface)(IFileOperationProgressSink *self, REFIID id, void **object);
            ULONG(STDMETHODCALLTYPE *add_reference)(IFileOperationProgressSink *self);
            ULONG(STDMETHODCALLTYPE *release)(IFileOperationProgressSink *self);
            HRESULT(STDMETHODCALLTYPE *start_operations)(IFileOperationProgressSink *self);
            HRESULT(STDMETHODCALLTYPE *finish_operations)(IFileOperationProgressSink *self, HRESULT result);
            HRESULT(STDMETHODCALLTYPE *pre_rename_item)(IFileOperationProgressSink *self, DWORD flags, IShellItem *item, LPCWSTR new_name);
            HRESULT(STDMETHODCALLTYPE *post_rename_item)(IFileOperationProgressSink *self, DWORD flags, IShellItem *item, LPCWSTR new_name, HRESULT result, IShellItem *created);
            HRESULT(STDMETHODCALLTYPE *pre_move_item)(IFileOperationProgressSink *self, DWORD flags, IShellItem *item, IShellItem *destination, LPCWSTR new_name);
            HRESULT(STDMETHODCALLTYPE *post_move_item)(IFileOperationProgressSink *self, DWORD flags, IShellItem *item, IShellItem *destination, LPCWSTR new_name, HRESULT result, IShellItem *created);
            HRESULT(STDMETHODCALLTYPE *pre_copy_item)(IFileOperationProgressSink *self, DWORD flags, IShellItem *item, IShellItem *destination, LPCWSTR new_name);
            HRESULT(STDMETHODCALLTYPE *post_copy_item)(IFileOperationProgressSink *self, DWORD flags, IShellItem *item, IShellItem *destination, LPCWSTR new_name, HRESULT result, IShellItem *created);
            HRESULT(STDMETHODCALLTYPE *pre_delete_item)(IFileOperationProgressSink *self, DWORD flags, IShellItem *item);
            HRESULT(STDMETHODCALLTYPE *post_delete_item)(IFileOperationProgressSink *self, DWORD flags, IShellItem *item, HRESULT result, IShellItem *created);
            HRESULT(STDMETHODCALLTYPE *pre_new_item)(IFileOperationProgressSink *self, DWORD flags, IShellItem *destination, LPCWSTR new_name);
            HRESULT(STDMETHODCALLTYPE *post_new_item)(IFileOperationProgressSink *self, DWORD flags, IShellItem *destination, LPCWSTR new_name, LPCWSTR template_name, DWORD attributes, HRESULT result, IShellItem *created);
            HRESULT(STDMETHODCALLTYPE *update_progress)(IFileOperationProgressSink *self, UINT total, UINT done);
            HRESULT(STDMETHODCALLTYPE *reset_timer)(IFileOperationProgressSink *self);
            HRESULT(STDMETHODCALLTYPE *pause_timer)(IFileOperationProgressSink *self);
            HRESULT(STDMETHODCALLTYPE *resume_timer)(IFileOperationProgressSink *self);
        };

        struct _trash_sink_t
        {
            const _trash_sink_table_t *table; // at offset 0: what makes a pointer to this an interface pointer
            bool refused_destroy;             // a delete that would not recycle was answered E_ABORT
            HRESULT item_result;              // the item's own delete, as PostDeleteItem said it
        };
        static_assert(offsetof(_trash_sink_t, table) == 0, "COM's layout: the function table is the first member");

        static _trash_sink_t *_trash_sink_of(IFileOperationProgressSink *self) { return (_trash_sink_t *)self; }

        static HRESULT STDMETHODCALLTYPE _trash_sink_query_interface(IFileOperationProgressSink *self, REFIID id, void **object)
        {
            if (id == __uuidof(IFileOperationProgressSink) || id == __uuidof(IUnknown))
            {
                *object = self;
                return S_OK;
            }
            *object = nullptr;
            return E_NOINTERFACE;
        }

        // On the caller's stack for the one operation: nothing to count.
        static ULONG STDMETHODCALLTYPE _trash_sink_add_reference(IFileOperationProgressSink *self)
        {
            PYCO_UNUSED(self);
            return 1;
        }

        static ULONG STDMETHODCALLTYPE _trash_sink_release(IFileOperationProgressSink *self)
        {
            PYCO_UNUSED(self);
            return 1;
        }

        static HRESULT STDMETHODCALLTYPE _trash_sink_nothing(IFileOperationProgressSink *self)
        {
            PYCO_UNUSED(self);
            return S_OK;
        }

        static HRESULT STDMETHODCALLTYPE _trash_sink_finish(IFileOperationProgressSink *self, HRESULT result)
        {
            PYCO_UNUSED(self);
            PYCO_UNUSED(result);
            return S_OK;
        }

        static HRESULT STDMETHODCALLTYPE _trash_sink_pre_rename(IFileOperationProgressSink *self, DWORD flags, IShellItem *item, LPCWSTR new_name)
        {
            PYCO_UNUSED(self);
            PYCO_UNUSED(flags);
            PYCO_UNUSED(item);
            PYCO_UNUSED(new_name);
            return S_OK;
        }

        static HRESULT STDMETHODCALLTYPE _trash_sink_post_rename(IFileOperationProgressSink *self, DWORD flags, IShellItem *item, LPCWSTR new_name, HRESULT result, IShellItem *created)
        {
            PYCO_UNUSED(self);
            PYCO_UNUSED(flags);
            PYCO_UNUSED(item);
            PYCO_UNUSED(new_name);
            PYCO_UNUSED(result);
            PYCO_UNUSED(created);
            return S_OK;
        }

        // A move's and a copy's: the same shape, nothing asked of either.
        static HRESULT STDMETHODCALLTYPE _trash_sink_pre_transfer(IFileOperationProgressSink *self, DWORD flags, IShellItem *item, IShellItem *destination, LPCWSTR new_name)
        {
            PYCO_UNUSED(self);
            PYCO_UNUSED(flags);
            PYCO_UNUSED(item);
            PYCO_UNUSED(destination);
            PYCO_UNUSED(new_name);
            return S_OK;
        }

        static HRESULT STDMETHODCALLTYPE _trash_sink_post_transfer(IFileOperationProgressSink *self, DWORD flags, IShellItem *item, IShellItem *destination, LPCWSTR new_name, HRESULT result, IShellItem *created)
        {
            PYCO_UNUSED(self);
            PYCO_UNUSED(flags);
            PYCO_UNUSED(item);
            PYCO_UNUSED(destination);
            PYCO_UNUSED(new_name);
            PYCO_UNUSED(result);
            PYCO_UNUSED(created);
            return S_OK;
        }

        // **The one answer that matters**: a delete the shell will not recycle is stopped before anything is destroyed.
        static HRESULT STDMETHODCALLTYPE _trash_sink_pre_delete(IFileOperationProgressSink *self, DWORD flags, IShellItem *item)
        {
            PYCO_UNUSED(item);
            if (!(flags & TSF_DELETE_RECYCLE_IF_POSSIBLE))
            {
                _trash_sink_of(self)->refused_destroy = true;
                return E_ABORT;
            }
            return S_OK;
        }

        static HRESULT STDMETHODCALLTYPE _trash_sink_post_delete(IFileOperationProgressSink *self, DWORD flags, IShellItem *item, HRESULT result, IShellItem *created)
        {
            PYCO_UNUSED(flags);
            PYCO_UNUSED(item);
            PYCO_UNUSED(created);
            if (FAILED(result))
            {
                _trash_sink_of(self)->item_result = result;
            }
            return S_OK;
        }

        static HRESULT STDMETHODCALLTYPE _trash_sink_pre_new(IFileOperationProgressSink *self, DWORD flags, IShellItem *destination, LPCWSTR new_name)
        {
            PYCO_UNUSED(self);
            PYCO_UNUSED(flags);
            PYCO_UNUSED(destination);
            PYCO_UNUSED(new_name);
            return S_OK;
        }

        static HRESULT STDMETHODCALLTYPE _trash_sink_post_new(IFileOperationProgressSink *self, DWORD flags, IShellItem *destination, LPCWSTR new_name, LPCWSTR template_name, DWORD attributes, HRESULT result, IShellItem *created)
        {
            PYCO_UNUSED(self);
            PYCO_UNUSED(flags);
            PYCO_UNUSED(destination);
            PYCO_UNUSED(new_name);
            PYCO_UNUSED(template_name);
            PYCO_UNUSED(attributes);
            PYCO_UNUSED(result);
            PYCO_UNUSED(created);
            return S_OK;
        }

        static HRESULT STDMETHODCALLTYPE _trash_sink_progress(IFileOperationProgressSink *self, UINT total, UINT done)
        {
            PYCO_UNUSED(self);
            PYCO_UNUSED(total);
            PYCO_UNUSED(done);
            return S_OK;
        }

        static const _trash_sink_table_t _TRASH_SINK_TABLE = {
            _trash_sink_query_interface, _trash_sink_add_reference, _trash_sink_release, _trash_sink_nothing, _trash_sink_finish,
            _trash_sink_pre_rename, _trash_sink_post_rename, _trash_sink_pre_transfer, _trash_sink_post_transfer, _trash_sink_pre_transfer,
            _trash_sink_post_transfer, _trash_sink_pre_delete, _trash_sink_post_delete, _trash_sink_pre_new, _trash_sink_post_new,
            _trash_sink_progress, _trash_sink_nothing, _trash_sink_nothing, _trash_sink_nothing};

        static bool _windows_move_to_trash(const char *path, trash_cause_t *cause)
        {
            const char *who = "filesystem::move_to_trash";
            wchar_t *wide = _save_wide(path);
            if (!wide)
            {
                set_error("%s: the path is not UTF-8, or the room for its wide spelling was refused", who);
                *cause = trash_cause_t::other;
                return false;
            }
            // COM on this thread: one CoUninitialize for each success (S_FALSE included); RPC_E_CHANGED_MODE means the
            // caller's own COM is on this thread already, used as it is.
            HRESULT initialised = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
            bool uninitialise = SUCCEEDED(initialised);
            _trash_sink_t sink = {&_TRASH_SINK_TABLE, false, S_OK};
            IShellItem *item = nullptr;
            IFileOperation *operation = nullptr;
            DWORD cookie = 0;
            bool advised = false;
            HRESULT result = SHCreateItemFromParsingName(wide, nullptr, IID_PPV_ARGS(&item));
            if (SUCCEEDED(result))
            {
                result = CoCreateInstance(CLSID_FileOperation, nullptr, CLSCTX_ALL, IID_PPV_ARGS(&operation));
            }
            if (SUCCEEDED(result))
            {
                result = operation->SetOperationFlags(FOF_ALLOWUNDO | FOF_NOCONFIRMATION | FOF_NOERRORUI | FOF_SILENT | FOFX_RECYCLEONDELETE | FOFX_EARLYFAILURE);
            }
            if (SUCCEEDED(result))
            {
                result = operation->Advise((IFileOperationProgressSink *)&sink, &cookie);
                advised = SUCCEEDED(result);
            }
            if (SUCCEEDED(result))
            {
                result = operation->DeleteItem(item, nullptr);
            }
            if (SUCCEEDED(result))
            {
                result = operation->PerformOperations();
            }
            BOOL aborted = FALSE;
            if (operation)
            {
                operation->GetAnyOperationsAborted(&aborted);
                if (advised)
                {
                    operation->Unadvise(cookie);
                }
                operation->Release();
            }
            if (item)
            {
                item->Release();
            }
            if (uninitialise)
            {
                CoUninitialize();
            }
            if (sink.refused_destroy)
            {
                set_error("%s: its volume has no Recycle Bin that takes it; nothing was deleted", who);
                *cause = trash_cause_t::no_trash;
                return false;
            }
            HRESULT said = FAILED(result) ? result : sink.item_result;
            if (FAILED(said) || aborted)
            {
                set_error("%s: the shell refused it (0x%08lX)", who, (unsigned long)said);
                *cause = said == HRESULT_FROM_WIN32(ERROR_ACCESS_DENIED) || said == HRESULT_FROM_WIN32(ERROR_WRITE_PROTECT)     ? trash_cause_t::permission
                         : said == HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND) || said == HRESULT_FROM_WIN32(ERROR_PATH_NOT_FOUND) ? trash_cause_t::missing
                                                                                                                                : trash_cause_t::other;
                return false;
            }
            return true;
        }
#endif

        bool move_to_trash(const char *path, trash_cause_t *cause)
        {
            trash_cause_t ignored = trash_cause_t::none;
            trash_cause_t *said = cause ? cause : &ignored;
            const char *named = _system_path_checked("filesystem::move_to_trash", path, true, said);
            if (!named)
            {
                return false;
            }
#if defined(__APPLE__)
            return _apple_move_to_trash(named, said);
#elif defined(_WIN32)
            return _windows_move_to_trash(named, said);
#elif defined(__linux__)
            return _linux_move_to_trash(named, said);
#else
            set_error("filesystem::move_to_trash: pyco base knows no Trash on this system; nothing was moved");
            *said = trash_cause_t::no_trash;
            return false;
#endif
        }

        // `copy` and `move` are a transfer's (transfer.cpp).

        struct list_context_t
        {
            allocator_t *allocator;
            list_t<entry_t> *entries;
            bool refused; // a name's room or the list's was refused: the enumeration stopped there
        };

        static void _fill_entry(entry_t *entry, const char *full_path)
        {
            path_info_t path_info;
            if (info(full_path, &path_info))
            {
                entry->kind = path_info.kind;
                entry->size = path_info.size;
                entry->modified_time = path_info.modified_time;
            }
        }

        static SDL_EnumerationResult SDLCALL _list_entry(void *user_data, const char *directory, const char *name)
        {
            list_context_t *context = (list_context_t *)user_data;
            entry_t entry = {};
            char *held = string_duplicate(context->allocator, name);
            entry.name = string(held);
            char full_path[MAXIMUM_PATH];
            if (held && _join_into(full_path, sizeof(full_path), directory, name))
            {
                _fill_entry(&entry, full_path);
            }
            if (!held || !list_push(context->entries, entry))
            {
                pyco::free(context->allocator, held, entry.name.length + 1);
                context->refused = true;
                return SDL_ENUM_FAILURE; // a listing short by an entry is a wrong one: none is answered
            }
            return SDL_ENUM_CONTINUE;
        }

        static int _entry_compare(const void *first, const void *second)
        {
            const entry_t *a = (const entry_t *)first;
            const entry_t *b = (const entry_t *)second;
            uint32_t length = a->name.length < b->name.length ? a->name.length : b->name.length;
            int order = memcmp(a->name.data, b->name.data, length);
            if (order != 0)
            {
                return order;
            }
            return a->name.length < b->name.length ? -1 : (a->name.length > b->name.length ? 1 : 0);
        }

        // **A listing is built aside and swapped in**: a refused room, or any
        // failure, leaves the caller's list as it was - its entries, its array and its allocator - and
        // a listing is answered whole or not at all. Swapped in, it takes the place of the old array,
        // whose names stay the caller's to free as they always were (`free_entries`).
        static void _entries_take(list_t<entry_t> *entries, list_t<entry_t> *built)
        {
            if (built->length > 1)
            {
                qsort(built->data, built->length, sizeof(entry_t), _entry_compare);
            }
            list_free(entries);
            *entries = *built;
        }

        bool list(allocator_t *allocator, const char *path, list_t<entry_t> *entries)
        {
            list_t<entry_t> built = {};
            list_init(&built, entries->allocator ? entries->allocator : allocator);
            list_context_t context = {allocator, &built, false};
            if (!SDL_EnumerateDirectory(path, _list_entry, &context))
            {
                if (context.refused)
                {
                    set_error("filesystem::list(%s): the room for its entries was refused", path);
                }
                else
                {
                    set_error("filesystem::list(%s): %s", path, SDL_GetError());
                }
                free_entries(allocator, &built);
                return false;
            }
            _entries_take(entries, &built);
            return true;
        }

        bool glob(allocator_t *allocator, const char *path, const char *pattern, list_t<entry_t> *entries, bool case_insensitive)
        {
            int count = 0;
            char **names = SDL_GlobDirectory(path, pattern, case_insensitive ? SDL_GLOB_CASEINSENSITIVE : 0, &count);
            if (!names)
            {
                set_error("filesystem::glob(%s, %s): %s", path, pattern ? pattern : "", SDL_GetError());
                return false;
            }
            list_t<entry_t> built = {};
            list_init(&built, entries->allocator ? entries->allocator : allocator);
            bool held = count == 0 || list_reserve(&built, (uint32_t)count); // every entry's room had before the first name
            for (int name_index = 0; held && name_index < count; name_index++)
            {
                entry_t entry = {};
                char *name = _copy_sdl_path(allocator, names[name_index], false);
                held = name != nullptr;
                entry.name = string(name);
                char full_path[MAXIMUM_PATH];
                if (held && _join_into(full_path, sizeof(full_path), path, name))
                {
                    _fill_entry(&entry, full_path);
                }
                if (held)
                {
                    list_push(&built, entry); // into the room reserved above: never refused
                }
            }
            SDL_free(names);
            if (!held)
            {
                set_error("filesystem::glob(%s, %s): the room for its entries was refused", path, pattern ? pattern : "");
                free_entries(allocator, &built);
                return false;
            }
            _entries_take(entries, &built);
            return true;
        }

        void free_entries(allocator_t *allocator, list_t<entry_t> *entries)
        {
            PYCO_ASSERT(entries);
            for (uint32_t index = 0; index < entries->length; ++index)
            {
                pyco::free(allocator, (void *)entries->data[index].name.data, (size_t)entries->data[index].name.length + 1);
            }
            list_free(entries);
        }

        // ---- well-known directories ---------------------------------------------------------

        static char g_base_path[MAXIMUM_PATH];

        const char *base_path()
        {
            if (!g_base_path[0])
            {
                const char *sdl_path = SDL_GetBasePath();
                snprintf(g_base_path, sizeof(g_base_path), "%s", sdl_path ? sdl_path : "./");
#if defined(_WIN32)
                _normalize_separators(g_base_path); // Windows' '\\' made '/'; elsewhere the path as SDL gave it
#endif
            }
            return g_base_path;
        }

        char *preferences_path(allocator_t *allocator, const char *organisation, const char *application)
        {
            char *sdl_path = SDL_GetPrefPath(organisation, application);
            if (!sdl_path)
            {
                set_error("filesystem::preferences_path(%s, %s): %s", organisation, application, SDL_GetError());
                return nullptr;
            }
            // **The promise is a directory**, and SDL's is a path: its Cocoa backend makes each
            // directory of it with mkdir and never asks whether one took (SDL_sysfilesystem.m), so
            // a file where a directory of the path goes, or a home read-only or full, is answered
            // with a path that is no directory - and every app keeps its state under it.
            path_info_t found = {};
            if (!info(sdl_path, &found) || found.kind != path_kind_t::directory)
            {
                set_error("filesystem::preferences_path(%s, %s): %s is not a directory and could not be made one", organisation, application, sdl_path);
                SDL_free(sdl_path);
                return nullptr;
            }
            char *copy = _copy_sdl_path(allocator, sdl_path, true);
            if (!copy)
            {
                set_error("filesystem::preferences_path(%s, %s): the room for its path was refused", organisation, application);
            }
            return copy;
        }

        char *current_directory(allocator_t *allocator)
        {
            char *sdl_path = SDL_GetCurrentDirectory();
            if (!sdl_path)
            {
                set_error("filesystem::current_directory: %s", SDL_GetError());
                return nullptr;
            }
            char *copy = _copy_sdl_path(allocator, sdl_path, true);
            if (!copy)
            {
                set_error("filesystem::current_directory: the room for its path was refused");
            }
            return copy;
        }

        char *user_folder(allocator_t *allocator, folder_t folder)
        {
            const char *sdl_path = SDL_GetUserFolder((SDL_Folder)folder);
            if (!sdl_path)
            {
                set_error("filesystem::user_folder(%u): %s", (uint32_t)folder, SDL_GetError());
                return nullptr;
            }
            char *copy = _copy_sdl_path(allocator, sdl_path, false);
            if (!copy)
            {
                set_error("filesystem::user_folder(%u): the room for its path was refused", (uint32_t)folder);
            }
            return copy;
        }

        // ---- path strings -------------------------------------------------------------------

        static uint32_t _last_separator(string_t path)
        {
            for (uint32_t position = path.length; position > 0; position--)
            {
                if (_is_os_separator(path.data[position - 1]))
                {
                    return position - 1;
                }
            }
            return UINT32_MAX;
        }

        string_t path_file_name(string_t path)
        {
            uint32_t separator = _last_separator(path);
            if (separator == UINT32_MAX)
            {
                return path;
            }
            return {path.data + separator + 1, path.length - separator - 1};
        }

        string_t path_extension(string_t path)
        {
            string_t name = path_file_name(path);
            for (uint32_t position = name.length; position > 1; position--) // a leading '.' is not an extension
            {
                if (name.data[position - 1] == '.')
                {
                    return {name.data + position - 1, name.length - position + 1};
                }
            }
            return {name.data + name.length, 0};
        }

        string_t path_stem(string_t path)
        {
            string_t name = path_file_name(path);
            string_t extension = path_extension(path);
            return {name.data, name.length - extension.length};
        }

        string_t path_directory(string_t path)
        {
            uint32_t separator = _last_separator(path);
            if (separator == UINT32_MAX)
            {
                return {path.data, 0};
            }
            if (separator == 0)
            {
                return {path.data, 1}; // "/file" -> "/"
            }
            return {path.data, separator};
        }

        bool path_is_absolute(string_t path)
        {
            if (path.length == 0)
            {
                return false;
            }
            if (_is_os_separator(path.data[0]))
            {
                return true;
            }
#if defined(_WIN32)
            return path.length >= 2 && path.data[1] == ':' && ((path.data[0] >= 'a' && path.data[0] <= 'z') || (path.data[0] >= 'A' && path.data[0] <= 'Z')); // a drive
#else
            return false; // `c:notes` is a name: a drive is Windows' alone
#endif
        }

        // A path string's room refused: null, and said under the function's name.
        static char *_path_refused(const char *who, size_t bytes)
        {
            set_error("filesystem::%s: the room for %zu bytes was refused", who, bytes);
            return nullptr;
        }

        char *path_join(allocator_t *allocator, string_t first, string_t second)
        {
            char *joined = nullptr;
            if (path_is_absolute(second) || first.length == 0)
            {
                joined = string_format(allocator, "%.*s", (int)second.length, second.data);
            }
            else if (second.length == 0)
            {
                joined = string_format(allocator, "%.*s", (int)first.length, first.data);
            }
            else
            {
                bool has_separator = _is_os_separator(first.data[first.length - 1]);
                joined = string_format(allocator, "%.*s%s%.*s", (int)first.length, first.data, has_separator ? "" : "/", (int)second.length, second.data);
            }
            return joined ? joined : _path_refused("path_join", (size_t)first.length + second.length + 2);
        }

        char *path_normalize(allocator_t *allocator, string_t path)
        {
            // Work on a copy with '/' separators, then rebuild it segment by segment - both blocks had
            // before either is written.
            char *scratch = (char *)allocate(allocator, (size_t)path.length + 2, 1);
            char *out = (char *)allocate(allocator, (size_t)path.length + 2, 1);
            if (!scratch || !out)
            {
                pyco::free(allocator, scratch, (size_t)path.length + 2);
                pyco::free(allocator, out, (size_t)path.length + 2);
                return _path_refused("path_normalize", (size_t)path.length + 2);
            }
            memcpy(scratch, path.data, path.length);
            scratch[path.length] = 0;
#if defined(_WIN32)
            _normalize_separators(scratch); // a separator the platform's: '\\' a byte of a name elsewhere
#endif

            uint32_t out_length = 0;
            uint32_t root_length = 0; // bytes of `out` that '..' may never pop
            uint32_t cursor = 0;
            if (path.length >= 2 && scratch[1] == ':' && path_is_absolute({scratch, path.length}))
            {
                out[out_length++] = scratch[0];
                out[out_length++] = ':';
                cursor = 2;
                if (scratch[2] == '/')
                {
                    out[out_length++] = '/';
                    cursor = 3;
                }
                root_length = out_length;
            }
            else if (scratch[0] == '/')
            {
                out[out_length++] = '/';
                root_length = 1;
                cursor = 1;
            }

            while (cursor < path.length)
            {
                uint32_t segment_start = cursor;
                while (cursor < path.length && scratch[cursor] != '/')
                {
                    cursor++;
                }
                uint32_t segment_length = cursor - segment_start;
                cursor++; // skip the separator
                if (segment_length == 0 || (segment_length == 1 && scratch[segment_start] == '.'))
                {
                    continue;
                }
                bool is_parent = segment_length == 2 && scratch[segment_start] == '.' && scratch[segment_start + 1] == '.';
                if (is_parent)
                {
                    // Pop the previous segment unless it is the root or itself a '..'.
                    uint32_t previous_end = out_length;
                    if (previous_end > root_length && out[previous_end - 1] == '/')
                    {
                        previous_end--;
                    }
                    uint32_t previous_start = previous_end;
                    while (previous_start > root_length && out[previous_start - 1] != '/')
                    {
                        previous_start--;
                    }
                    bool previous_is_parent = previous_end - previous_start == 2 && out[previous_start] == '.' && out[previous_start + 1] == '.';
                    if (previous_end > root_length && !previous_is_parent)
                    {
                        out_length = previous_start > root_length ? previous_start - 1 : previous_start; // and its separator
                        continue;
                    }
                    if (root_length > 0)
                    {
                        continue; // '..' past an absolute root is dropped
                    }
                }
                if (out_length > root_length)
                {
                    out[out_length++] = '/';
                }
                memcpy(out + out_length, scratch + segment_start, segment_length);
                out_length += segment_length;
            }
            if (out_length == 0)
            {
                out[out_length++] = '.';
            }
            out[out_length] = 0;
            pyco::free(allocator, scratch, (size_t)path.length + 2);
            return out;
        }

        char *path_with_extension(allocator_t *allocator, string_t path, string_t extension)
        {
            string_t old_extension = path_extension(path);
            uint32_t base_length = path.length - old_extension.length;
            bool has_dot = extension.length > 0 && extension.data[0] == '.';
            char *made = extension.length == 0 ? string_format(allocator, "%.*s", (int)base_length, path.data)
                                               : string_format(allocator, "%.*s%s%.*s", (int)base_length, path.data, has_dot ? "" : ".", (int)extension.length, extension.data);
            return made ? made : _path_refused("path_with_extension", (size_t)base_length + extension.length + 2);
        }

        static bool _equals_ignore_case(string_t first, string_t second)
        {
            if (first.length != second.length)
            {
                return false;
            }
            for (uint32_t position = 0; position < first.length; position++)
            {
                char a = first.data[position], b = second.data[position];
                if (a >= 'A' && a <= 'Z')
                {
                    a = (char)(a - 'A' + 'a');
                }
                if (b >= 'A' && b <= 'Z')
                {
                    b = (char)(b - 'A' + 'a');
                }
                if (a != b)
                {
                    return false;
                }
            }
            return true;
        }

        bool path_has_extension(string_t path, const char *extensions)
        {
            if (!extensions || !extensions[0])
            {
                return true;
            }
            string_t extension = path_extension(path);
            if (extension.length > 0)
            {
                extension = {extension.data + 1, extension.length - 1}; // drop the dot
            }
            const char *cursor = extensions;
            while (*cursor)
            {
                const char *end = cursor;
                while (*end && *end != ';' && *end != ',')
                {
                    end++;
                }
                string_t candidate = {cursor, (uint32_t)(end - cursor)};
                if (candidate.length > 0 && candidate.data[0] == '.')
                {
                    candidate = {candidate.data + 1, candidate.length - 1};
                }
                if (_equals_ignore_case(candidate, extension))
                {
                    return true;
                }
                cursor = *end ? end + 1 : end;
            }
            return false;
        }

        // ---- files as a format ------------------------------------------------------------------
        // text/uri-list (RFC 2483) of file: URIs (RFC 8089), both ways: what every OS drag and every
        // browser carries files as (application::FORMAT_FILES).

        // A path's separator in a URI's eyes: '/', and on Windows '\' too. Elsewhere '\' is a byte
        // of a name like any other, so it is percent-encoded rather than turned into a separator.
        static bool _uri_separator(char character)
        {
#if defined(_WIN32)
            return character == '/' || character == '\\';
#else
            return character == '/';
#endif
        }

#if defined(_WIN32)
        static bool _is_drive_letter(const char *text, size_t length)
        {
            return length >= 2 && ((text[0] >= 'a' && text[0] <= 'z') || (text[0] >= 'A' && text[0] <= 'Z')) && text[1] == ':';
        }
#endif

        // RFC 3986's unreserved set: the bytes a path is written as themselves.
        static bool _uri_unreserved(uint8_t byte)
        {
            return (byte >= 'a' && byte <= 'z') || (byte >= 'A' && byte <= 'Z') || (byte >= '0' && byte <= '9') || byte == '-' || byte == '.' || byte == '_' || byte == '~';
        }

        // A path as a file: URI into `out` - or, with `out` null, only measured - so file_uri and
        // uri_list_from_paths are one encoding and cannot disagree. Its length without a
        // terminator; -1 for a path that is not absolute, since a URI names no current directory.
        static int64_t _write_file_uri(const char *path, char *out)
        {
            size_t length = path ? strlen(path) : 0;
#if defined(_WIN32)
            bool drive = _is_drive_letter(path, length) && length > 2 && _uri_separator(path[2]);
            bool absolute = drive || (length > 0 && _uri_separator(path[0]));
#else
            bool drive = false; // "C:" is a name here, and its ':' is encoded like any other
            bool absolute = length > 0 && path[0] == '/';
#endif
            if (!absolute)
            {
                return -1;
            }
            static const char HEX[] = "0123456789ABCDEF";
            const char *scheme = drive ? "file:///" : "file://"; // a drive letter is the path's first segment: file:///C:/...
            size_t written = 0;
            for (const char *character = scheme; *character; character++)
            {
                if (out)
                {
                    out[written] = *character;
                }
                written++;
            }
            for (size_t index = 0; index < length; index++)
            {
                uint8_t byte = (uint8_t)path[index];
                bool literal = _uri_unreserved(byte) || (drive && index == 1); // a drive letter's ':' stays as it is
                if (_uri_separator((char)byte))
                {
                    if (out)
                    {
                        out[written] = '/';
                    }
                    written++;
                }
                else if (literal)
                {
                    if (out)
                    {
                        out[written] = (char)byte;
                    }
                    written++;
                }
                else
                {
                    if (out)
                    {
                        out[written] = '%';
                        out[written + 1] = HEX[byte >> 4];
                        out[written + 2] = HEX[byte & 15];
                    }
                    written += 3;
                }
            }
            return (int64_t)written;
        }

        bool file_uri(const char *path, char *out, size_t capacity)
        {
            if (out && capacity)
            {
                out[0] = 0;
            }
            int64_t length = _write_file_uri(path, nullptr);
            if (length < 0)
            {
                set_error("filesystem::file_uri: \"%s\" is not an absolute path, and a URI names no current directory", path ? path : "");
                return false;
            }
            if (!out || (size_t)length + 1 > capacity)
            {
                set_error("filesystem::file_uri: the URI is %lld bytes and %zu were given", (long long)length + 1, capacity);
                return false;
            }
            _write_file_uri(path, out);
            out[length] = 0;
            return true;
        }

        static int32_t _hex_value(char character)
        {
            if (character >= '0' && character <= '9')
            {
                return character - '0';
            }
            if (character >= 'a' && character <= 'f')
            {
                return character - 'a' + 10;
            }
            if (character >= 'A' && character <= 'F')
            {
                return character - 'A' + 10;
            }
            return -1;
        }

        static bool _is_line_blank(char character) { return character == ' ' || character == '\t'; }

        // A URI's path percent-decoded into `out` - or, with `out` null, only measured. Its length;
        // -1 for a malformed escape, or one that decodes to a NUL, which no path can hold. It
        // writes as it goes, so what comes before a refused escape has been written by then:
        // `_read_uri_line` measures first for that reason.
        static int64_t _decode_uri_path(const char *text, size_t length, char *out)
        {
            size_t written = 0;
            for (size_t index = 0; index < length; index++)
            {
                char byte = text[index];
                if (byte == '%')
                {
                    int32_t high = index + 2 < length ? _hex_value(text[index + 1]) : -1;
                    int32_t low = index + 2 < length ? _hex_value(text[index + 2]) : -1;
                    if (high < 0 || low < 0 || (high == 0 && low == 0))
                    {
                        return -1;
                    }
                    byte = (char)(high * 16 + low);
                    index += 2;
                }
                if (out)
                {
                    out[written] = byte;
                }
                written++;
            }
            return (int64_t)written;
        }

        // One line of a text/uri-list: the local path its file: URI names, decoded into `out` - or,
        // with `out` null, only measured. Its length; -1 for a line that names no local file: a
        // comment, another scheme, another machine, a relative reference, a malformed escape, or one
        // that decodes to a NUL, which no path can hold. **A refused line writes nothing**: the
        // caller's block is exact for the lines that name a path, so the bytes before an escape
        // refused late in a line have nowhere to go - written, they land past the end of the block
        // whenever the line is longer than the room the lines after it left, and always when it is
        // the last.
        static int64_t _read_uri_line(const char *line, size_t length, char *out)
        {
            size_t start = 0;
            while (start < length && _is_line_blank(line[start]))
            {
                start++;
            }
            while (length > start && _is_line_blank(line[length - 1]))
            {
                length--;
            }
            if (length - start < 5 || line[start] == '#' || !_equals_ignore_case({line + start, 5}, string("file:")))
            {
                return -1;
            }
            size_t at = start + 5;
            if (at + 1 < length && line[at] == '/' && line[at + 1] == '/')
            {
                // An authority: empty or "localhost" is this machine, and anything else is a file
                // on another one - not a path here.
                size_t host = at + 2;
                size_t host_end = host;
                while (host_end < length && line[host_end] != '/' && line[host_end] != '?' && line[host_end] != '#')
                {
                    host_end++;
                }
                string_t name = {line + host, (uint32_t)(host_end - host)};
                if (name.length && !_equals_ignore_case(name, string("localhost")))
                {
                    return -1;
                }
                at = host_end;
            }
            if (at >= length || line[at] != '/')
            {
                return -1; // file:relative names nothing on a disk
            }
            size_t end = at;
            while (end < length && line[end] != '?' && line[end] != '#')
            {
                end++; // a query or a fragment is no part of a path
            }
#if defined(_WIN32)
            // file:///C:/x is the path C:/x: the '/' before a drive letter only separates it from
            // the authority.
            if (_is_drive_letter(line + at + 1, end - at - 1))
            {
                at++;
            }
#endif
            int64_t decoded = _decode_uri_path(line + at, end - at, nullptr);
            if (decoded < 0 || !out)
            {
                return decoded;
            }
            return _decode_uri_path(line + at, end - at, out);
        }

        uint32_t uri_list_paths(allocator_t *allocator, const void *data, size_t size, char ***out_paths)
        {
            if (out_paths)
            {
                *out_paths = nullptr;
            }
            const char *text = (const char *)data;
            // Two walks over the same lines, measuring and then writing, so the block is exact and
            // the two cannot disagree. A line ends at CR, LF or a NUL, which also means a CR LF pair
            // leaves an empty line between them - and an empty line names nothing.
            uint32_t count = 0;
            size_t bytes = 0;
            for (uint32_t pass = 0; pass < 2; pass++)
            {
                char **paths = nullptr;
                char *strings = nullptr;
                if (pass == 1)
                {
                    if (!count || !out_paths)
                    {
                        return count; // nothing to hand over, or nowhere to put it: how many a list names is a fair question on its own
                    }
                    uint8_t *block = (uint8_t *)allocate(allocator, sizeof(char *) * count + bytes, alignof(char *));
                    if (!block)
                    {
                        set_error("filesystem::uri_list_paths: the room for %u paths (%zu bytes) was refused", count, sizeof(char *) * count + bytes);
                        return 0;
                    }
                    paths = (char **)block;
                    strings = (char *)(block + sizeof(char *) * count);
                    count = 0;
                }
                size_t line_start = 0;
                for (size_t index = 0; text && index <= size; index++)
                {
                    bool ends = index == size || text[index] == '\r' || text[index] == '\n' || text[index] == 0;
                    if (!ends)
                    {
                        continue;
                    }
                    int64_t length = _read_uri_line(text + line_start, index - line_start, strings);
                    line_start = index + 1;
                    if (length < 0)
                    {
                        continue;
                    }
                    if (pass == 0)
                    {
                        bytes += (size_t)length + 1;
                    }
                    else
                    {
                        strings[length] = 0;
                        paths[count] = strings;
                        strings += length + 1;
                    }
                    count++;
                }
                if (pass == 1)
                {
                    *out_paths = paths;
                }
            }
            return count;
        }

        bool uri_list_from_paths(allocator_t *allocator, const char *const *paths, uint32_t count, void **data, size_t *size)
        {
            *data = nullptr;
            *size = 0;
            size_t total = 0;
            for (uint32_t index = 0; index < count; index++)
            {
                int64_t length = _write_file_uri(paths[index], nullptr);
                if (length < 0)
                {
                    set_error("filesystem::uri_list_from_paths: \"%s\" is not an absolute path, and a URI names no current directory", paths[index] ? paths[index] : "");
                    return false;
                }
                total += (size_t)length + 2; // CR LF after every line, the last included
            }
            if (!total)
            {
                return true;
            }
            char *text = (char *)allocate(allocator, total + 1, 1);
            if (!text)
            {
                set_error("filesystem::uri_list_from_paths: the room for %zu bytes was refused", total + 1);
                return false;
            }
            size_t written = 0;
            for (uint32_t index = 0; index < count; index++)
            {
                written += (size_t)_write_file_uri(paths[index], text + written);
                text[written++] = '\r';
                text[written++] = '\n';
            }
            text[written] = 0;
            *data = text;
            *size = written;
            return true;
        }

        // ---- dialogs ---------------------------------------------------------------------------
        // SDL may deliver the result on another thread. Results are staged under a mutex and
        // handed to the user callback from an application hook, so callbacks always run on
        // the main thread inside application::poll().

        struct dialog_request_t
        {
            allocator_t *allocator; // what it, its filters and its answer's paths were made from (`_filesystem_allocator`)
            dialog_callback_t callback;
            void *user_data;
            SDL_DialogFileFilter filters[MAXIMUM_DIALOG_FILTERS];
            uint32_t filter_count;
            char *filter_strings; // one block holding every filter name / pattern copy
            size_t filter_strings_size;
            bool done;
            bool abandoned; // application shut down while the dialog was open
            list_t<char *> paths;
        };

        struct dialog_state_t
        {
            SDL_Mutex *mutex;
            bool hooked;
            dialog_request_t *pending[MAXIMUM_PENDING_DIALOGS];
            uint32_t pending_count;
        };

        static dialog_state_t g_dialogs;

        static void _dialog_free_paths(dialog_request_t *request)
        {
            for (uint32_t path_index = 0; path_index < request->paths.length; path_index++)
            {
                pyco::free(request->allocator, request->paths.data[path_index], strlen(request->paths.data[path_index]) + 1);
            }
            list_free(&request->paths);
        }

        static void _dialog_free_request(dialog_request_t *request)
        {
            allocator_t *allocator = request->allocator;
            _dialog_free_paths(request);
            if (request->filter_strings)
            {
                pyco::free(allocator, request->filter_strings, request->filter_strings_size);
            }
            pyco::free(allocator, request, sizeof(dialog_request_t));
        }

        static void SDLCALL _dialog_result(void *user_data, const char *const *file_list, int filter)
        {
            PYCO_UNUSED(filter);
            dialog_request_t *request = (dialog_request_t *)user_data;
            SDL_LockMutex(g_dialogs.mutex);
            if (request->abandoned)
            {
                SDL_UnlockMutex(g_dialogs.mutex);
                return; // leaked on purpose: the application is gone
            }
            if (!file_list)
            {
                log_warn("filesystem: dialog failed: %s", SDL_GetError());
            }
            else
            {
                // **All or nothing**: every path's room had before the first copy, and any
                // copy refused gives back every one made - the callback hears 0 paths, "cancelled or
                // failed" as its contract says, and never a choice short by a file. Said with a warning:
                // this may be SDL's thread, where error() is not the app's.
                uint32_t count = 0;
                while (file_list[count])
                {
                    count++;
                }
                bool held = count == 0 || list_reserve(&request->paths, count);
                for (uint32_t path_index = 0; held && path_index < count; path_index++)
                {
                    char *copy = _copy_sdl_path(request->allocator, file_list[path_index], false);
                    held = copy != nullptr;
                    if (held)
                    {
                        list_push(&request->paths, copy); // into the room reserved above: never refused
                    }
                }
                if (!held)
                {
                    log_warn("filesystem: a dialog's answer of %u path(s) could not be held: the room was refused", count);
                    _dialog_free_paths(request);
                    list_init(&request->paths, request->allocator);
                }
            }
            request->done = true;
            SDL_UnlockMutex(g_dialogs.mutex);
            application::_wake(); // the answer is staged: a loop that is asleep turns to deliver it
        }

        static void _dialog_update_hook(void *user_data)
        {
            PYCO_UNUSED(user_data);
            for (;;)
            {
                dialog_request_t *ready = nullptr;
                SDL_LockMutex(g_dialogs.mutex);
                for (uint32_t pending_index = 0; pending_index < g_dialogs.pending_count; pending_index++)
                {
                    if (g_dialogs.pending[pending_index]->done)
                    {
                        ready = g_dialogs.pending[pending_index];
                        g_dialogs.pending[pending_index] = g_dialogs.pending[--g_dialogs.pending_count];
                        break;
                    }
                }
                SDL_UnlockMutex(g_dialogs.mutex);
                if (!ready)
                {
                    return;
                }
                ready->callback(ready->user_data, ready->paths.length ? (const char *const *)ready->paths.data : nullptr, ready->paths.length);
                _dialog_free_request(ready);
                application::_frame_wanted(); // an answer was handed to the app: the iteration that delivered it is followed by a frame
            }
        }

        static dialog_request_t *_dialog_begin(const dialog_description_t &description, dialog_callback_t callback, void *user_data)
        {
            if (!callback)
            {
                set_error("filesystem: dialog needs a callback");
                return nullptr;
            }
            if (!SDL_WasInit(SDL_INIT_VIDEO))
            {
                set_error("filesystem: dialogs need application::init");
                return nullptr;
            }
            if (!g_dialogs.mutex)
            {
                g_dialogs.mutex = SDL_CreateMutex();
            }
            if (!g_dialogs.hooked)
            {
                if (!application::_add_hook(_dialog_update_hook, &g_dialogs))
                {
                    set_error("filesystem: dialogs need application::init");
                    return nullptr;
                }
                g_dialogs.hooked = true;
            }
            allocator_t *lasting = _filesystem_allocator();
            dialog_request_t *request = allocate_struct<dialog_request_t>(lasting);
            if (!request)
            {
                set_error("filesystem: the room for a dialog was refused"); // nothing shown
                return nullptr;
            }
            request->allocator = lasting;
            request->callback = callback;
            request->user_data = user_data;
            list_init(&request->paths, lasting);
            uint32_t filter_count = description.filter_count < MAXIMUM_DIALOG_FILTERS ? description.filter_count : MAXIMUM_DIALOG_FILTERS;
            if (filter_count && description.filters)
            {
                size_t total = 0;
                for (uint32_t filter_index = 0; filter_index < filter_count; filter_index++)
                {
                    total += strlen(description.filters[filter_index].name ? description.filters[filter_index].name : "") + 1 + strlen(description.filters[filter_index].pattern ? description.filters[filter_index].pattern : "*") + 1;
                }
                request->filter_strings = (char *)allocate(lasting, total, 1);
                if (!request->filter_strings)
                {
                    set_error("filesystem: the room for a dialog's %u filter(s) was refused", filter_count); // nothing shown
                    _dialog_free_request(request);
                    return nullptr;
                }
                request->filter_strings_size = total;
                char *cursor = request->filter_strings;
                for (uint32_t filter_index = 0; filter_index < filter_count; filter_index++)
                {
                    const char *name = description.filters[filter_index].name ? description.filters[filter_index].name : "";
                    const char *pattern = description.filters[filter_index].pattern ? description.filters[filter_index].pattern : "*";
                    request->filters[filter_index].name = cursor;
                    memcpy(cursor, name, strlen(name) + 1);
                    cursor += strlen(name) + 1;
                    request->filters[filter_index].pattern = cursor;
                    memcpy(cursor, pattern, strlen(pattern) + 1);
                    cursor += strlen(pattern) + 1;
                }
                request->filter_count = filter_count;
            }
            // Checked and inserted in one critical section. Split across two, the insert itself
            // was unbounded: two callers that both saw room at MAXIMUM_PENDING_DIALOGS - 1 would
            // both push, writing past the array. Not reachable while dialogs stay on the main
            // thread, but the bound is what makes the write safe, so it belongs with the write.
            SDL_LockMutex(g_dialogs.mutex);
            bool room = g_dialogs.pending_count < MAXIMUM_PENDING_DIALOGS;
            if (room)
            {
                g_dialogs.pending[g_dialogs.pending_count++] = request;
            }
            SDL_UnlockMutex(g_dialogs.mutex);
            if (!room)
            {
                set_error("filesystem: too many dialogs open (MAXIMUM_PENDING_DIALOGS = %u)", MAXIMUM_PENDING_DIALOGS);
                _dialog_free_request(request);
                return nullptr;
            }
            return request;
        }

        dialog_request_t *_dialog_request(dialog_callback_t callback, void *user_data, const dialog_description_t &description) { return _dialog_begin(description, callback, user_data); }

        void _dialog_answer(dialog_request_t *request, const char *const *paths) { _dialog_result(request, paths, 0); }

        SDL_PropertiesID _dialog_properties(const dialog_description_t &description, const SDL_DialogFileFilter *filters, uint32_t filter_count)
        {
            SDL_PropertiesID properties = SDL_CreateProperties();
            if (properties == 0)
            {
                return 0;
            }
            SDL_SetPointerProperty(properties, SDL_PROP_FILE_DIALOG_WINDOW_POINTER, application::_sdl_window(description.window));
            if (filters && filter_count)
            {
                SDL_SetPointerProperty(properties, SDL_PROP_FILE_DIALOG_FILTERS_POINTER, (void *)filters);
                SDL_SetNumberProperty(properties, SDL_PROP_FILE_DIALOG_NFILTERS_NUMBER, filter_count);
            }
            if (description.default_path)
            {
                SDL_SetStringProperty(properties, SDL_PROP_FILE_DIALOG_LOCATION_STRING, description.default_path);
            }
            if (description.allow_many)
            {
                SDL_SetBooleanProperty(properties, SDL_PROP_FILE_DIALOG_MANY_BOOLEAN, true);
            }
            if (description.title)
            {
                SDL_SetStringProperty(properties, SDL_PROP_FILE_DIALOG_TITLE_STRING, description.title);
            }
            if (description.accept_label)
            {
                SDL_SetStringProperty(properties, SDL_PROP_FILE_DIALOG_ACCEPT_STRING, description.accept_label);
            }
            return properties;
        }

        // One door for the three dialogs: the properties built, the dialog shown, and
        // the properties gone again - SDL reads them before it returns, as its own wrappers do.
        static bool _dialog_show(SDL_FileDialogType type, const dialog_description_t &description, dialog_callback_t callback, void *user_data)
        {
            dialog_request_t *request = _dialog_begin(description, callback, user_data);
            if (!request)
            {
                return false;
            }
            SDL_PropertiesID properties = _dialog_properties(description, request->filters, request->filter_count);
            if (properties == 0)
            {
                set_error("filesystem: a dialog's properties could not be made: %s", SDL_GetError());
                _dialog_result(request, nullptr, -1); // answered as a dialog that failed, as SDL answers one
                return true;
            }
            SDL_ShowFileDialogWithProperties(type, _dialog_result, request, properties);
            SDL_DestroyProperties(properties);
            return true;
        }

        bool show_open_file_dialog(const dialog_description_t &description, dialog_callback_t callback, void *user_data) { return _dialog_show(SDL_FILEDIALOG_OPENFILE, description, callback, user_data); }

        bool show_save_file_dialog(const dialog_description_t &description, dialog_callback_t callback, void *user_data) { return _dialog_show(SDL_FILEDIALOG_SAVEFILE, description, callback, user_data); }

        bool show_open_folder_dialog(const dialog_description_t &description, dialog_callback_t callback, void *user_data) { return _dialog_show(SDL_FILEDIALOG_OPENFOLDER, description, callback, user_data); }

        // ---- shutdown (from application::shutdown) ---------------------------------------------

        void _shutdown()
        {
            if (g_dialogs.mutex)
            {
                SDL_LockMutex(g_dialogs.mutex);
                for (uint32_t pending_index = 0; pending_index < g_dialogs.pending_count; pending_index++)
                {
                    g_dialogs.pending[pending_index]->abandoned = true; // SDL may still call back during SDL_Quit
                }
                g_dialogs.pending_count = 0;
                SDL_UnlockMutex(g_dialogs.mutex);
            }
            if (g_dialogs.hooked)
            {
                application::_remove_hook(&g_dialogs);
                g_dialogs.hooked = false;
            }
            _watchers_shutdown();
        }

    } // namespace filesystem
} // namespace pyco
