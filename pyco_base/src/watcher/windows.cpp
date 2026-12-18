// windows.cpp - the watcher's Windows half: the seam (internal.h) on ReadDirectoryChangesW. Written
// and read, not compiled - the machine this is developed on has no Windows headers - and first compiled and run, with
// the consistency fuzz, at the first Windows build. What it reads that needs no kernel - the records, short names - is
// buffers.cpp's, compiled and cased everywhere.
//
// **One I/O completion port and one thread a watcher**, made with the watcher's first native watch: the thread waits in
// GetQueuedCompletionStatus, and a completion posted with key 0 ends it. **A read per heard directory**, as macOS's
// streams are: the watch's root, and each directory outside it that a followed link leads to, every one recursive
// unless the watch is not (`_watch_native_t::recursive`: a single file's parent, a watch that is not recursive). A
// read's handle is opened sharing read, write and delete, so a watched directory stays removable; the read itself is
// the completion key.
//
// **The buffer is 64 KiB a read**: the system keeps a copy of it for the handle's life, and
// that copy is non-paged memory - .NET's FileSystemWatcher.InternalBufferSize: "it comes from non-paged memory that
// cannot be swapped out to disk, so keep the buffer as small as possible" - while an overflow costs the watch a walk
// and never a change. It is also the most a network share takes.
//
// **A completion**, on the thread: under the queue's mutex a read being stopped is let go (below); else its bytes are
// copied and the read made again before they are parsed, the shortest window the system's buffer has to fill. Zero
// bytes - the system's buffer overflowed, "the entire contents of the buffer are discarded" - ERROR_NOTIFY_ENUM_DIR,
// or a buffer `_notify_next` refuses are events lost: the watch walked whole. A read that fails, or whose directory
// has been deleted while open - its final path under `\$Extend\$Deleted\`, NTFS's POSIX delete, the check libuv makes
// - is dead: **its handle is closed at once**, so a deleted directory is never kept pending deletion by it,
// and its death told - the root's (or its parent's) the watch walked whole, a target's its own path heard, which
// asks the links through it again. **A dead read is made again** where the core already asks: the
// root's in `_source_directory("")`, which every whole walk calls before it opens, a target's in `_source_targets`,
// each once a directory stands there again. **The root's parent is read too**, not recursively, for the root's name
// made or gone in it, which loses the watch's events - so `rm -rf out && mkdir out` under a watch of `out` is heard, as
// macOS's WatchRoot hears it; an ancestor above the parent removed shows as the parent's read dying, the same answer.
// A name that looks like Windows' short form (`_short_name_like`) is lengthened; where it cannot be
// - the file is gone - the directory above it is heard instead, and the core walks it.
//
// **Stopping a read**: under the queue's mutex it is marked and its I/O cancelled; the thread, at the read's next
// completion - the cancelled one, or one it has taken already - sees the mark and sets the read's `stopped` event;
// the main thread waits for it, then closes the handle and frees the buffer, which the system writes into until the
// read's completion is delivered. **The thread is the port's one consumer**, so a dispatch in flight to the read's
// watch has ended before its next completion can be taken and the event set: the Windows form of macOS's
// dispatch_sync and Linux's held table mutex. A read that dies on its own sets its event once its last dispatch is
// done, so a stop of it never waits.
//
// **A port that fails for good** (GetQueuedCompletionStatus failing with no completion) fails the queue:
// every watch of it loses its events, its next walk finds the queue dead and falls back to the poll, said once,
// and the thread ends, so `_queue_close` joins it. A dead thread cannot be revived, and a new port would hide a failure
// that keeps coming back.
//
// **A watch that is not recursive** (a single path, a directory with `recursive` false) has no root
// read of its own at the start: the core asks for its directory, or the deepest directory standing on the way to it
// (`_source_shallow`), which is read not recursively, its parent read for its name. ReadDirectoryChangesW has no filter
// by name, so a single path's directory read hands over its siblings' writes too: the core keeps of them only the path's
// own (`_native_heard`), and the loop is woken for nothing else. A read's write events tell of a file written in place:
// no file needs a hearing of its own.
//
// **Not local**: a volume GetDriveTypeW calls remote, or one whose first read fails with ERROR_INVALID_FUNCTION ("the
// network redirector or the target file system does not support this operation"), is polled, said once.
// ReadDirectoryChangesExW is not used: its extended records' fields would be read and thrown away, the path's own
// status being the truth; nor is the change journal, a volume's and an administrator's.

#include "internal.h"

#if defined(_WIN32)
#include <wchar.h>
#include <windows.h>

