// linux.cpp - the watcher's Linux half: the seam (internal.h) on inotify. Written and read, not
// compiled - the machine this is developed on has no Linux headers - and first compiled and run, with the consistency
// fuzz, at the first Linux build. What it reads that needs no kernel - the records, the volumes it cannot hear - is
// buffers.cpp's, compiled and cased everywhere.
//
// **One inotify descriptor and one thread a watcher**, made with the watcher's first native watch: the thread sleeps
// in `poll` on the descriptor and an eventfd (the stop), reads what the kernel queued, hands each event to the watch
// it belongs to, and wakes the loop. Nothing else happens there.
//
// **inotify is not recursive** (inotify(7): "Inotify monitoring of directories is not recursive"): a kernel watch is
// one directory's. The core asks for one as its walk meets each directory the walk reads (`_source_directory`), so an
// ignored directory - a node_modules - costs none, and a watch is always made before its directory is listed:
// - The watcher's walk has no jobs, and the sequential `next` (walk.cpp) hands back a directory's whole batch before it
//   reads the next directory. So a directory's entry is handed back - and its watch made - before that directory is
//   read; the walk's start gets its watch before `open`.
// - **A directory made between its parent's watch and its parent's listing** (condition
//   2b) is either listed or heard, never neither. The parent's watch exists before the parent is read. Made before the
//   read, the directory is in the listing, handed back, watched, then read. Made after it, the parent's watch hears
//   its IN_CREATE, and the core's reconciliation of a directory is a walk from it, which watches it before reading
//   it. Either way the directory is watched before it is read, so what is made in it is listed or heard too, all the
//   way down.
// - **A rule edit that stops ignoring a directory** (condition 2a) reaches the core's walk for it. The rule file's own
//   event - its directory is watched, as every directory the walk reads is - is reconciled as a rule file: its
//   directory's rules forgotten and the directory walked again (watcher.cpp, `_reconcile`), and that walk meets the
//   directory no longer ignored and watches it before reading it. A rule edit that starts ignoring one leaves its
//   watch: its events reconcile to "ignored" and cost a lookup, as an ignored path's always do.
// - **A directory removed, or no directory any more** (the core's arm "no file of the watch's"), forgets the watches
//   at and under its path (`_source_forget`); the kernel's own IN_IGNORED drops a watch whose directory is gone.
//
// **The table**: a watch descriptor -> its uses. A use is one native watch's, and either a path in the watch relative
// to its root (a directory the walk read: an event there is that path and the event's name), or a path as the system
// names it - the root's own, a followed target's directory outside the root, and that target's ancestors - whose
// events go to `_native_heard`, which maps them by the root and the followed records as FSEvents' are. inotify gives
// one inode one descriptor however it was reached, so two links to one directory, two watches of one watcher over one
// directory, or two targets' shared ancestor share it, each a use; masks are added (`IN_MASK_ADD`), never replaced.
// The kernel's watch is removed when its last use goes.
//
// **Above a followed target** nothing reaches the target's own watch: its inode did not change when a directory over
// it moved. FSEvents hears that through WatchRoot; here each ancestor of an outside target, to "/", is watched for its
// own move or removal alone (`IN_MOVE_SELF | IN_DELETE_SELF`), and its event asks the links through it again. Kept by
// `_source_targets` with the targets; a use counts the targets it serves, so a shared ancestor is one watch, gone with
// the last target that needs it.
//
// **A root or a target that dies is made again** (macOS's parity is the bar). A hearing -
// the root's, a target's - is its directory's own watch and its ancestors'; IN_IGNORED on any of them is its death, told
// to the core at once (the root's: the watch's events lost, a whole walk; a target's: its links asked again). It is
// marked dead by its watch gone from the table, never forgotten, and made again where the core already asks: the
// root's in `_source_directory("")`, which every whole walk calls before it opens; a target's in `_source_targets`.
// **The root's path is heard as a target's is** - as FSEvents' WatchRoot hears a change anywhere on the path to the
// root: each ancestor to "/" for its own move or removal, and the root's parent for the root's name made or gone in it,
// each of which loses the watch's events; so `rm -rf out && mkdir out` under a watch of `out` is heard, and the whole
// walk makes again whatever of the chain stands. Shared ancestors share one watch, counted.
//
// **A thread that fails for good** (a `poll` or a `read` of the inotify descriptor failing with anything but EINTR or a
// passing ENOMEM) fails the queue: every watch of it loses its events, its next walk finds the queue dead and falls back
// to the poll, said once, and the thread ends, so `_queue_close` joins it. A dead thread cannot be revived, and a new
// queue would hide a failure that keeps coming back.
//
// **Lock order**: the table's mutex, then a native's. The thread holds the table's for the whole of a read's records,
// so a watch whose uses are taken out under it (`_source_stop`) is never reached afterwards. **A directory is heard on
// the thread that lists it**: a worker of the watcher's pool, before the listing, while the main
// thread may forget others. Its kernel watch is made under the table's mutex alone (`_use_add`), and the record of it
// (`directories`) written under the native's after that is let go; a use dropped for it is dropped once the native's is
// let go in turn - the two never held together, so neither order can meet the thread's.
//
// **A watch that is not recursive** (a single path, a directory with `recursive` false) has no root
// hearing of its own: the core asks for its directory - or the deepest directory standing on the way to it - and the
// way above, every one for its own move (`_source_shallow`). A directory's watch is `_DIRECTORY_MASK`, which hears its
// files' writes; a single path's directory is narrowed to its entries (`_ENTRIES_MASK`), and the file has a watch of
// its own (`_FILE_MASK`), made again where another file now stands at its path - a save by rename. Its events go to
// `_native_heard`, which keeps of them only what is the watch's.
//
// **The limits**: ENOSPC from inotify_add_watch - fs.inotify.max_user_watches used up - falls the whole watch back to
// the poll, said once in the log; a directory that cannot be read (EACCES) or is gone (ENOENT) has no watch, as the
// walk has no listing of it. IN_Q_OVERFLOW - fs.inotify.max_queued_events passed, "Events in excess of this limit are
// dropped, but an IN_Q_OVERFLOW event is always generated" (inotify(7)) - and a malformed read walk every watch of the
// watcher whole. Rename cookies are not paired: inotify(7) calls it "inherently racy", and each side is a path to ask.
// A volume inotify cannot hear (`_inotify_hears_volume`: network filesystems, FUSE, a cluster's, pseudo-filesystems)
// is polled, as macOS's not-local volume is.

