// apple.cpp - the watcher's macOS half: the seam (internal.h) on FSEvents and GCD's vnode sources. One stream
// a recursive watch, file-level, over its root, and one over each directory outside the root that a followed link leads
// to; every stream and vnode source of a watcher calls back on one serial dispatch queue of the watcher's own. A callback
// hands the paths its events name to `_native_heard`, and nothing else happens on the queue.
//
// **Nothing is heard recursively that the watch does not ask to be** - a stream is recursive, and FSEvents has no mode
// for one directory alone:
// - a directory a dormant link's target lies in, outside the root, is heard for its entries alone by a vnode source
//   (`_source_entries`): a link to /nonexistent/deep would else have a stream on "/";
// - **a watch that is not recursive** (a single path, a directory with `recursive` false) is heard by
//   vnode sources alone (`_source_shallow`): its directory's entries, each directory above it for its own move, and each
//   file it holds for its own writes - a directory's vnode never tells of a file written in place in it. Past
//   WATCH_FILE_HEARINGS files - a vnode is a descriptor, and a GUI process's soft limit is 256 - the directory is heard by
//   a stream instead, said once: what it hands over below the directory's entries is dropped by the core
//   (`_native_heard`), before the pending set.

#include "internal.h"

#if defined(__APPLE__)
#include <CoreServices/CoreServices.h>
#include <dispatch/dispatch.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <unistd.h>

namespace pyco
{
    namespace filesystem
    {
        // A followed target outside the root, and outside every other such target: the stream that hears it.
        struct _target_stream_t
        {
            char *target;
            FSEventStreamRef stream;
        };

        // **A path heard by a vnode source** on the watcher's own queue - GCD's kqueue, no thread of ours - which tells
        // of what its mask asks and of nothing deeper: a directory's write event comes when an entry in it is made,
        // removed or renamed (a dormant link's directory, a shallow watch's), a file's when it is written.
        // Its handler hands its own path to the core, which asks what lies there again. Moved, removed or revoked, the
        // descriptor names that path no more: marked dead, its path handed over all the same, and made again by the next
        // asking of the seam. **What it was opened on is kept** (device and inode): a file replaced at its path - an
        // editor's save by rename, a link led elsewhere - is no longer what it hears, dead or not, and is made again too.
        struct _vnode_hearing_t
        {
            char *path;
            _watch_native_t *native;
            allocator_t *allocator;
            int descriptor;
            dev_t device;
            ino_t inode;
            dispatch_source_t source;
            dispatch_semaphore_t closed; // signalled by the cancel handler, once the descriptor is closed
            atomic_int32_t dead;
        };

        // A directory's entries made, removed or renamed in it, and its own going.
        constexpr uintptr_t _ENTRIES_EVENTS = DISPATCH_VNODE_WRITE | DISPATCH_VNODE_DELETE | DISPATCH_VNODE_RENAME | DISPATCH_VNODE_REVOKE;
        // A directory above what is heard: its own move or removal alone.
        constexpr uintptr_t _ABOVE_EVENTS = DISPATCH_VNODE_DELETE | DISPATCH_VNODE_RENAME | DISPATCH_VNODE_REVOKE;
        // A file: written in place, grown, its time or size set, a link to it made or gone, and its own going.
        constexpr uintptr_t _FILE_EVENTS = DISPATCH_VNODE_WRITE | DISPATCH_VNODE_EXTEND | DISPATCH_VNODE_ATTRIB | DISPATCH_VNODE_LINK | DISPATCH_VNODE_DELETE | DISPATCH_VNODE_RENAME | DISPATCH_VNODE_REVOKE;

        struct _native_source_t
        {
            FSEventStreamRef stream;            // the root's: a recursive watch's, or one that is not past WATCH_FILE_HEARINGS; else null
            list_t<_target_stream_t> targets;   // the main thread's alone
            list_t<_vnode_hearing_t *> entries; // dormant links' directories; the main thread's alone, each read by its own handler on the queue
            _vnode_hearing_t *shallow;          // a watch that is not recursive: the directory it hears now, its entries
            list_t<_vnode_hearing_t *> above;   // ... each directory above that one, to "/", for its own move: those that could be opened
            char above_of[MAXIMUM_PATH];        // ... the directory they were made for, "" none
            list_t<_vnode_hearing_t *> files;   // ... each file it holds, for its writes
            bool past_said;                     // ... past WATCH_FILE_HEARINGS, said once
        };