namespace pyco
{
    namespace filesystem
    {
        constexpr DWORD _READ_BYTES = 65536;
        constexpr DWORD _FILTER = FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_DIR_NAME | FILE_NOTIFY_CHANGE_ATTRIBUTES | FILE_NOTIFY_CHANGE_SIZE | FILE_NOTIFY_CHANGE_LAST_WRITE | FILE_NOTIFY_CHANGE_CREATION;

        // What a read hears for its watch.
        enum class _read_kind_t : uint32_t
        {
            root = 0,    // the watch's root: its death loses the watch's events
            target,      // an outside target: its death asks the links through it again
            root_parent, // the root's parent, not recursive: the root's name made or gone in it, or its death, loses the watch's events
            entries,     // a directory a dormant link's target lies in, not recursive: its names; its overflow or death asks those links again
        };

        struct _read_t
        {
            HANDLE directory;
            OVERLAPPED overlapped;
            uint8_t *buffer; // _READ_BYTES, DWORD-aligned: the system's until the read's completion
            char *path;      // the directory as the system names it (canonical_path's form); owned
            _watch_native_t *native;
            HANDLE stopped; // an event, manual: set once the read will never complete again
            DWORD filter;
            bool recursive;
            _read_kind_t kind;
            char *child;   // a root_parent read's: the directory below it whose name made or gone loses the watch's events; owned
            bool stopping; // under the queue's mutex
            bool closed;   // under the queue's mutex: dead, its handle closed at once
        };

        struct _native_queue_t
        {
            allocator_t *allocator;
            HANDLE port; // null until the first native watch
            thread_t thread;
            mutex_t mutex;           // the reads' `stopping` and `closed`, the making of a read again, `reads`, `dead`
            list_t<_read_t *> reads; // every read open: what a failed queue loses
            uint8_t *parse;          // the thread's alone: a completion's bytes, copied before the read is made again
            bool failed;             // the port or the thread could not be made: every watch of this watcher polled
            bool dead;               // the thread met a failure that will not pass and ended: every watch of it falls to the poll
        };

        struct _native_source_t
        {
            _read_t *root;
            _read_t *root_parent;      // null for a root with no parent (a drive's root)
            list_t<_read_t *> targets; // the main thread's alone
            list_t<_read_t *> entries; // directories dormant links' targets lie in (`_source_entries`); the main thread's alone
        };

        static bool _wide(const char *path, wchar_t *out, int capacity) { return MultiByteToWideChar(CP_UTF8, 0, path, -1, out, capacity) > 0; }

        static bool _read_arm(_read_t *read)
        {
            memset(&read->overlapped, 0, sizeof(read->overlapped));
            return ReadDirectoryChangesW(read->directory, read->buffer, _READ_BYTES, read->recursive, read->filter, nullptr, &read->overlapped, nullptr) != 0;
        }

        // Deleted while open: NTFS's POSIX delete moves the directory under \$Extend\$Deleted\ until its last handle goes.
        static bool _read_deleted(const _read_t *read)
        {
            wchar_t final_path[MAXIMUM_PATH];
            DWORD written = GetFinalPathNameByHandleW(read->directory, final_path, MAXIMUM_PATH, FILE_NAME_NORMALIZED | VOLUME_NAME_NT);
            return written > 0 && written < MAXIMUM_PATH && wcsstr(final_path, L"\\$Extend\\$Deleted\\") != nullptr;
        }

        static void _read_free(watcher_slot_t *watcher, _read_t *read)
        {
            if (read->stopped)
            {
                CloseHandle(read->stopped);
            }
            pyco::free(watcher->allocator, read->buffer, _READ_BYTES);
            if (read->path)
            {
                pyco::free(watcher->allocator, read->path, strlen(read->path) + 1); // none where its room was refused
            }
            if (read->child)
            {
                pyco::free(watcher->allocator, read->child, strlen(read->child) + 1);
            }
            pyco::free(watcher->allocator, read, sizeof(_read_t));
        }