#include "internal.h"

#if defined(__linux__)
#include <errno.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <sys/inotify.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <unistd.h>

namespace pyco
{
    namespace filesystem
    {
        // A directory's events, and its own move or removal. IN_EXCL_UNLINK: no events for a child once it is unlinked.
        // Every directory's mask asks IN_ONLYDIR: a file where the directory was is never watched as it.
        constexpr uint32_t _DIRECTORY_MASK = IN_CREATE | IN_DELETE | IN_MODIFY | IN_CLOSE_WRITE | IN_ATTRIB | IN_MOVED_FROM | IN_MOVED_TO | IN_DELETE_SELF | IN_MOVE_SELF | IN_EXCL_UNLINK | IN_ONLYDIR;
        // An ancestor of a root or a target: its own move or removal alone.
        constexpr uint32_t _ABOVE_MASK = IN_MOVE_SELF | IN_DELETE_SELF | IN_ONLYDIR;
        // The root's parent: its own move or removal, and the root's name made, moved or gone in it.
        constexpr uint32_t _PARENT_MASK = IN_CREATE | IN_MOVED_TO | IN_DELETE | IN_MOVED_FROM | IN_MOVE_SELF | IN_DELETE_SELF | IN_ONLYDIR;
        // A directory a dormant link's target lies in (`_source_entries`), or a single path's (`_source_shallow`): an
        // entry made, moved in, removed or moved out - a target appearing, or one that existed changing kind by a removal
        // and a making - and its own move or removal. Nothing deeper: an inotify watch never is.
        constexpr uint32_t _ENTRIES_MASK = IN_CREATE | IN_MOVED_TO | IN_DELETE | IN_MOVED_FROM | IN_MOVE_SELF | IN_DELETE_SELF | IN_ONLYDIR;
        // A single path's file: written, its time or mode set, and its own move or removal.
        constexpr uint32_t _FILE_MASK = IN_MODIFY | IN_CLOSE_WRITE | IN_ATTRIB | IN_DELETE_SELF | IN_MOVE_SELF;
        constexpr size_t _READ_BYTES = 65536;

        // What an event on a use means.
        enum class _use_kind_t : uint32_t
        {
            relative = 0, // a directory the walk read: the event is its path in the watch and the event's name
            heard,        // a directory by its system path - the root, a target, a target's ancestor: that path and the name, to `_native_heard`
            root_above,   // an ancestor of the root: its own move or removal, or the root's name in the parent, loses the watch's events
        };

        struct _inotify_use_t
        {
            _watch_native_t *native;
            char *path; // relative to the watch's root, or the system's; owned
            _use_kind_t kind;
            uint32_t count; // the hearings it serves (a relative use is 1)
        };

        struct _inotify_entry_t
        {
            list_t<_inotify_use_t> uses;
        };

        struct _native_queue_t
        {
            allocator_t *allocator;
            int32_t notify; // the inotify descriptor; -1 until the first native watch
            int32_t stop;   // an eventfd: written once, at close
            thread_t thread;
            mutex_t mutex; // the table's, and `dead`
            map_t<int32_t, _inotify_entry_t> table;
            uint8_t *buffer; // the thread's alone, _READ_BYTES, aligned as the kernel writes records
            bool failed;     // inotify could not be made: every watch of this watcher polled
            bool dead;       // the thread met a failure that will not pass and ended: every watch of it falls to the poll
        };

        // One use a hearing made, and the descriptor it was made on: taken out by it, never asked of the kernel again -
        // asking would make a watch the kernel had already dropped.
        struct _hearing_use_t
        {
            char *path;
            int32_t descriptor;
            _use_kind_t kind;
        };

        // The root's or a target's hearing: its directory's own use (`own`, where it was made) and its ancestors'. A
        // file's is its own use alone, with what it was made on: another file at its path is not it.
        struct _linux_hearing_t
        {
            char *path;
            list_t<_hearing_use_t> uses;
            bool own; // the directory's own watch was made: uses[0]
            dev_t device;
            ino_t inode;
        };

        struct _native_source_t
        {
            _linux_hearing_t root;                // a recursive watch's root, or the directory a watch that is not recursive hears now
            map_t<string_t, int32_t> directories; // a directory of the watch read by the walk -> its descriptor; keys owned; under the native's mutex
            list_t<_linux_hearing_t> targets;     // the main thread's alone
            list_t<_linux_hearing_t> entries;     // directories dormant links' targets lie in, their own watch alone; the main thread's
            list_t<_linux_hearing_t> files;       // a single path's file, its own watch; the main thread's
        };

        // ---- the table, under its mutex --------------------------------------------------------------

        // Not an errno: the room for a hearing refused. Taken as the limit is - the whole watch falls back to
        // the poll, said - never as a directory gone, which would leave it deaf unsaid.
        constexpr int _ROOM_REFUSED = -1;

        // A hearing that cannot be made for a reason that is not the path gone: the limit, or its room refused.
        static bool _hearing_refused(int failed) { return failed == ENOSPC || failed == _ROOM_REFUSED; }
        static const char *_hearing_refusal(int failed) { return failed == _ROOM_REFUSED ? "the room to hear it was refused" : "inotify's watches are used up (fs.inotify.max_user_watches)"; }