        struct _native_queue_t
        {
            dispatch_queue_t queue; // every native stream of this watcher calls back on it, one at a time
        };

        static void _native_callback(ConstFSEventStreamRef stream, void *user_data, size_t count, void *event_paths, const FSEventStreamEventFlags *flags, const FSEventStreamEventId *ids)
        {
            PYCO_UNUSED(stream);
            PYCO_UNUSED(ids);
            // Every event names the root or a path under it, and a path's reconciliation asks what it is now - a
            // directory's is its walk - so no flag needs handling of its own, **but those that say events were lost at
            // the root**. FSEvents.h (the SDK's, 385-447): MustScanSubDirs - "rescan not just the
            // directory given in the event, but all its children"; UserDropped and KernelDropped come with it;
            // RootChanged - "the path corresponds to one of the paths you asked to watch" (the stream is made with
            // WatchRoot for it), the root moved, removed or made again. At the root's own path each is the whole watch
            // walked again, a rescan (`_native_lost`), never the root's path handed over: the core walks a recursive
            // root's own news only where the root's identity or access changed, which a lost event need not show.
            // EventIdsWrapped means nothing to a stream from now with no history. The dropped flags could not be
            // provoked to test this with.
            _watch_native_t *native = (_watch_native_t *)user_data;
            const char *const *paths = (const char *const *)event_paths;
            constexpr FSEventStreamEventFlags LOST = kFSEventStreamEventFlagMustScanSubDirs | kFSEventStreamEventFlagUserDropped | kFSEventStreamEventFlagKernelDropped | kFSEventStreamEventFlagRootChanged;
            size_t begun = 0;
            for (size_t index = 0; index < count; index++)
            {
                string_t rest = {};
                if (!(flags[index] & LOST) || !_under(paths[index], strlen(paths[index]), native->root, native->root_length, &rest) || rest.length != 0)
                {
                    continue;
                }
                if (index > begun)
                {
                    _native_heard(native, paths + begun, index - begun); // those before it, in their order
                }
                _native_lost(native);
                application::_wake();
                begun = index + 1;
            }
            if (count > begun)
            {
                _native_heard(native, paths + begun, count - begun);
            }
        }

        static void _nothing(void *user_data) { PYCO_UNUSED(user_data); }

        static void _vnode_event(void *context)
        {
            _vnode_hearing_t *hearing = (_vnode_hearing_t *)context;
            if (dispatch_source_get_data(hearing->source) & (DISPATCH_VNODE_DELETE | DISPATCH_VNODE_RENAME | DISPATCH_VNODE_REVOKE))
            {
                atomic_store(&hearing->dead, 1);
            }
            const char *paths[] = {hearing->path};
            _native_heard(hearing->native, paths, 1);
        }

        static void _vnode_closed(void *context)
        {
            _vnode_hearing_t *hearing = (_vnode_hearing_t *)context;
            ::close(hearing->descriptor);
            dispatch_semaphore_signal(hearing->closed);
        }

        // Not an errno: the room for a hearing refused, which falls the watch back to the poll as the system's
        // own refusals do.
        constexpr int _VNODE_ROOM_REFUSED = -1;

        // The hearing and its path given back, where its source was never made.
        static void _vnode_unmade(watcher_slot_t *watcher, _vnode_hearing_t *hearing, char *path)
        {
            if (path)
            {
                pyco::free(watcher->allocator, path, strlen(path) + 1);
            }
            if (hearing)
            {
                pyco::free(watcher->allocator, hearing, sizeof(_vnode_hearing_t));
            }
        }