        // A read over `path`, made and armed: null with the system's code where it was refused, nothing left made. A
        // root_parent read's `child` is the directory whose name in it is news.
        static _read_t *_read_open(watcher_slot_t *watcher, _watch_native_t *native, const char *path, bool recursive, _read_kind_t kind, const char *child, DWORD *code)
        {
            _native_queue_t *queue = watcher->queue;
            wchar_t wide[MAXIMUM_PATH];
            if (!_wide(path, wide, MAXIMUM_PATH))
            {
                *code = ERROR_INVALID_NAME;
                return nullptr;
            }
            HANDLE directory = CreateFileW(wide, FILE_LIST_DIRECTORY, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OVERLAPPED, nullptr);
            if (directory == INVALID_HANDLE_VALUE)
            {
                *code = GetLastError();
                return nullptr;
            }
            // Its rooms asked: refused, the system's own code for it, and the watch falls back to the poll.
            _read_t *read = (_read_t *)allocate(watcher->allocator, sizeof(_read_t));
            if (!read)
            {
                CloseHandle(directory);
                *code = ERROR_NOT_ENOUGH_MEMORY;
                return nullptr;
            }
            *read = {};
            read->directory = directory;
            read->buffer = (uint8_t *)allocate(watcher->allocator, _READ_BYTES, alignof(DWORD));
            read->path = string_duplicate(watcher->allocator, path);
            read->child = child ? string_duplicate(watcher->allocator, child) : nullptr;
            if (!read->buffer || !read->path || (child && !read->child))
            {
                CloseHandle(directory);
                _read_free(watcher, read);
                *code = ERROR_NOT_ENOUGH_MEMORY;
                return nullptr;
            }
            read->native = native;
            read->stopped = CreateEventW(nullptr, TRUE, FALSE, nullptr);
            read->recursive = recursive;
            read->kind = kind;
            read->filter = kind == _read_kind_t::root_parent ? FILE_NOTIFY_CHANGE_DIR_NAME : (kind == _read_kind_t::entries ? FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_DIR_NAME : _FILTER);
            // Complete and listed before it is armed: its first completion may be taken the moment it is.
            lock(queue->mutex);
            bool listed = list_push(&queue->reads, read) != nullptr;
            unlock(queue->mutex);
            if (!listed)
            {
                CloseHandle(directory); // nothing armed and nothing tied to the port yet
                _read_free(watcher, read);
                *code = ERROR_NOT_ENOUGH_MEMORY;
                return nullptr;
            }
            bool made = read->stopped && CreateIoCompletionPort(directory, queue->port, (ULONG_PTR)read, 0) != nullptr && _read_arm(read);
            if (!made)
            {
                *code = GetLastError();
                lock(queue->mutex);
                for (uint32_t index = 0; index < queue->reads.length; index++)
                {
                    if (queue->reads.data[index] == read)
                    {
                        queue->reads.data[index] = queue->reads.data[--queue->reads.length];
                        break;
                    }
                }
                unlock(queue->mutex);
                CloseHandle(directory); // and the port's tie with it; no read was armed, so no completion comes
                _read_free(watcher, read);
                return nullptr;
            }
            return read;
        }

        // Stopped and gone: see the file's comment, "Stopping a read". A dead read's handle is closed already, and its
        // event set after its last dispatch, so its stop does not wait.
        static void _read_stop(watcher_slot_t *watcher, _read_t *read)
        {
            _native_queue_t *queue = watcher->queue;
            lock(queue->mutex);
            read->stopping = true;
            if (!read->closed)
            {
                CancelIoEx(read->directory, &read->overlapped); // ERROR_NOT_FOUND: its completion is taken already
            }
            unlock(queue->mutex);
            WaitForSingleObject(read->stopped, INFINITE);
            lock(queue->mutex);
            for (uint32_t index = 0; index < queue->reads.length; index++)
            {
                if (queue->reads.data[index] == read)
                {
                    queue->reads.data[index] = queue->reads.data[--queue->reads.length];
                    break;
                }
            }
            bool closed = read->closed;
            unlock(queue->mutex);
            if (!closed)
            {
                CloseHandle(read->directory);
            }
            _read_free(watcher, read);
        }

        // Whether a read is dead: its handle closed by the thread.
        static bool _read_closed(_native_queue_t *queue, const _read_t *read)
        {
            lock(queue->mutex);
            bool closed = read->closed;
            unlock(queue->mutex);
            return closed;
        }