        // The use (`native`, `path`, `kind`) on the directory at `full_path`, made or - a hearing's - counted again. 0, or
        // the errno of inotify_add_watch. **The mutex is taken before the kernel's watch is made**: the
        // thread dispatches the new descriptor's records under it, an IN_IGNORED for a directory gone at once among
        // them, so none is dispatched before the descriptor's entry exists - and none leaves an entry for a dead one.
        // `_ROOM_REFUSED` where a room was refused: the use's path asked before the kernel's watch is made, and
        // a watch made that no entry could record taken back - never a kernel watch whose events reach no one.
        static int _use_add(_native_queue_t *queue, _watch_native_t *native, const char *full_path, string_t path, _use_kind_t kind, uint32_t mask, int32_t *descriptor)
        {
            char *copy = (char *)allocate(queue->allocator, path.length + 1, 1);
            if (!copy)
            {
                return _ROOM_REFUSED;
            }
            memcpy(copy, path.data, path.length);
            copy[path.length] = 0;
            lock(queue->mutex);
            int made = inotify_add_watch(queue->notify, full_path, mask | IN_MASK_ADD);
            if (made < 0)
            {
                int code = errno;
                unlock(queue->mutex);
                pyco::free(queue->allocator, copy, path.length + 1);
                return code;
            }
            *descriptor = made;
            _inotify_entry_t *entry = map_get(&queue->table, (int32_t)made);
            if (!entry)
            {
                _inotify_entry_t fresh = {};
                list_init(&fresh.uses, queue->allocator);
                entry = map_set(&queue->table, (int32_t)made, fresh);
                if (!entry)
                {
                    inotify_rm_watch(queue->notify, made); // no entry had it: no use of anyone's is on it
                    unlock(queue->mutex);
                    pyco::free(queue->allocator, copy, path.length + 1);
                    return _ROOM_REFUSED;
                }
            }
            bool found = false;
            for (uint32_t index = 0; index < entry->uses.length && !found; index++)
            {
                _inotify_use_t *use = &entry->uses.data[index];
                if (use->native == native && use->kind == kind && string_equals(string(use->path), path))
                {
                    use->count += kind == _use_kind_t::relative ? 0 : 1;
                    found = true;
                }
            }
            if (found)
            {
                pyco::free(queue->allocator, copy, path.length + 1); // counted again: its path is the first use's
            }
            else if (!list_push(&entry->uses, _inotify_use_t{native, copy, kind, 1}))
            {
                if (entry->uses.length == 0)
                {
                    inotify_rm_watch(queue->notify, made); // its IN_IGNORED finds no entry
                    list_free(&entry->uses);
                    map_remove(&queue->table, (int32_t)made);
                }
                unlock(queue->mutex);
                pyco::free(queue->allocator, copy, path.length + 1);
                return _ROOM_REFUSED;
            }
            unlock(queue->mutex);
            return 0;
        }

        // The use taken out - a hearing's counted down - and the kernel's watch removed with its last use. A descriptor
        // the kernel removed already (IN_IGNORED) is no longer in the table: nothing to do. inotify_rm_watch failing is
        // its watch gone already (EINVAL: the directory removed between its IN_IGNORED and here), and nothing to undo.
        static void _use_drop(_native_queue_t *queue, _watch_native_t *native, int32_t descriptor, string_t path, _use_kind_t kind)
        {
            lock(queue->mutex);
            _inotify_entry_t *entry = map_get(&queue->table, descriptor);
            for (uint32_t index = 0; entry && index < entry->uses.length; index++)
            {
                _inotify_use_t *use = &entry->uses.data[index];
                if (use->native != native || use->kind != kind || !string_equals(string(use->path), path))
                {
                    continue;
                }
                if (kind != _use_kind_t::relative && --use->count > 0)
                {
                    break;
                }
                pyco::free(queue->allocator, use->path, strlen(use->path) + 1);
                entry->uses.data[index] = entry->uses.data[--entry->uses.length];
                break;
            }
            if (entry && entry->uses.length == 0)
            {
                inotify_rm_watch(queue->notify, descriptor); // its IN_IGNORED finds no entry
                list_free(&entry->uses);
                map_remove(&queue->table, descriptor);
            }
            unlock(queue->mutex);
        }

        static void _entry_free(_native_queue_t *queue, _inotify_entry_t *entry)
        {
            for (uint32_t index = 0; index < entry->uses.length; index++)
            {
                pyco::free(queue->allocator, entry->uses.data[index].path, strlen(entry->uses.data[index].path) + 1);
            }
            list_free(&entry->uses);
        }

        // ---- a hearing: a root's or a target's ---------------------------------------------------------

        static void _hearing_release(watcher_slot_t *watcher, _watch_native_t *native, _linux_hearing_t *hearing)
        {
            for (uint32_t index = 0; index < hearing->uses.length; index++)
            {
                const _hearing_use_t *use = &hearing->uses.data[index];
                _use_drop(watcher->queue, native, use->descriptor, string(use->path), use->kind);
                pyco::free(watcher->allocator, use->path, strlen(use->path) + 1);
            }
            list_free(&hearing->uses);
            if (hearing->path)
            {
                pyco::free(watcher->allocator, hearing->path, strlen(hearing->path) + 1);
            }
            *hearing = {};
        }

        // A use the table holds, recorded in the hearing too, or - its room refused - taken out of the table
        // again: false then, and the caller lets the hearing go.
        static bool _hearing_use_kept(watcher_slot_t *watcher, _watch_native_t *native, _linux_hearing_t *hearing, const char *path, int32_t descriptor, _use_kind_t kind)
        {
            char *copy = string_duplicate(watcher->allocator, path);
            if (copy && list_push(&hearing->uses, _hearing_use_t{copy, descriptor, kind}))
            {
                return true;
            }
            if (copy)
            {
                pyco::free(watcher->allocator, copy, strlen(copy) + 1);
            }
            _use_drop(watcher->queue, native, descriptor, string(path), kind);
            return false;
        }

        // A hearing made, kept in `hearings` and named in `started` (null: none to name): both rooms asked first. False on
        // a refusal: nothing kept, and the caller lets the hearing go.
        static bool _hearing_kept(const _linux_hearing_t *hearing, list_t<_linux_hearing_t> *hearings, list_t<const char *> *started)
        {
            if ((started && !list_reserve_more(started, 1)) || !list_push(hearings, *hearing))
            {
                return false;
            }
            if (started)
            {
                started->data[started->length++] = hearing->path; // its room reserved above
            }
            return true;
        }

        // Every watch of it still in the table: not dead. A watch the kernel dropped (IN_IGNORED) is gone from it, and a
        // descriptor is not given again (the kernel's are cyclic), so its absence is its death.
        static bool _hearing_alive(_native_queue_t *queue, _watch_native_t *native, const _linux_hearing_t *hearing)
        {
            if (!hearing->own)
            {
                return false;
            }
            lock(queue->mutex);
            bool alive = true;
            for (uint32_t index = 0; index < hearing->uses.length && alive; index++)
            {
                const _hearing_use_t *wanted = &hearing->uses.data[index];
                const _inotify_entry_t *entry = map_get(&queue->table, wanted->descriptor);
                alive = false;
                for (uint32_t use = 0; entry && use < entry->uses.length && !alive; use++)
                {
                    alive = entry->uses.data[use].native == native && entry->uses.data[use].kind == wanted->kind && strcmp(entry->uses.data[use].path, wanted->path) == 0;
                }
            }
            unlock(queue->mutex);
            return alive;
        }