        // A vnode source on `path` for `events`, its handler on the watcher's queue: null with the errno where it cannot
        // be made - ENOENT or ENOTDIR, gone since it was asked, among them - or `_VNODE_ROOM_REFUSED`. Its rooms are asked
        // before its source is made: a source is made suspended, and one released suspended is a crash.
        static _vnode_hearing_t *_vnode_start(watcher_slot_t *watcher, _watch_native_t *native, const char *path, uintptr_t events, int *failed)
        {
            _vnode_hearing_t *hearing = (_vnode_hearing_t *)allocate(watcher->allocator, sizeof(_vnode_hearing_t));
            char *hearing_path = hearing ? string_duplicate(watcher->allocator, path) : nullptr;
            if (!hearing_path)
            {
                _vnode_unmade(watcher, hearing, hearing_path);
                *failed = _VNODE_ROOM_REFUSED;
                return nullptr;
            }
            int descriptor = ::open(path, O_EVTONLY | O_CLOEXEC);
            struct stat opened = {};
            if (descriptor < 0 || fstat(descriptor, &opened) != 0)
            {
                *failed = errno;
                if (descriptor >= 0)
                {
                    ::close(descriptor);
                }
                _vnode_unmade(watcher, hearing, hearing_path);
                return nullptr;
            }
            dispatch_source_t vnode = dispatch_source_create(DISPATCH_SOURCE_TYPE_VNODE, (uintptr_t)descriptor, events, watcher->queue->queue);
            if (!vnode)
            {
                ::close(descriptor);
                _vnode_unmade(watcher, hearing, hearing_path);
                *failed = ENOMEM;
                return nullptr;
            }
            *hearing = {};
            hearing->path = hearing_path;
            hearing->native = native;
            hearing->allocator = watcher->allocator;
            hearing->descriptor = descriptor;
            hearing->device = opened.st_dev;
            hearing->inode = opened.st_ino;
            hearing->source = vnode;
            hearing->closed = dispatch_semaphore_create(0);
            dispatch_set_context(vnode, hearing);
            dispatch_source_set_event_handler_f(vnode, _vnode_event);
            dispatch_source_set_cancel_handler_f(vnode, _vnode_closed);
            dispatch_resume(vnode);
            *failed = 0;
            return hearing;
        }

        // Its source cancelled - no handler begins after, one in flight ends first - and gone once the cancel handler
        // has closed its descriptor, which the wait is for: a handler on the queue never waits for this thread.
        static void _vnode_stop(_vnode_hearing_t *hearing)
        {
            dispatch_source_cancel(hearing->source);
            dispatch_semaphore_wait(hearing->closed, DISPATCH_TIME_FOREVER);
            dispatch_release(hearing->source);
            dispatch_release(hearing->closed);
            pyco::free(hearing->allocator, hearing->path, strlen(hearing->path) + 1);
            pyco::free(hearing->allocator, hearing, sizeof(_vnode_hearing_t));
        }

        // Whether it still hears what stands at its path: not dead, and what is there now the very thing it was opened
        // on - a link at the path followed, as `open` followed it.
        static bool _vnode_holds(_vnode_hearing_t *hearing)
        {
            struct stat now_stat = {};
            return atomic_load(&hearing->dead) == 0 && stat(hearing->path, &now_stat) == 0 && now_stat.st_dev == hearing->device && now_stat.st_ino == hearing->inode;
        }

        static void _vnodes_stop(list_t<_vnode_hearing_t *> *hearings)
        {
            for (uint32_t index = 0; index < hearings->length; index++)
            {
                _vnode_stop(hearings->data[index]);
            }
            list_clear(hearings);
        }

        // A stream over one directory on the watcher's queue, its events into `native`; null when the system refused.
        static FSEventStreamRef _stream_start(watcher_slot_t *watcher, _watch_native_t *native, const char *directory)
        {
            CFStringRef path = CFStringCreateWithCString(nullptr, directory, kCFStringEncodingUTF8);
            CFArrayRef paths = CFArrayCreate(nullptr, (const void **)&path, 1, &kCFTypeArrayCallBacks);
            FSEventStreamContext context = {0, native, nullptr, nullptr, nullptr};
            FSEventStreamCreateFlags flags = kFSEventStreamCreateFlagFileEvents | kFSEventStreamCreateFlagNoDefer | kFSEventStreamCreateFlagWatchRoot;
            FSEventStreamRef stream = FSEventStreamCreate(nullptr, _native_callback, &context, paths, kFSEventStreamEventIdSinceNow, 0.05, flags);
            CFRelease(paths);
            CFRelease(path);
            if (!stream)
            {
                return nullptr;
            }
            FSEventStreamSetDispatchQueue(stream, watcher->queue->queue);
            if (!FSEventStreamStart(stream))
            {
                FSEventStreamInvalidate(stream);
                FSEventStreamRelease(stream);
                return nullptr;
            }
            return stream;
        }