        // A name's full path heard, a short form lengthened first; where that cannot be, the directory above the first
        // short component heard instead, so the core walks it and finds the long names.
        static void _hear_name(_read_t *read, const char *name, size_t name_length)
        {
            char path[MAXIMUM_PATH];
            int written = snprintf(path, sizeof(path), "%s/%.*s", read->path, (int)name_length, name);
            if (written <= 0 || (size_t)written >= sizeof(path))
            {
                _native_lost(read->native);
                return;
            }
            size_t first_short = 0;
            for (size_t start = 0; start < name_length && !first_short;)
            {
                size_t end = start;
                while (end < name_length && name[end] != '/')
                {
                    end++;
                }
                if (_short_name_like({name + start, (uint32_t)(end - start)}))
                {
                    first_short = strlen(read->path) + 1 + start + 1; // one past: 0 is "none"
                }
                start = end + 1;
            }
            if (first_short)
            {
                wchar_t wide[MAXIMUM_PATH];
                wchar_t lengthened[MAXIMUM_PATH];
                DWORD long_length = _wide(path, wide, MAXIMUM_PATH) ? GetLongPathNameW(wide, lengthened, MAXIMUM_PATH) : 0;
                if (long_length > 0 && long_length < MAXIMUM_PATH && WideCharToMultiByte(CP_UTF8, 0, lengthened, -1, path, sizeof(path), nullptr, nullptr) > 0)
                {
                    for (char *at = path; *at; at++)
                    {
                        *at = *at == '\\' ? '/' : *at;
                    }
                }
                else
                {
                    size_t above = first_short - 1;      // the short component's start
                    path[above > 0 ? above - 1 : 0] = 0; // its directory: the separator before it cut
                }
            }
            const char *paths[] = {path};
            _native_heard(read->native, paths, 1);
        }

        // Whether `name` (in a root_parent read's directory) is its child's own name: the child's path past its last '/'.
        static bool _is_root_name(const _read_t *read, const char *name, size_t name_length)
        {
            const char *child = read->child;
            const char *slash = strrchr(child, '/');
            const char *own = slash ? slash + 1 : child;
            return strlen(own) == name_length && _strnicmp(own, name, name_length) == 0; // a name compared as Windows does, case aside
        }

        // **The queue fails**, said once: every watch loses its events, and its next walk finds the queue
        // dead and falls back to the poll.
        static int32_t _queue_fail(_native_queue_t *queue, DWORD code)
        {
            log_error("filesystem: the watcher's completion port failed (Windows error %lu): its watches fall back to the poll", (unsigned long)code);
            lock(queue->mutex);
            queue->dead = true;
            for (uint32_t index = 0; index < queue->reads.length; index++)
            {
                _native_lost(queue->reads.data[index]->native);
            }
            unlock(queue->mutex);
            application::_wake();
            return 1;
        }

        static int32_t _read_thread(void *user_data)
        {
            _native_queue_t *queue = (_native_queue_t *)user_data;
            for (;;)
            {
                DWORD bytes = 0;
                ULONG_PTR key = 0;
                OVERLAPPED *overlapped = nullptr;
                BOOL got = GetQueuedCompletionStatus(queue->port, &bytes, &key, &overlapped, INFINITE);
                if (!overlapped)
                {
                    if (got && key == 0)
                    {
                        return 0; // the end, posted by _queue_close
                    }
                    // No completion, and no time limit that could have passed: the port itself failed, for good.
                    return _queue_fail(queue, got ? ERROR_INVALID_DATA : GetLastError());
                }
                _read_t *read = (_read_t *)key;
                DWORD code = got ? ERROR_SUCCESS : GetLastError();
                lock(queue->mutex);
                if (read->stopping)
                {
                    SetEvent(read->stopped); // its last completion: the stop may free it now
                    unlock(queue->mutex);
                    continue;
                }
                // Lost events - zero bytes, the system's buffer overflowed and discarded, or ERROR_NOTIFY_ENUM_DIR - leave
                // the read alive: it is made again, and the watch walked whole. Any other failure, or the directory
                // deleted while open, ends it, and its handle is closed now.
                bool lost = code == ERROR_NOTIFY_ENUM_DIR || (code == ERROR_SUCCESS && bytes == 0);
                bool alive = (code == ERROR_SUCCESS || code == ERROR_NOTIFY_ENUM_DIR) && !_read_deleted(read);
                DWORD copied = alive && code == ERROR_SUCCESS ? bytes : 0;
                if (copied)
                {
                    memcpy(queue->parse, read->buffer, copied);
                }
                alive = alive && _read_arm(read);
                if (!alive)
                {
                    CloseHandle(read->directory); // no read pending: the directory is let go at once
                    read->closed = true;
                }
                unlock(queue->mutex);
                // Outside the mutex, and before any stop of this read can end: the port's one consumer is here. An entries
                // read's lost names are its directory's: the dormant links in it asked again, not the whole watch walked.
                bool woken = false; // the events lost wake the loop here; what is heard wakes it in `_native_heard`, for news alone
                if (lost && read->kind == _read_kind_t::entries)
                {
                    const char *paths[] = {read->path};
                    _native_heard(read->native, paths, 1);
                }
                else if (lost)
                {
                    _native_lost(read->native);
                    woken = true;
                }
                size_t offset = 0;
                for (; copied;)
                {
                    uint32_t action = 0;
                    char name[MAXIMUM_PATH];
                    size_t name_length = 0;
                    _buffer_read_t next = _notify_next(queue->parse, copied, &offset, &action, name, sizeof(name), &name_length);
                    if (next == _buffer_read_t::end)
                    {
                        break;
                    }
                    if (next == _buffer_read_t::malformed)
                    {
                        _native_lost(read->native);
                        woken = true;
                        break;
                    }
                    if (read->kind == _read_kind_t::root_parent)
                    {
                        if (_is_root_name(read, name, name_length))
                        {
                            _native_lost(read->native); // the root - or the directory heard - made, moved or gone in its parent
                            woken = true;
                        }
                        continue;
                    }
                    _hear_name(read, name, name_length); // every action is a path to ask, renames' two sides apart; heard, it wakes the loop for news
                }
                if (!alive)
                {
                    // Dead: told now. The root's, or its parent's, loses the watch's events; a target's or an entries read's
                    // asks its links again.
                    if (read->kind == _read_kind_t::target || read->kind == _read_kind_t::entries)
                    {
                        const char *paths[] = {read->path};
                        _native_heard(read->native, paths, 1);
                    }
                    else
                    {
                        _native_lost(read->native);
                        woken = true;
                    }
                    SetEvent(read->stopped); // after its last dispatch: a stop of it now frees nothing in use
                }
                if (woken)
                {
                    application::_wake();
                }
            }
        }