        // A hearing made: the directory's own watch (`mask`), then each ancestor to "/" - a target's for its own move or
        // removal, the root's as well for the root's name in its parent. 0, or the errno that failed it, nothing then left
        // made: the directory's own refused, or **any of them refused for the limit** (ENOSPC). A root's
        // own watch refused for being gone still has its ancestors made, so its return is heard; an ancestor gone or not
        // readable is a move not heard, not a hearing that fails.
        static int _hearing_made(watcher_slot_t *watcher, _watch_native_t *native, const char *path, bool root, uint32_t mask, _linux_hearing_t *hearing)
        {
            *hearing = {};
            hearing->path = string_duplicate(watcher->allocator, path);
            list_init(&hearing->uses, watcher->allocator);
            if (!hearing->path)
            {
                return _ROOM_REFUSED;
            }
            int32_t descriptor = -1;
            int failed = _use_add(watcher->queue, native, path, string(path), _use_kind_t::heard, mask, &descriptor);
            if (failed == 0)
            {
                hearing->own = true;
                if (!_hearing_use_kept(watcher, native, hearing, path, descriptor, _use_kind_t::heard))
                {
                    _hearing_release(watcher, native, hearing);
                    return _ROOM_REFUSED;
                }
            }
            else if (_hearing_refused(failed) || !root)
            {
                _hearing_release(watcher, native, hearing);
                return failed;
            }
            string_t at = string(path);
            bool parent = true;
            while (at.length > 1)
            {
                at = path_directory(at);
                if (at.length == 0)
                {
                    at = string("/");
                }
                char ancestor[MAXIMUM_PATH];
                snprintf(ancestor, sizeof(ancestor), "%.*s", (int)at.length, at.data);
                _use_kind_t kind = root ? _use_kind_t::root_above : _use_kind_t::heard;
                uint32_t mask = root && parent ? _PARENT_MASK : _ABOVE_MASK;
                parent = false;
                int refused = _use_add(watcher->queue, native, ancestor, string(ancestor), kind, mask, &descriptor);
                if (_hearing_refused(refused))
                {
                    _hearing_release(watcher, native, hearing);
                    return refused;
                }
                if (refused == 0 && !_hearing_use_kept(watcher, native, hearing, ancestor, descriptor, kind))
                {
                    _hearing_release(watcher, native, hearing);
                    return _ROOM_REFUSED;
                }
            }
            return failed;
        }

        // ---- the thread --------------------------------------------------------------------------------

        // Every watch of the watcher loses its events: walked whole. Under the table's mutex.
        static void _lose_all(_native_queue_t *queue)
        {
            for (uint32_t slot = 0; map_next(&queue->table, &slot); slot++)
            {
                const _inotify_entry_t *entry = &queue->table.values[slot];
                for (uint32_t index = 0; index < entry->uses.length; index++)
                {
                    _native_lost(entry->uses.data[index].native);
                }
            }
        }

        // Whether `name` in the directory `directory` is the watch's root.
        static bool _names_root(const char *directory, string_t name, const char *root)
        {
            size_t length = strlen(directory);
            bool slash = !(length == 1 && directory[0] == '/'); // "/" and a name are "/name"
            size_t root_length = strlen(root);
            return name.length && root_length == length + (slash ? 1 : 0) + name.length && memcmp(root, directory, length) == 0 && (!slash || root[length] == '/') &&
                   memcmp(root + length + (slash ? 1 : 0), name.data, name.length) == 0;
        }

        // One record to the watches it belongs to. Under the table's mutex. True where a path in a watch was news, for the
        // thread's own wake: `_native_heard` wakes the loop itself, and the events lost are a wake of their own.
        static bool _dispatch(_native_queue_t *queue, const _inotify_record_t *record)
        {
            if (record->mask & IN_Q_OVERFLOW)
            {
                _lose_all(queue);
                return true;
            }
            _inotify_entry_t *entry = map_get(&queue->table, record->descriptor);
            if (!entry)
            {
                return false; // a watch taken out with its events still queued
            }
            if (record->mask & IN_IGNORED)
            {
                // The kernel removed the watch: its directory is gone, or unmounted. A walked directory's forgetting is
                // the core's, by the reconciliation its own events asked for; a hearing's is its death, told now - the
                // root's, or one above it, the watch's events lost; a target's, its links asked again.
                for (uint32_t index = 0; index < entry->uses.length; index++)
                {
                    const _inotify_use_t *use = &entry->uses.data[index];
                    if (use->kind == _use_kind_t::root_above || (use->kind == _use_kind_t::heard && strcmp(use->path, use->native->root) == 0))
                    {
                        _native_lost(use->native);
                    }
                    else if (use->kind == _use_kind_t::heard)
                    {
                        const char *paths[] = {use->path};
                        _native_heard(use->native, paths, 1);
                    }
                }
                _entry_free(queue, entry);
                map_remove(&queue->table, record->descriptor);
                return true;
            }
            bool news = false;
            for (uint32_t index = 0; index < entry->uses.length; index++)
            {
                const _inotify_use_t *use = &entry->uses.data[index];
                if (use->kind == _use_kind_t::relative)
                {
                    news = _native_relative(use->native, string(use->path), record->name) || news;
                    continue;
                }
                if (use->kind == _use_kind_t::root_above)
                {
                    // its own move or removal, or the root's name made or gone in it: the path to the root changed
                    if (record->name.length == 0 || _names_root(use->path, record->name, use->native->root))
                    {
                        _native_lost(use->native);
                        news = true;
                    }
                    continue;
                }
                char path[MAXIMUM_PATH];
                int written = record->name.length ? snprintf(path, sizeof(path), "%s/%.*s", use->path, (int)record->name.length, record->name.data) : snprintf(path, sizeof(path), "%s", use->path);
                if (written <= 0 || (size_t)written >= sizeof(path))
                {
                    _native_lost(use->native); // a path too long to ask about: an event lost, as Windows' are
                    news = true;
                    continue;
                }
                const char *paths[] = {path};
                _native_heard(use->native, paths, 1);
            }
            return news;
        }