        // Stopped, and gone once a callback in flight on the queue has ended (the caller's dispatch_sync).
        static void _stream_stop(FSEventStreamRef stream)
        {
            FSEventStreamStop(stream);
            FSEventStreamInvalidate(stream);
            FSEventStreamRelease(stream);
        }

        static bool _is_local(const char *directory)
        {
            struct statfs volume = {};
            return statfs(directory, &volume) == 0 && (volume.f_flags & MNT_LOCAL);
        }

        _hearing_t _source_hearing(const char *directory) { return _is_local(directory) ? _hearing_t::local : _hearing_t::not_local; }

        bool _queue_open(watcher_slot_t *watcher)
        {
            watcher->queue = (_native_queue_t *)allocate(watcher->allocator, sizeof(_native_queue_t));
            if (!watcher->queue)
            {
                return false;
            }
            watcher->queue->queue = dispatch_queue_create("pyco watcher", DISPATCH_QUEUE_SERIAL);
            return true;
        }

        void _queue_close(watcher_slot_t *watcher)
        {
            dispatch_release(watcher->queue->queue);
            pyco::free(watcher->allocator, watcher->queue, sizeof(_native_queue_t));
            watcher->queue = nullptr;
        }

        // A recursive watch's root by its stream, now; one that is not recursive is heard by what the core asks of
        // `_source_shallow`, right after.
        bool _source_start(watcher_slot_t *watcher, _watch_native_t *native)
        {
            FSEventStreamRef stream = nullptr;
            if (native->recursive)
            {
                stream = _stream_start(watcher, native, native->root);
                if (!stream)
                {
                    return false;
                }
            }
            native->source = (_native_source_t *)allocate(watcher->allocator, sizeof(_native_source_t));
            if (!native->source)
            {
                if (stream)
                {
                    _stream_stop(stream);
                    dispatch_sync_f(watcher->queue->queue, nullptr, _nothing); // a callback in flight has ended before it goes
                }
                log_info("filesystem::watch(%s): the room to hear it was refused: watched by polling", native->root);
                return false;
            }
            *native->source = {};
            native->source->stream = stream;
            list_init(&native->source->targets, watcher->allocator);
            list_init(&native->source->entries, watcher->allocator);
            list_init(&native->source->above, watcher->allocator);
            list_init(&native->source->files, watcher->allocator);
            return true;
        }

        // A shallow watch's vnode sources stopped: its directory's, the way above it, and its files'.
        static void _shallow_stop(_native_source_t *source)
        {
            if (source->shallow)
            {
                _vnode_stop(source->shallow);
                source->shallow = nullptr;
            }
            _vnodes_stop(&source->above);
            source->above_of[0] = 0;
            _vnodes_stop(&source->files);
        }

        void _source_stop(watcher_slot_t *watcher, _watch_native_t *native)
        {
            _native_source_t *source = native->source;
            _vnodes_stop(&source->entries);
            list_free(&source->entries);
            _shallow_stop(source);
            list_free(&source->above);
            list_free(&source->files);
            if (source->stream)
            {
                _stream_stop(source->stream);
            }
            for (uint32_t index = 0; index < source->targets.length; index++)
            {
                _stream_stop(source->targets.data[index].stream);
            }
            dispatch_sync_f(watcher->queue->queue, nullptr, _nothing); // a callback in flight has ended before anything goes
            for (uint32_t index = 0; index < source->targets.length; index++)
            {
                pyco::free(watcher->allocator, source->targets.data[index].target, strlen(source->targets.data[index].target) + 1);
            }
            list_free(&source->targets);
            pyco::free(watcher->allocator, source, sizeof(_native_source_t));
            native->source = nullptr;
        }