        // The port, the parse buffer and the thread, made with the watcher's first native watch. False - said once -
        // where the system refused, or the thread has failed since: every watch of this watcher is polled.
        static bool _queue_made(watcher_slot_t *watcher)
        {
            _native_queue_t *queue = watcher->queue;
            if (queue->port)
            {
                lock(queue->mutex);
                bool dead = queue->dead;
                unlock(queue->mutex);
                return !dead;
            }
            if (queue->failed)
            {
                return false;
            }
            queue->port = CreateIoCompletionPort(INVALID_HANDLE_VALUE, nullptr, 0, 1);
            if (queue->port)
            {
                queue->parse = (uint8_t *)allocate(queue->allocator, _READ_BYTES, alignof(DWORD));
            }
            if (queue->port && !queue->parse)
            {
                // Its room refused: this watch polled, said, and the next native watch asks again - not a queue
                // that has failed for good, as one the system refused is.
                log_info("filesystem: the room for ReadDirectoryChangesW's reading was refused: this watch is polled");
                CloseHandle(queue->port);
                queue->port = nullptr;
                return false;
            }
            if (queue->port)
            {
                queue->thread = thread_create(_read_thread, queue, "pyco watcher");
            }
            if (!queue->port || !is_valid(queue->thread))
            {
                log_info("filesystem: ReadDirectoryChangesW cannot be used (Windows error %lu): this watcher's watches are polled", (unsigned long)GetLastError());
                if (queue->parse)
                {
                    pyco::free(queue->allocator, queue->parse, _READ_BYTES);
                    queue->parse = nullptr;
                }
                if (queue->port)
                {
                    CloseHandle(queue->port);
                    queue->port = nullptr;
                }
                queue->failed = true;
                return false;
            }
            return true;
        }

        static bool _queue_dead(_native_queue_t *queue)
        {
            lock(queue->mutex);
            bool dead = queue->dead;
            unlock(queue->mutex);
            return dead;
        }

        // The root's parent, as CreateFileW takes it: a drive's root keeps its '/' ("C:/", not "C:", which is the drive's
        // current directory). False for a root with no parent.
        static bool _parent_of(const char *root, char *parent, size_t capacity)
        {
            string_t above = path_directory(string(root));
            if (above.length == 0 || above.length >= strlen(root))
            {
                return false;
            }
            bool drive = above.length == 2 && above.data[1] == ':';
            int written = snprintf(parent, capacity, "%.*s%s", (int)above.length, above.data, drive ? "/" : "");
            return written > 0 && (size_t)written < capacity;
        }

        // The read of `directory` and its parent's, made (again): null where it does not stand; the parent's where it has
        // one. The root's - a recursive watch's, or the directory a watch that is not recursive hears when that is its
        // root - loses the watch's events with its death; a directory above the root, heard for a watch whose root does
        // not stand, is an entries read, whose death asks the watch again. A root refused for its
        // volume is said, as at the start.
        // Why a read that is not of a path gone cannot be made: what the caller says as it falls back to the poll.
        static const char *_read_refusal(DWORD code)
        {
            if (code == ERROR_INVALID_FUNCTION)
            {
                return "not a volume ReadDirectoryChangesW hears";
            }
            return code == ERROR_NOT_ENOUGH_MEMORY ? "the room to hear it was refused" : "refused by the system";
        }