        // **The queue fails**: a failure that will not pass, said once. Every watch loses its events, and
        // its next walk finds the queue dead and falls back to the poll.
        static int32_t _queue_fail(_native_queue_t *queue, int code)
        {
            log_error("filesystem: the watcher's inotify thread failed (%s): its watches fall back to the poll", strerror(code));
            lock(queue->mutex);
            queue->dead = true;
            _lose_all(queue);
            unlock(queue->mutex);
            application::_wake();
            return 1;
        }

        static int32_t _inotify_thread(void *user_data)
        {
            _native_queue_t *queue = (_native_queue_t *)user_data;
            for (;;)
            {
                struct pollfd waits[2] = {{queue->notify, POLLIN, 0}, {queue->stop, POLLIN, 0}};
                if (poll(waits, 2, -1) < 0)
                {
                    if (errno == EINTR)
                    {
                        continue;
                    }
                    if (errno == ENOMEM)
                    {
                        thread_sleep(10); // the kernel's memory, short for now: asked again, not spun on
                        continue;
                    }
                    return _queue_fail(queue, errno);
                }
                if (waits[1].revents)
                {
                    return 0;
                }
                if (waits[0].revents & (POLLERR | POLLNVAL))
                {
                    return _queue_fail(queue, EBADF);
                }
                bool heard = false;
                for (;;)
                {
                    ssize_t got = read(queue->notify, queue->buffer, _READ_BYTES);
                    if (got < 0 && errno == EINTR)
                    {
                        continue;
                    }
                    if (got < 0 && errno != EAGAIN)
                    {
                        return _queue_fail(queue, errno);
                    }
                    if (got <= 0)
                    {
                        break; // EAGAIN: all read
                    }
                    lock(queue->mutex);
                    size_t offset = 0;
                    _inotify_record_t record = {};
                    for (;;)
                    {
                        _buffer_read_t read = _inotify_next(queue->buffer, (size_t)got, &offset, &record);
                        if (read == _buffer_read_t::end)
                        {
                            break;
                        }
                        if (read == _buffer_read_t::malformed)
                        {
                            _lose_all(queue);
                            heard = true;
                            break;
                        }
                        heard = _dispatch(queue, &record) || heard;
                    }
                    unlock(queue->mutex);
                }
                if (heard)
                {
                    application::_wake(); // the relative paths' news, once for the batch; `_native_heard` wakes for its own
                }
            }
        }