        bool _source_targets(watcher_slot_t *watcher, _watch_native_t *native, const list_t<const char *> *needed, list_t<const char *> *started, const char **unheard, const char **why)
        {
            _native_source_t *source = native->source;
            bool stopped = false;
            for (uint32_t index = 0; index < source->targets.length;)
            {
                bool kept = false;
                for (uint32_t want = 0; want < needed->length && !kept; want++)
                {
                    kept = strcmp(needed->data[want], source->targets.data[index].target) == 0;
                }
                if (kept)
                {
                    index++;
                    continue;
                }
                _stream_stop(source->targets.data[index].stream);
                pyco::free(watcher->allocator, source->targets.data[index].target, strlen(source->targets.data[index].target) + 1);
                source->targets.data[index] = source->targets.data[--source->targets.length];
                stopped = true;
            }
            if (stopped)
            {
                dispatch_sync_f(watcher->queue->queue, nullptr, _nothing); // a callback in flight has ended before it goes
            }
            for (uint32_t want = 0; want < needed->length; want++)
            {
                bool running = false;
                for (uint32_t index = 0; index < source->targets.length && !running; index++)
                {
                    running = strcmp(needed->data[want], source->targets.data[index].target) == 0;
                }
                if (running)
                {
                    continue;
                }
                FSEventStreamRef stream = _is_local(needed->data[want]) ? _stream_start(watcher, native, needed->data[want]) : nullptr;
                if (!stream)
                {
                    *unheard = needed->data[want];
                    *why = "not a local volume";
                    return false;
                }
                _target_stream_t running_stream = {string_duplicate(watcher->allocator, needed->data[want]), stream};
                if (!running_stream.target || !list_reserve_more(started, 1) || !list_push(&source->targets, running_stream))
                {
                    _stream_stop(stream);
                    dispatch_sync_f(watcher->queue->queue, nullptr, _nothing); // a callback in flight has ended before it goes
                    if (running_stream.target)
                    {
                        pyco::free(watcher->allocator, running_stream.target, strlen(running_stream.target) + 1);
                    }
                    *unheard = needed->data[want];
                    *why = "the room to hear it was refused";
                    return false;
                }
                started->data[started->length++] = running_stream.target; // its room reserved above
            }
            return true;
        }

        static const char *_vnode_refusal(int failed);

        // A hearing made, kept in `hearings` and named in `started` (null: none to name): both rooms asked first, and on a
        // refusal the hearing stopped and false answered - never a vnode running that nothing holds.
        static bool _vnode_kept(_vnode_hearing_t *hearing, list_t<_vnode_hearing_t *> *hearings, list_t<const char *> *started)
        {
            if ((started && !list_reserve_more(started, 1)) || !list_push(hearings, hearing))
            {
                _vnode_stop(hearing);
                return false;
            }
            if (started)
            {
                started->data[started->length++] = hearing->path; // its room reserved above
            }
            return true;
        }