        static void _root_reads_made(watcher_slot_t *watcher, _watch_native_t *native, _native_source_t *source, const char *directory, DWORD *code)
        {
            bool root = strcmp(directory, native->root) == 0;
            source->root = _read_open(watcher, native, directory, native->recursive, root ? _read_kind_t::root : _read_kind_t::entries, nullptr, code);
            char parent[MAXIMUM_PATH];
            DWORD parent_code = 0;
            source->root_parent = _parent_of(directory, parent, sizeof(parent)) ? _read_open(watcher, native, parent, false, _read_kind_t::root_parent, directory, &parent_code) : nullptr;
            if (source->root && parent_code == ERROR_NOT_ENOUGH_MEMORY)
            {
                // The root's move would go unheard: no root read either, and the caller falls back to the poll.
                _read_stop(watcher, source->root);
                source->root = nullptr;
                *code = ERROR_NOT_ENOUGH_MEMORY;
            }
        }

        // ---- the seam ----------------------------------------------------------------------------------

        _hearing_t _source_hearing(const char *directory)
        {
            wchar_t wide[MAXIMUM_PATH];
            wchar_t volume[MAXIMUM_PATH];
            if (!_wide(directory, wide, MAXIMUM_PATH) || !GetVolumePathNameW(wide, volume, MAXIMUM_PATH))
            {
                return _hearing_t::not_local;
            }
            UINT kind = GetDriveTypeW(volume);
            return kind == DRIVE_REMOTE || kind == DRIVE_UNKNOWN || kind == DRIVE_NO_ROOT_DIR ? _hearing_t::not_local : _hearing_t::local;
        }

        bool _queue_open(watcher_slot_t *watcher)
        {
            _native_queue_t *queue = (_native_queue_t *)allocate(watcher->allocator, sizeof(_native_queue_t));
            if (!queue)
            {
                return false;
            }
            *queue = {};
            queue->allocator = watcher->allocator;
            queue->mutex = mutex_create();
            list_init(&queue->reads, watcher->allocator);
            watcher->queue = queue;
            return true;
        }

        // Every watch was released before, so every read is stopped: the thread is ended - or ended already, its queue
        // failed - then everything goes.
        void _queue_close(watcher_slot_t *watcher)
        {
            _native_queue_t *queue = watcher->queue;
            if (queue->port)
            {
                PostQueuedCompletionStatus(queue->port, 0, 0, nullptr); // refused only by a port failed already, whose thread has ended
                thread_join(queue->thread);
                CloseHandle(queue->port);
                pyco::free(queue->allocator, queue->parse, _READ_BYTES);
            }
            list_free(&queue->reads);
            pyco::destroy(queue->mutex);
            pyco::free(watcher->allocator, queue, sizeof(_native_queue_t));
            watcher->queue = nullptr;
        }

        bool _source_start(watcher_slot_t *watcher, _watch_native_t *native)
        {
            if (!_queue_made(watcher))
            {
                return false;
            }
            native->source = (_native_source_t *)allocate(watcher->allocator, sizeof(_native_source_t));
            if (!native->source)
            {
                log_info("filesystem::watch(%s): the room to hear it was refused: watched by polling", native->root);
                return false;
            }
            *native->source = {};
            list_init(&native->source->targets, watcher->allocator);
            list_init(&native->source->entries, watcher->allocator);
            if (!native->recursive)
            {
                return true; // heard by what the core asks of `_source_shallow`, right after
            }
            DWORD code = 0;
            _root_reads_made(watcher, native, native->source, native->root, &code);
            if (!native->source->root)
            {
                if (code == ERROR_INVALID_FUNCTION || code == ERROR_NOT_ENOUGH_MEMORY)
                {
                    log_info("filesystem::watch(%s): %s: watched by polling", native->root, _read_refusal(code));
                }
                if (native->source->root_parent)
                {
                    _read_stop(watcher, native->source->root_parent);
                }
                list_free(&native->source->targets);
                list_free(&native->source->entries);
                pyco::free(watcher->allocator, native->source, sizeof(_native_source_t));
                native->source = nullptr;
                return false;
            }
            return true;
        }