        // The descriptor, the eventfd and the thread, made with the watcher's first native watch. False - said once -
        // where the system refused, or the thread has failed since: every watch of this watcher is polled.
        static bool _queue_made(watcher_slot_t *watcher)
        {
            _native_queue_t *queue = watcher->queue;
            if (queue->notify >= 0)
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
            queue->notify = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
            queue->stop = queue->notify >= 0 ? eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK) : -1;
            if (queue->stop >= 0)
            {
                queue->buffer = (uint8_t *)allocate(queue->allocator, _READ_BYTES, alignof(inotify_event));
            }
            if (queue->stop >= 0 && !queue->buffer)
            {
                // Its room refused: this watch polled, said, and the next native watch asks again - not a queue
                // that has failed for good, as one the system refused is.
                log_info("filesystem: the room for inotify's reading was refused: this watch is polled");
                ::close(queue->stop);
                ::close(queue->notify);
                queue->notify = -1;
                queue->stop = -1;
                return false;
            }
            if (queue->stop >= 0)
            {
                queue->thread = thread_create(_inotify_thread, queue, "pyco watcher");
            }
            if (queue->stop < 0 || !is_valid(queue->thread))
            {
                log_info("filesystem: inotify cannot be used (%s): this watcher's watches are polled", strerror(errno));
                if (queue->buffer)
                {
                    pyco::free(queue->allocator, queue->buffer, _READ_BYTES);
                    queue->buffer = nullptr;
                }
                if (queue->stop >= 0)
                {
                    ::close(queue->stop);
                }
                if (queue->notify >= 0)
                {
                    ::close(queue->notify);
                }
                queue->notify = -1;
                queue->stop = -1;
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

        // ---- the seam ----------------------------------------------------------------------------------

        _hearing_t _source_hearing(const char *directory)
        {
            struct statfs volume = {};
            // f_type is a signed word on 32-bit systems: compared as the 32 bits magic.h gives
            return statfs(directory, &volume) == 0 && _inotify_hears_volume((uint32_t)volume.f_type) ? _hearing_t::local : _hearing_t::not_local;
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
            queue->notify = -1;
            queue->stop = -1;
            queue->mutex = mutex_create();
            map_init(&queue->table, watcher->allocator, 64); // a first room: a refused one is asked again by each `map_set`
            watcher->queue = queue;
            return true;
        }

        // Every watch was released before, so the table is empty: the thread is stopped - or ended already, its queue
        // failed - then everything goes.
        void _queue_close(watcher_slot_t *watcher)
        {
            _native_queue_t *queue = watcher->queue;
            if (queue->notify >= 0)
            {
                uint64_t one = 1;
                ssize_t written = -1;
                do
                {
                    written = write(queue->stop, &one, sizeof(one));
                } while (written < 0 && errno == EINTR);
                // An eventfd's write fails only on a descriptor that is not one, or a counter at its maximum, which one
                // write to a fresh one never reaches: either is a defect here, said and asserted.
                if (written != (ssize_t)sizeof(one))
                {
                    log_error("filesystem: the watcher's thread could not be told to stop (%s)", strerror(errno));
                }
                PYCO_ASSERT(written == (ssize_t)sizeof(one) || _queue_dead(queue));
                thread_join(queue->thread);
                ::close(queue->stop);
                ::close(queue->notify); // and every kernel watch with it
                pyco::free(queue->allocator, queue->buffer, _READ_BYTES);
            }
            for (uint32_t slot = 0; map_next(&queue->table, &slot); slot++)
            {
                _entry_free(queue, &queue->table.values[slot]);
            }
            map_free(&queue->table);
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
            _native_source_t *source = (_native_source_t *)allocate(watcher->allocator, sizeof(_native_source_t));
            if (!source)
            {
                log_info("filesystem::watch(%s): the room to hear it was refused: watched by polling", native->root);
                return false;
            }
            *source = {};
            map_init(&source->directories, watcher->allocator, 64);
            list_init(&source->targets, watcher->allocator);
            list_init(&source->entries, watcher->allocator);
            list_init(&source->files, watcher->allocator);
            native->source = source;
            if (!native->recursive)
            {
                return true; // heard by what the core asks of `_source_shallow`, right after
            }
            // The root as the system names it, heard with its path: its events are mapped by `_native_heard` as FSEvents'
            // are, and its ancestors' say the path to it changed. Its subdirectories are the walk's.
            int failed = _hearing_made(watcher, native, native->root, true, _DIRECTORY_MASK, &source->root);
            if (failed || !source->root.own)
            {
                if (_hearing_refused(failed))
                {
                    log_info("filesystem::watch(%s): %s: watched by polling", native->root, _hearing_refusal(failed));
                }
                _hearing_release(watcher, native, &source->root);
                map_free(&source->directories);
                list_free(&source->targets);
                list_free(&source->entries);
                list_free(&source->files);
                pyco::free(watcher->allocator, source, sizeof(_native_source_t));
                native->source = nullptr;
                return false;
            }
            return true;
        }

        bool _source_directory(watcher_slot_t *watcher, _watch_native_t *native, string_t relative, const char *full_path, const char **why)
        {
            if (_queue_dead(watcher->queue))
            {
                *why = "the watcher's inotify thread failed";
                return false;
            }
            _native_source_t *source = native->source;
            if (relative.length == 0 && !native->recursive)
            {
                return true; // its directory is `_source_shallow`'s, which the core asks after the walk
            }
            if (relative.length == 0)
            {
                // The root, at every whole walk: its hearing made again where it died (removed, moved, its path changed)
                // and a directory stands there again; where none does, its ancestors still hear it come back. On the main
                // thread alone: a walk's start is heard before `open`, never by the walk's hook.
                if (!_hearing_alive(watcher->queue, native, &source->root))
                {
                    _hearing_release(watcher, native, &source->root);
                    int failed = _hearing_made(watcher, native, native->root, true, _DIRECTORY_MASK, &source->root);
                    if (_hearing_refused(failed))
                    {
                        *why = _hearing_refusal(failed);
                        return false;
                    }
                }
                return true;
            }
            int32_t descriptor = -1;
            // A watch that follows no link adds its directories with IN_DONT_FOLLOW: one replaced by a link between the
            // walk finding it and its listing is never watched through it (parcel-watcher adds every watch so). Under the
            // table's mutex alone, taken and let go by `_use_add`.
            int failed = _use_add(watcher->queue, native, full_path, relative, _use_kind_t::relative, _DIRECTORY_MASK | (native->follow_links ? 0u : (uint32_t)IN_DONT_FOLLOW), &descriptor);
            if (_hearing_refused(failed))
            {
                *why = _hearing_refusal(failed);
                return false;
            }
            if (failed)
            {
                return true; // EACCES, ENOENT, ENOTDIR: no listing of it either, and its parent's watch hears it
            }
            // The record, under the native's mutex, the table's let go. The same path, another directory (one moved in
            // under a known name): the old one's use goes, once the native's is let go too.
            int32_t replaced = -1;
            lock(native->mutex);
            int32_t *known = map_get(&source->directories, relative);
            if (known && *known != descriptor)
            {
                replaced = *known;
                *known = descriptor;
            }
            bool recorded = true;
            if (!known)
            {
                char *copy = (char *)allocate(watcher->allocator, relative.length + 1, 1);
                if (copy)
                {
                    memcpy(copy, relative.data, relative.length);
                    copy[relative.length] = 0;
                }
                recorded = copy && map_set(&source->directories, string_t{copy, relative.length}, descriptor);
                if (copy && !recorded)
                {
                    pyco::free(watcher->allocator, copy, relative.length + 1);
                }
            }
            unlock(native->mutex);
            if (replaced >= 0)
            {
                _use_drop(watcher->queue, native, replaced, relative, _use_kind_t::relative);
            }
            if (!recorded)
            {
                // A watch no record names could never be forgotten: taken out again, and the whole watch polled.
                _use_drop(watcher->queue, native, descriptor, relative, _use_kind_t::relative);
                *why = _hearing_refusal(_ROOM_REFUSED);
                return false;
            }
            return true;
        }

        void _source_forget(watcher_slot_t *watcher, _watch_native_t *native, string_t relative)
        {
            _native_source_t *source = native->source;
            // The records taken out under the native's mutex - a worker of the pool may be hearing a directory - then
            // their uses dropped under the table's, the native's let go (the lock order). A directory's watch is made
            // before its children's and forgotten with them: no watch at the path, none under it - a file's removal costs
            // one lookup.
            // Their room is every record's, asked before the lock: a worker may add records meanwhile, so one
            // more than there were then is room asked again. Refused, nothing is forgotten - a record of a directory gone
            // is one whose watch the kernel dropped already - and the source keeps it until it stops.
            list_t<string_t> gone = {};
            list_t<int32_t> descriptors = {};
            list_init(&gone, allocator_temporary());
            list_init(&descriptors, allocator_temporary());
            for (;;)
            {
                lock(native->mutex);
                uint32_t records = source->directories.length;
                unlock(native->mutex);
                if (!list_reserve(&gone, records) || !list_reserve(&descriptors, records))
                {
                    log_info("filesystem::watch(%s): the room to forget %.*s was refused", native->root, (int)relative.length, relative.data);
                    return;
                }
                lock(native->mutex);
                if (source->directories.length <= gone.capacity)
                {
                    break; // held: the lock is kept for the taking below
                }
                unlock(native->mutex);
            }
            if (!relative.length || map_get(&source->directories, relative))
            {
                for (uint32_t slot = 0; map_next(&source->directories, &slot); slot++)
                {
                    string_t key = source->directories.keys[slot];
                    string_t rest = {};
                    if (_under(key.data, key.length, relative.data, relative.length, &rest))
                    {
                        gone.data[gone.length++] = key; // their room reserved above, for every record
                        descriptors.data[descriptors.length++] = source->directories.values[slot];
                    }
                }
                for (uint32_t index = 0; index < gone.length; index++)
                {
                    map_remove(&source->directories, gone.data[index]); // the key's characters stay until below
                }
            }
            unlock(native->mutex);
            for (uint32_t index = 0; index < gone.length; index++)
            {
                _use_drop(watcher->queue, native, descriptors.data[index], gone.data[index], _use_kind_t::relative);
                pyco::free(watcher->allocator, (void *)gone.data[index].data, gone.data[index].length + 1);
            }
        }

        bool _source_targets(watcher_slot_t *watcher, _watch_native_t *native, const list_t<const char *> *needed, list_t<const char *> *started, const char **unheard, const char **why)
        {
            _native_source_t *source = native->source;
            if (_queue_dead(watcher->queue))
            {
                *unheard = native->root;
                *why = "the watcher's inotify thread failed";
                return false;
            }
            // Those no longer needed, and those dead - their directory replaced or gone - let go: a dead one needed is made
            // again below where its directory stands.
            for (uint32_t index = 0; index < source->targets.length;)
            {
                bool kept = false;
                for (uint32_t want = 0; want < needed->length && !kept; want++)
                {
                    kept = strcmp(needed->data[want], source->targets.data[index].path) == 0;
                }
                if (kept && _hearing_alive(watcher->queue, native, &source->targets.data[index]))
                {
                    index++;
                    continue;
                }
                _hearing_release(watcher, native, &source->targets.data[index]);
                source->targets.data[index] = source->targets.data[--source->targets.length];
            }
            for (uint32_t want = 0; want < needed->length; want++)
            {
                bool running = false;
                for (uint32_t index = 0; index < source->targets.length && !running; index++)
                {
                    running = strcmp(needed->data[want], source->targets.data[index].path) == 0;
                }
                if (running)
                {
                    continue;
                }
                if (_source_hearing(needed->data[want]) != _hearing_t::local)
                {
                    *unheard = needed->data[want];
                    *why = "not a volume inotify hears";
                    return false;
                }
                _linux_hearing_t hearing = {};
                int failed = _hearing_made(watcher, native, needed->data[want], false, _DIRECTORY_MASK, &hearing);
                if (!_hearing_refused(failed) && failed)
                {
                    continue; // gone, or not readable: the link's own reconciliation drops its record
                }
                if (!failed && !_hearing_kept(&hearing, &source->targets, started))
                {
                    _hearing_release(watcher, native, &hearing);
                    failed = _ROOM_REFUSED;
                }
                if (failed)
                {
                    *unheard = needed->data[want];
                    *why = _hearing_refusal(failed);
                    return false;
                }
            }
            return true;
        }

        // A directory a dormant link's target lies in, heard by its own watch alone (`_ENTRIES_MASK`), shared through the
        // table and counted as a hearing's uses are; its death is IN_IGNORED, the watch gone from the table, and it is made
        // again here. Its events name the directory and the entry, which the core maps only at or above a target.
        bool _source_entries(watcher_slot_t *watcher, _watch_native_t *native, const list_t<const char *> *needed, list_t<const char *> *started, const char **unheard, const char **why)
        {
            _native_source_t *source = native->source;
            if (_queue_dead(watcher->queue))
            {
                *unheard = native->root;
                *why = "the watcher's inotify thread failed";
                return false;
            }
            for (uint32_t index = 0; index < source->entries.length;)
            {
                bool wanted = false;
                for (uint32_t want = 0; want < needed->length && !wanted; want++)
                {
                    wanted = strcmp(needed->data[want], source->entries.data[index].path) == 0;
                }
                if (wanted && _hearing_alive(watcher->queue, native, &source->entries.data[index]))
                {
                    index++;
                    continue;
                }
                _hearing_release(watcher, native, &source->entries.data[index]);
                source->entries.data[index] = source->entries.data[--source->entries.length];
            }
            for (uint32_t want = 0; want < needed->length; want++)
            {
                bool running = false;
                for (uint32_t index = 0; index < source->entries.length && !running; index++)
                {
                    running = strcmp(needed->data[want], source->entries.data[index].path) == 0;
                }
                if (running)
                {
                    continue;
                }
                if (_source_hearing(needed->data[want]) != _hearing_t::local)
                {
                    *unheard = needed->data[want];
                    *why = "not a volume inotify hears";
                    return false;
                }
                _linux_hearing_t hearing = {};
                hearing.path = string_duplicate(watcher->allocator, needed->data[want]);
                list_init(&hearing.uses, watcher->allocator);
                int32_t descriptor = -1;
                int failed = hearing.path ? _use_add(watcher->queue, native, hearing.path, string(hearing.path), _use_kind_t::heard, _ENTRIES_MASK, &descriptor) : _ROOM_REFUSED;
                if (failed == 0)
                {
                    hearing.own = true;
                    if (!_hearing_use_kept(watcher, native, &hearing, hearing.path, descriptor, _use_kind_t::heard) || !_hearing_kept(&hearing, &source->entries, started))
                    {
                        failed = _ROOM_REFUSED;
                    }
                }
                if (failed)
                {
                    _hearing_release(watcher, native, &hearing);
                    if (_hearing_refused(failed))
                    {
                        *unheard = needed->data[want];
                        *why = _hearing_refusal(failed);
                        return false;
                    }
                    continue; // gone, or not readable: the event that took it asks the link again
                }
            }
            return true;
        }

        // A hearing's own record freed - its uses already gone from the table.
        static void _hearing_strings_free(watcher_slot_t *watcher, _linux_hearing_t *hearing)
        {
            for (uint32_t use = 0; use < hearing->uses.length; use++)
            {
                pyco::free(watcher->allocator, hearing->uses.data[use].path, strlen(hearing->uses.data[use].path) + 1);
            }
            list_free(&hearing->uses);
            if (hearing->path)
            {
                pyco::free(watcher->allocator, hearing->path, strlen(hearing->path) + 1);
            }
        }

        // Every use of the watch's taken out under one hold of the table's mutex: the thread, which dispatches a read's
        // records under it, never reaches `native` afterwards.
        void _source_stop(watcher_slot_t *watcher, _watch_native_t *native)
        {
            _native_queue_t *queue = watcher->queue;
            // An entry left with no use goes as the table is walked: `map_remove` leaves a tombstone and moves nothing, so
            // the walk goes on - and needs no room, as a stop must not.
            lock(queue->mutex);
            for (uint32_t slot = 0; map_next(&queue->table, &slot); slot++)
            {
                _inotify_entry_t *entry = &queue->table.values[slot];
                for (uint32_t index = 0; index < entry->uses.length;)
                {
                    if (entry->uses.data[index].native != native)
                    {
                        index++;
                        continue;
                    }
                    pyco::free(queue->allocator, entry->uses.data[index].path, strlen(entry->uses.data[index].path) + 1);
                    entry->uses.data[index] = entry->uses.data[--entry->uses.length];
                }
                if (entry->uses.length == 0)
                {
                    int32_t descriptor = queue->table.keys[slot];
                    inotify_rm_watch(queue->notify, descriptor);
                    list_free(&entry->uses);
                    map_remove(&queue->table, descriptor);
                }
            }
            unlock(queue->mutex);
            // The hearings' own records: their uses went from the table above, so only their strings are freed.
            _native_source_t *source = native->source;
            _hearing_strings_free(watcher, &source->root);
            list_t<_linux_hearing_t> *lists[] = {&source->targets, &source->entries, &source->files};
            for (uint32_t list = 0; list < PYCO_COUNT_OF(lists); list++)
            {
                for (uint32_t index = 0; index < lists[list]->length; index++)
                {
                    _hearing_strings_free(watcher, &lists[list]->data[index]);
                }
            }
            for (uint32_t slot = 0; map_next(&source->directories, &slot); slot++)
            {
                pyco::free(watcher->allocator, (void *)source->directories.keys[slot].data, source->directories.keys[slot].length + 1);
            }
            map_free(&source->directories);
            list_free(&source->targets);
            list_free(&source->entries);
            list_free(&source->files);
            pyco::free(watcher->allocator, source, sizeof(_native_source_t));
            native->source = nullptr;
        }

        // A watch's file hearing: made with what it was made on, for the next asking to compare.
        static int _file_hearing_made(watcher_slot_t *watcher, _watch_native_t *native, const char *path, _linux_hearing_t *hearing)
        {
            *hearing = {};
            struct stat made = {};
            if (stat(path, &made) != 0)
            {
                return errno;
            }
            int32_t descriptor = -1;
            int failed = _use_add(watcher->queue, native, path, string(path), _use_kind_t::heard, _FILE_MASK, &descriptor);
            if (failed)
            {
                return failed;
            }
            hearing->path = string_duplicate(watcher->allocator, path);
            list_init(&hearing->uses, watcher->allocator);
            if (!hearing->path || !_hearing_use_kept(watcher, native, hearing, path, descriptor, _use_kind_t::heard))
            {
                if (!hearing->path)
                {
                    _use_drop(watcher->queue, native, descriptor, string(path), _use_kind_t::heard);
                }
                _hearing_release(watcher, native, hearing);
                return _ROOM_REFUSED;
            }
            hearing->own = true;
            hearing->device = made.st_dev;
            hearing->inode = made.st_ino;
            return 0;
        }

        // Alive, and what stands at its path the very file it was made on.
        static bool _file_hearing_holds(_native_queue_t *queue, _watch_native_t *native, const _linux_hearing_t *hearing)
        {
            struct stat now_stat = {};
            return _hearing_alive(queue, native, hearing) && stat(hearing->path, &now_stat) == 0 && now_stat.st_dev == hearing->device && now_stat.st_ino == hearing->inode;
        }

        bool _source_shallow(watcher_slot_t *watcher, _watch_native_t *native, const char *heard, const list_t<const char *> *files, bool *moved, list_t<const char *> *started, const char **why)
        {
            _native_source_t *source = native->source;
            if (_queue_dead(watcher->queue))
            {
                *why = "the watcher's inotify thread failed";
                return false;
            }
            // The directory and the way above it, made again where it is another or has died. A directory's watch hears
            // its files' writes; a single path's directory its entries alone, the file heard by its own below.
            bool root_heard = strcmp(heard, native->root) == 0;
            uint32_t mask = root_heard && !native->single_name ? _DIRECTORY_MASK : _ENTRIES_MASK;
            if (!source->root.path || strcmp(source->root.path, heard) != 0 || !_hearing_alive(watcher->queue, native, &source->root))
            {
                _hearing_release(watcher, native, &source->root);
                *moved = true;
                int failed = _hearing_made(watcher, native, heard, false, mask, &source->root);
                if (_hearing_refused(failed))
                {
                    *why = _hearing_refusal(failed);
                    return false;
                }
                if (failed && failed != ENOENT && failed != ENOTDIR)
                {
                    *why = "inotify refused to watch it"; // standing and refused: asked again, it would be refused again
                    return false;
                }
                // Gone since it was looked at: nothing made, and the core looks again, one higher.
            }
            // A single path's file, made again where another stands at its path or it has died.
            for (uint32_t index = 0; index < source->files.length;)
            {
                bool wanted = false;
                for (uint32_t want = 0; native->single_name && want < files->length && !wanted; want++)
                {
                    wanted = strcmp(files->data[want], source->files.data[index].path) == 0;
                }
                if (wanted && _file_hearing_holds(watcher->queue, native, &source->files.data[index]))
                {
                    index++;
                    continue;
                }
                _hearing_release(watcher, native, &source->files.data[index]);
                source->files.data[index] = source->files.data[--source->files.length];
            }
            for (uint32_t want = 0; native->single_name && want < files->length; want++)
            {
                bool running = false;
                for (uint32_t index = 0; index < source->files.length && !running; index++)
                {
                    running = strcmp(files->data[want], source->files.data[index].path) == 0;
                }
                if (running)
                {
                    continue;
                }
                _linux_hearing_t hearing = {};
                int failed = _file_hearing_made(watcher, native, files->data[want], &hearing);
                if (failed == 0 && !_hearing_kept(&hearing, &source->files, started))
                {
                    _hearing_release(watcher, native, &hearing);
                    failed = _ROOM_REFUSED;
                }
                if (_hearing_refused(failed))
                {
                    *why = _hearing_refusal(failed);
                    return false;
                }
            }
            return true;
        }

        // The root's, and one for each outside target heard - the same count macOS's streams give, so the same cases
        // hold (to be confirmed at the first Linux build). A watch that is not
        // recursive has no root's: heard by a directory's watch, never recursively.
        uint32_t _source_count(const _watch_native_t *native) { return (native->recursive ? 1u : 0u) + native->source->targets.length; }
    } // namespace filesystem
} // namespace pyco
#endif