        bool _source_entries(watcher_slot_t *watcher, _watch_native_t *native, const list_t<const char *> *needed, list_t<const char *> *started, const char **unheard, const char **why)
        {
            _native_source_t *source = native->source;
            for (uint32_t index = 0; index < source->entries.length;)
            {
                _vnode_hearing_t *hearing = source->entries.data[index];
                bool wanted = false;
                for (uint32_t want = 0; want < needed->length && !wanted; want++)
                {
                    wanted = strcmp(needed->data[want], hearing->path) == 0;
                }
                if (wanted && atomic_load(&hearing->dead) == 0) // needed, and its descriptor still names the path
                {
                    index++;
                    continue;
                }
                _vnode_stop(hearing);
                source->entries.data[index] = source->entries.data[--source->entries.length];
            }
            for (uint32_t want = 0; want < needed->length; want++)
            {
                const char *directory = needed->data[want];
                string_t rest = {};
                bool running = source->stream && _under(directory, strlen(directory), native->root, native->root_length, &rest); // the root's stream hears it
                for (uint32_t index = 0; index < source->entries.length && !running; index++)
                {
                    running = strcmp(directory, source->entries.data[index]->path) == 0;
                }
                if (running)
                {
                    continue;
                }
                if (!_is_local(directory))
                {
                    *unheard = directory;
                    *why = "not a local volume";
                    return false;
                }
                int failed = 0;
                _vnode_hearing_t *hearing = _vnode_start(watcher, native, directory, _ENTRIES_EVENTS, &failed);
                if (!hearing && (failed == ENOMEM || failed == _VNODE_ROOM_REFUSED))
                {
                    *unheard = directory;
                    *why = _vnode_refusal(failed);
                    return false;
                }
                if (!hearing)
                {
                    continue; // gone since it was asked: the event that took it asks the link again, which records it anew
                }
                if (!_vnode_kept(hearing, &source->entries, started))
                {
                    *unheard = directory;
                    *why = _vnode_refusal(_VNODE_ROOM_REFUSED);
                    return false;
                }
            }
            return true;
        }

        // The directories above `heard`, to "/", each by its own path: what `_shallow_directory` would climb to. False where
        // a room was refused.
        static bool _above_of(const char *heard, list_t<const char *> *out)
        {
            string_t at = string(heard);
            for (;;)
            {
                string_t up = path_directory(at);
                if (up.length == 0 && at.length > 1 && at.data[0] == '/')
                {
                    up.length = 1; // "/x" is in "/"
                }
                if (up.length == 0 || up.length >= at.length)
                {
                    return true;
                }
                char *copy = (char *)allocate(allocator_temporary(), up.length + 1, 1);
                if (!copy)
                {
                    return false;
                }
                memcpy(copy, up.data, up.length);
                copy[up.length] = 0;
                if (!list_push(out, (const char *)copy))
                {
                    return false;
                }
                at = up;
            }
        }

        // A vnode source that cannot be made for a reason that is not the path gone: the watch falls back to the poll.
        static const char *_vnode_refusal(int failed)
        {
            if (failed == _VNODE_ROOM_REFUSED)
            {
                return "the room to hear it was refused";
            }
            return failed == ENOMEM ? "the system refused a vnode source" : (failed == EMFILE || failed == ENFILE ? "the process's descriptors are used up" : "the system refused it");
        }