        void _source_stop(watcher_slot_t *watcher, _watch_native_t *native)
        {
            _native_source_t *source = native->source;
            if (source->root)
            {
                _read_stop(watcher, source->root);
            }
            if (source->root_parent)
            {
                _read_stop(watcher, source->root_parent);
            }
            for (uint32_t index = 0; index < source->targets.length; index++)
            {
                _read_stop(watcher, source->targets.data[index]);
            }
            for (uint32_t index = 0; index < source->entries.length; index++)
            {
                _read_stop(watcher, source->entries.data[index]);
            }
            list_free(&source->targets);
            list_free(&source->entries);
            pyco::free(watcher->allocator, source, sizeof(_native_source_t));
            native->source = nullptr;
        }

        // A read made, kept in `reads` and named in `started`: both rooms asked first, and on a refusal the read
        // stopped and false answered - never a read armed that nothing holds.
        static bool _read_kept(watcher_slot_t *watcher, _read_t *read, list_t<_read_t *> *reads, list_t<const char *> *started)
        {
            if (!list_reserve_more(started, 1) || !list_push(reads, read))
            {
                _read_stop(watcher, read);
                return false;
            }
            started->data[started->length++] = read->path; // its room reserved above
            return true;
        }

        bool _source_targets(watcher_slot_t *watcher, _watch_native_t *native, const list_t<const char *> *needed, list_t<const char *> *started, const char **unheard, const char **why)
        {
            _native_source_t *source = native->source;
            if (_queue_dead(watcher->queue))
            {
                *unheard = native->root;
                *why = "the watcher's completion port failed";
                return false;
            }
            // Those no longer needed, and those dead - their directory replaced or gone - let go: a dead one needed is made
            // again below where its directory stands.
            for (uint32_t index = 0; index < source->targets.length;)
            {
                bool kept = false;
                for (uint32_t want = 0; want < needed->length && !kept; want++)
                {
                    kept = strcmp(needed->data[want], source->targets.data[index]->path) == 0;
                }
                if (kept && !_read_closed(watcher->queue, source->targets.data[index]))
                {
                    index++;
                    continue;
                }
                _read_stop(watcher, source->targets.data[index]);
                source->targets.data[index] = source->targets.data[--source->targets.length];
            }
            for (uint32_t want = 0; want < needed->length; want++)
            {
                bool running = false;
                for (uint32_t index = 0; index < source->targets.length && !running; index++)
                {
                    running = strcmp(needed->data[want], source->targets.data[index]->path) == 0;
                }
                if (running)
                {
                    continue;
                }
                if (_source_hearing(needed->data[want]) != _hearing_t::local)
                {
                    *unheard = needed->data[want];
                    *why = "not a local volume";
                    return false;
                }
                DWORD code = 0;
                _read_t *read = _read_open(watcher, native, needed->data[want], true, _read_kind_t::target, nullptr, &code);
                if (!read)
                {
                    if (code == ERROR_FILE_NOT_FOUND || code == ERROR_PATH_NOT_FOUND || code == ERROR_ACCESS_DENIED)
                    {
                        continue; // gone, or not readable: the link's own reconciliation drops its record
                    }
                    *unheard = needed->data[want];
                    *why = _read_refusal(code);
                    return false;
                }
                if (!_read_kept(watcher, read, &source->targets, started))
                {
                    *unheard = needed->data[want];
                    *why = _read_refusal(ERROR_NOT_ENOUGH_MEMORY);
                    return false;
                }
            }
            return true;
        }