        bool _source_shallow(watcher_slot_t *watcher, _watch_native_t *native, const char *heard, const list_t<const char *> *files, bool *moved, list_t<const char *> *started, const char **why)
        {
            _native_source_t *source = native->source;
            // Past the bound: the root by a stream, whose events below its entries the core drops.
            if (files->length > WATCH_FILE_HEARINGS)
            {
                if (!source->stream)
                {
                    _shallow_stop(source);
                    source->stream = _stream_start(watcher, native, native->root);
                    if (!source->stream)
                    {
                        *why = "the system refused a stream";
                        return false;
                    }
                    *moved = true;
                    if (!source->past_said)
                    {
                        log_info("filesystem::watch(%s): %u files, past WATCH_FILE_HEARINGS (%u): heard by a stream over the directory", native->root, files->length, WATCH_FILE_HEARINGS);
                        source->past_said = true;
                    }
                }
                return true;
            }
            if (source->stream)
            {
                _stream_stop(source->stream);
                dispatch_sync_f(watcher->queue->queue, nullptr, _nothing); // a callback in flight has ended before it goes
                source->stream = nullptr;
                *moved = true;
            }
            // The directory heard, made again where it is another, dead, or replaced at its path.
            if (!source->shallow || strcmp(source->shallow->path, heard) != 0 || !_vnode_holds(source->shallow))
            {
                if (source->shallow)
                {
                    _vnode_stop(source->shallow);
                    source->shallow = nullptr;
                }
                *moved = true;
                int failed = 0;
                source->shallow = _vnode_start(watcher, native, heard, _ENTRIES_EVENTS, &failed);
                if (!source->shallow && failed != ENOENT && failed != ENOTDIR)
                {
                    *why = _vnode_refusal(failed);
                    return false;
                }
                // Gone since it was looked at: the core looks again, one higher.
            }
            // The way above it, each directory for its own move: kept while it is the way to the same directory and each
            // made still holds. One that could not be opened is not asked again until the way changes: asked again, it
            // would be refused again.
            bool same = strcmp(source->above_of, heard) == 0;
            for (uint32_t index = 0; index < source->above.length && same; index++)
            {
                same = _vnode_holds(source->above.data[index]);
            }
            if (!same)
            {
                _vnodes_stop(&source->above);
                snprintf(source->above_of, sizeof(source->above_of), "%s", heard);
                *moved = true;
                list_t<const char *> above = {};
                list_init(&above, allocator_temporary());
                if (!_above_of(heard, &above))
                {
                    *why = _vnode_refusal(_VNODE_ROOM_REFUSED);
                    return false;
                }
                for (uint32_t index = 0; index < above.length; index++)
                {
                    int failed = 0;
                    _vnode_hearing_t *hearing = _vnode_start(watcher, native, above.data[index], _ABOVE_EVENTS, &failed);
                    if (!hearing && failed != ENOENT && failed != ENOTDIR && failed != EACCES)
                    {
                        *why = _vnode_refusal(failed);
                        return false;
                    }
                    if (hearing && !_vnode_kept(hearing, &source->above, nullptr)) // one gone or closed to us is a move not heard, not a watch that fails
                    {
                        *why = _vnode_refusal(_VNODE_ROOM_REFUSED);
                        return false;
                    }
                }
            }
            // The files: those no longer held, or no longer what stands at their path, let go; those not heard yet made.
            for (uint32_t index = 0; index < source->files.length;)
            {
                _vnode_hearing_t *hearing = source->files.data[index];
                bool wanted = false;
                for (uint32_t want = 0; want < files->length && !wanted; want++)
                {
                    wanted = strcmp(files->data[want], hearing->path) == 0;
                }
                if (wanted && _vnode_holds(hearing))
                {
                    index++;
                    continue;
                }
                _vnode_stop(hearing);
                source->files.data[index] = source->files.data[--source->files.length];
            }
            for (uint32_t want = 0; want < files->length; want++)
            {
                bool running = false;
                for (uint32_t index = 0; index < source->files.length && !running; index++)
                {
                    running = strcmp(files->data[want], source->files.data[index]->path) == 0;
                }
                if (running)
                {
                    continue;
                }
                int failed = 0;
                _vnode_hearing_t *hearing = _vnode_start(watcher, native, files->data[want], _FILE_EVENTS, &failed);
                if (!hearing && failed != ENOENT && failed != ENOTDIR && failed != EACCES)
                {
                    *why = _vnode_refusal(failed);
                    return false;
                }
                if (hearing && !_vnode_kept(hearing, &source->files, started))
                {
                    *why = _vnode_refusal(_VNODE_ROOM_REFUSED);
                    return false;
                }
                // Gone since it was held: its directory's hearing tells of it. Closed to us: its writes are not heard, as
                // a directory the walk cannot read is not listed.
            }
            return true;
        }

        // A stream is recursive: every directory under the root, or under a target, is heard already; a watch that is
        // not recursive reads no directory below its own.
        bool _source_directory(watcher_slot_t *watcher, _watch_native_t *native, string_t relative, const char *full_path, const char **why)
        {
            PYCO_UNUSED(watcher); // read by Linux's, whose watches are a directory's each
            PYCO_UNUSED(native);
            PYCO_UNUSED(relative);
            PYCO_UNUSED(full_path);
            PYCO_UNUSED(why);
            return true;
        }

        void _source_forget(watcher_slot_t *watcher, _watch_native_t *native, string_t relative)
        {
            PYCO_UNUSED(watcher); // read by Linux's
            PYCO_UNUSED(native);
            PYCO_UNUSED(relative);
        }

        uint32_t _source_count(const _watch_native_t *native) { return (native->source->stream ? 1u : 0u) + native->source->targets.length; }
    } // namespace filesystem
} // namespace pyco
#endif