        // A directory a dormant link's target lies in, read for its names alone and never recursively; one the root's
        // read hears already - under a recursive watch's root, or the root itself - is left to it. A dead read is closed
        // and made again here, as a target's is.
        bool _source_entries(watcher_slot_t *watcher, _watch_native_t *native, const list_t<const char *> *needed, list_t<const char *> *started, const char **unheard, const char **why)
        {
            _native_source_t *source = native->source;
            if (_queue_dead(watcher->queue))
            {
                *unheard = native->root;
                *why = "the watcher's completion port failed";
                return false;
            }
            for (uint32_t index = 0; index < source->entries.length;)
            {
                bool wanted = false;
                for (uint32_t want = 0; want < needed->length && !wanted; want++)
                {
                    wanted = strcmp(needed->data[want], source->entries.data[index]->path) == 0;
                }
                if (wanted && !_read_closed(watcher->queue, source->entries.data[index]))
                {
                    index++;
                    continue;
                }
                _read_stop(watcher, source->entries.data[index]);
                source->entries.data[index] = source->entries.data[--source->entries.length];
            }
            for (uint32_t want = 0; want < needed->length; want++)
            {
                const char *directory = needed->data[want];
                string_t rest = {};
                bool running = (native->recursive && _under(directory, strlen(directory), native->root, native->root_length, &rest)) || (source->root && strcmp(source->root->path, directory) == 0); // the root's read hears it
                for (uint32_t index = 0; index < source->entries.length && !running; index++)
                {
                    running = strcmp(directory, source->entries.data[index]->path) == 0;
                }
                if (running)
                {
                    continue;
                }
                if (_source_hearing(directory) != _hearing_t::local)
                {
                    *unheard = directory;
                    *why = "not a local volume";
                    return false;
                }
                DWORD code = 0;
                _read_t *read = _read_open(watcher, native, directory, false, _read_kind_t::entries, nullptr, &code);
                if (!read)
                {
                    if (code == ERROR_FILE_NOT_FOUND || code == ERROR_PATH_NOT_FOUND || code == ERROR_ACCESS_DENIED)
                    {
                        continue; // gone, or not readable: the event that took it asks the link again
                    }
                    *unheard = directory;
                    *why = _read_refusal(code);
                    return false;
                }
                if (!_read_kept(watcher, read, &source->entries, started))
                {
                    *unheard = directory;
                    *why = _read_refusal(ERROR_NOT_ENOUGH_MEMORY);
                    return false;
                }
            }
            return true;
        }

        // The root's reads made again at every whole walk where they died; a directory read by the walk
        // is heard already, the reads being recursive.
        bool _source_directory(watcher_slot_t *watcher, _watch_native_t *native, string_t relative, const char *full_path, const char **why)
        {
            PYCO_UNUSED(full_path); // read by Linux's, whose watches are a directory's each
            if (_queue_dead(watcher->queue))
            {
                *why = "the watcher's completion port failed";
                return false;
            }
            _native_source_t *source = native->source;
            if (relative.length != 0 || !native->recursive)
            {
                return true; // a watch that is not recursive: its directory is `_source_shallow`'s, asked after the walk
            }
            bool root_dead = !source->root || _read_closed(watcher->queue, source->root);
            bool parent_dead = !source->root_parent || _read_closed(watcher->queue, source->root_parent);
            if (root_dead || parent_dead)
            {
                if (source->root)
                {
                    _read_stop(watcher, source->root);
                }
                if (source->root_parent)
                {
                    _read_stop(watcher, source->root_parent);
                }
                DWORD code = 0;
                _root_reads_made(watcher, native, source, native->root, &code); // where the root does not stand yet, its parent hears it come
            }
            return true;
        }

        bool _source_shallow(watcher_slot_t *watcher, _watch_native_t *native, const char *heard, const list_t<const char *> *files, bool *moved, list_t<const char *> *started, const char **why)
        {
            PYCO_UNUSED(files); // a read's write events tell of a file written in place: no file is heard on its own here
            PYCO_UNUSED(started);
            if (_queue_dead(watcher->queue))
            {
                *why = "the watcher's completion port failed";
                return false;
            }
            _native_source_t *source = native->source;
            bool root_dead = !source->root || strcmp(source->root->path, heard) != 0 || _read_closed(watcher->queue, source->root);
            bool parent_dead = source->root_parent && _read_closed(watcher->queue, source->root_parent);
            if (!root_dead && !parent_dead)
            {
                return true;
            }
            if (source->root)
            {
                _read_stop(watcher, source->root);
                source->root = nullptr;
            }
            if (source->root_parent)
            {
                _read_stop(watcher, source->root_parent);
                source->root_parent = nullptr;
            }
            *moved = true;
            DWORD code = 0;
            _root_reads_made(watcher, native, source, heard, &code);
            if (!source->root && code != ERROR_FILE_NOT_FOUND && code != ERROR_PATH_NOT_FOUND)
            {
                // Standing and refused - another volume's kind, closed to us: asked again, it would be refused again.
                *why = _read_refusal(code);
                return false;
            }
            return true; // where it does not stand since it was looked at, the core looks again, one higher
        }

        void _source_forget(watcher_slot_t *watcher, _watch_native_t *native, string_t relative)
        {
            PYCO_UNUSED(watcher); // read by Linux's
            PYCO_UNUSED(native);
            PYCO_UNUSED(relative);
        }

        // A watch that is not recursive has no root's: its directory is read, never recursively.
        uint32_t _source_count(const _watch_native_t *native) { return (native->recursive ? 1u : 0u) + native->source->targets.length; }
    } // namespace filesystem
} // namespace pyco
#endif
