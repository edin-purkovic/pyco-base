#pragma once
// pyco_base/src/watcher/internal.h - what the files under pyco_base/src/watcher/ share.
// watcher.cpp is the watcher's platform-free core: the snapshot and its index, the walks and the rescan, the reconciliation of a
// path an event named, the links a native watch followed and what each needs heard, the pending set, the settle, and
// every public call. A platform supplies the seam below: what hears a watch's root and the directories its followed
// links lead to outside it, and the queue its thread calls back on. apple.cpp is FSEvents, built and run; none.cpp is
// a platform with no native source, where every watch is polled. linux.cpp is inotify and
// windows.cpp ReadDirectoryChangesW (3c), each written and read, not compiled here.
//
// **A source's thread does one thing**: it hands the paths its events name to `_native_heard`, which maps them into
// the watch and puts them in its pending set under the mutex, and wakes the loop. Everything else - what a path is now,
// the snapshot, the events - happens on the main thread.

#include "../internal.h"
#include <stdio.h>
#include <string.h>

namespace pyco
{
    namespace filesystem
    {
        struct snapshot_entry_t
        {
            char *path; // full path, owned by the watcher's allocator; the map's key is its characters
            uint64_t size;
            int64_t modified_time;
            uint64_t pending_size; // a change seen; reported once it holds
            int64_t pending_modified_time;
            float64_t pending_since; // native: when the change was last seen to move
            bool pending;
            // A directory the walk handed back: held whatever the watch asks, told only when it asks;
            // no size or time is kept - its time moves with every entry made or removed in it - and it never settles.
            bool directory;
            // A symbolic link, held as what it leads to, to a watch that asks (`link_targets`); false to one
            // that does not, so a watch that does not ask holds and tells what it always has.
            bool is_link;
            uint32_t index_in_directory; // where it sits in its directory's node's `entries` (none for a single file's)
            uint64_t mark;               // the mark of the last walk that saw it: walks are numbered, never reused
        };

        // **A directory the snapshot holds entries at or under**: its direct entries and those of its
        // subdirectories that hold some - one for every directory from the watch's root down to an entry's own, and none
        // for a directory that holds nothing. So whether anything is at a path or under it is two lookups, and what lies
        // under a directory removed is walked in what it holds, O(k) for its k entries, never the whole snapshot. A
        // directory is itself an entry of its parent's node, so every node but the root's has one at its path.
        struct _node_t
        {
            char *path;                 // the directory's full path, owned by the watcher's allocator; the map's key is its characters
            _node_t *parent;            // null at the watch's root
            uint32_t index_in_parent;   // where it sits in its parent's `children`
            list_t<char *> entries;     // its direct entries' paths, files and directories: the snapshot's own strings
            list_t<_node_t *> children; // its subdirectories that hold some
        };

        // A link the watch's snapshot holds something through: one to a directory the walk followed and entered, or one
        // to a file, followed or not (a link to a file is watched as what it leads to). Its path in the watch, and what
        // it leads to as the system names it (canonical_path): an event at or under the target is news under the link's
        // path as well, the system naming a path by where it is and the snapshot by the way the walk came; an event above
        // the target - a directory over it moved or removed - asks the link itself again.
        //
        // **A link the snapshot holds nothing through is recorded too, dormant** (fresh seed 3003): one leading
        // nowhere, to a FIFO or a socket, or to a directory the walk does not enter. Its `target` is where it leads
        // (`_link_destination`): what exists canonical, then the names that do not exist yet kept as they are written -
        // so an event at or above any of them maps, and asking the link again records it deeper. Only an event AT or
        // ABOVE its target is the link's news - the thing made there, or a directory on its way, never what happens
        // under a directory it is not followed into - and the news is the link's own path, asked again whole. Its
        // `heard` is the deepest directory that exists on the way, which a source hears non-recursively
        // (`_source_entries`) where it lies outside the root: a recursive hearing of "/" for a link to
        // /nonexistent/deep would hear the whole disk for one link.
        struct _followed_t
        {
            char *relative;
            char *target;
            char *heard; // the directory a source must hear for it: the target, a file's own directory, or a dormant one's deepest
            bool dormant;
        };

        // A platform's own, defined by its file: what hears one watch (`_native_source_t` - macOS's streams), and what a
        // watcher's sources call back on (`_native_queue_t` - macOS's dispatch queue).
        struct _native_source_t;
        struct _native_queue_t;

        // What a native source's thread hands the main thread: the paths its events named, under its own mutex.
        struct _watch_native_t
        {
            mutex_t mutex;
            allocator_t *allocator;
            map_t<string_t, bool> paths; // a set: the paths named, relative to the watch's root. Keys owned
            bool rescan_all;             // the bound passed: the watch walked whole
            uint32_t limit;
            char *root; // the root as the system names it (canonical_path): what its events' paths start with
            uint32_t root_length;
            // Whether what hears the root hears below it. **False for a single path and a directory that is not recursive,
            // and then nothing hears it recursively on any platform**: the core asks the platform for
            // its directory's entries and its files (`_source_shallow`), and keeps of what a source hands over only what
            // is the watch's (`_native_heard`).
            bool recursive;
            // A single path's name in the root - the only entry of it that is the watch's news - or null for a directory.
            // The watch's own string, which outlives this.
            const char *single_name;
            bool follow_links;            // the watch's: a source that is not recursive never watches a directory through a link it does not follow
            list_t<_followed_t> followed; // written by the main thread and read by the callback, both under the mutex
            uint64_t dormant_heard;       // paths heard that only dormant hearings deliver, under the mutex (_watcher_dormant_heard)
            // What the sources handed over, what of it went into the pending set, and the loop woken for it, under the
            // mutex (`_watcher_heard`): the cost of a watch, the system's and the core's.
            uint64_t handed;
            uint64_t pending_added;
            uint64_t wakes;
            _native_source_t *source; // the platform's, the main thread's alone
        };

        // **One walk of a watch from `start`**, with its own mark: what it did not see is an entry
        // whose mark is older than its own, so one that a later walk saw while this one was open counts as seen. A
        // small walk an event makes runs whole in one call; a whole walk the watch needs (the system's events lost, the
        // pending bound passed, the poll's look) is the watch's `rescan`, pulled a budget at a time.
        struct watcher_slot_t;
        struct watch_slot_t;
        struct _walk_run_t
        {
            watcher_slot_t *watcher;
            watch_slot_t *watch;
            walk_t walk;
            char *start; // relative to the watch's root, "" the whole of it; owned by the watcher's allocator
            uint64_t mark;
            bool opened;
            // **The walk refused a room** - at its open or on the way: it saw part of what is there, so what it
            // did not see is kept, never told removed, and the watch is lost (`watch_slot_t::lost`).
            bool refused;
            bool waiting; // the last step found nothing read yet by the pool: the walk's `listed` wakes the loop
            // Set by the walk's hook, on whatever thread lists a directory, where the native source could not hear one
            // (a limit reached): the watch falls back to the poll once the walk is closed. Under the native's mutex.
            const char *unheard;
        };

        struct watch_slot_t
        {
            char *path;
            char *extensions;
            bool recursive;
            // A single path: a file, or a path that did not exist when watched (`allow_missing`), told as
            // whatever it comes as - a file or a directory, never what a directory holds.
            bool single_path;
            bool directories;  // the description's: directories told, as well as held
            bool link_targets; // the description's: its events say which paths are links
            // The root as the last whole walk found it: whether it could be read - the one thing about the
            // root itself, seen in its own event, that changes what a recursive watch holds, its entries telling of
            // themselves and another directory at its path a rescan the source asks for. `root_seen` false: no whole walk
            // found it standing.
            bool root_readable;
            bool root_seen;
            bool scanned_once;
            uint64_t scan_mark;                        // the last walk's: each walk takes the next
            walk_description_t walk;                   // the walk each scan makes; its strings and the extras' array the watch's own
            ignore_tree_t rules;                       // the same rules, asked one path at a time (a native watch's)
            _walk_names_t names;                       // and the walk's own answer by names and depth, asked the same way
            char *single_name;                         // a single path's name: the only entry of its directory that is its news
            map_t<string_t, snapshot_entry_t> entries; // keyed by the path itself, compared
            map_t<string_t, _node_t *> nodes;          // the directories holding entries, kept with every entry in or out
            list_t<char *> settling;                   // native: the paths of entries with a change waiting to hold (an entry's own)
            _watch_native_t *native;                   // null: polled
            // The whole walk in progress over iterations, and the paths events named while it ran, asked once it ends
            // (owned keys): walked together, a walk from one and the rescan would mark the same entries.
            _walk_run_t rescan;
            bool rescanning;
            map_t<string_t, bool> held;
            // **A room refused on the main thread**: the snapshot left as it was, or as far as a whole step took
            // it, and the watch walked whole again at the poll's next turn - a change told late, never wrongly.
            bool lost;
            // A hearing's room refused where the native may not be stopped - a walk of it open (a followed link's record):
            // the watch falls back to the poll at the next sync of its targets, said once.
            bool hearing_refused;
            watch_t self;
        };

        struct watcher_slot_t
        {
            allocator_t *allocator;
            float32_t interval;
            uint64_t last_scan_ticks;
            uint32_t pending_paths;
            bool hooked;
            bool active;
            jobs::context_t jobs;        // reads the watches' directories; zero: the main thread
            float64_t rescan_budget;     // a rescan's time in one update, at most (WATCH_RESCAN_BUDGET)
            uint64_t entries_visited;    // the entries removals have looked at, for a case (_watcher_entries_visited)
            uint64_t rescans_begun;      // for a case (_watcher_rescans_begun)
            atomic_int32_t listed_wakes; // the loop woken by a pool's worker for a rescan, for a case (_watcher_listed_wakes)
            uint64_t dormant_asks;       // dormant links asked again, for a case (_watcher_dormant_asks)
            uint64_t link_target_asks;   // what a link leads to asked on the main thread, for a case (_watcher_link_target_asks)
            // The turns the watcher asked the loop for by a time - the poll's next look, a change's settle - for a case
            // (_watcher_clock_asks). A rescan's turn asked at once is not one: that is work ready, not a look by the clock.
            uint64_t clock_asks;
            watcher_t self;
            pool_t<watch_slot_t> watches;
            list_t<watch_event_t> events;
            _native_queue_t *queue; // the platform's: every native source of this watcher calls back on it, one at a time
        };

        // ---- the core's, lent to a platform ----------------------------------------------------------

        // Paths a source's events named, as the system names them: each mapped into the watch - under its root, and at,
        // under or above what each followed link leads to - into the pending set under the mutex, a watch that is not
        // recursive keeping only what is its own; then the loop woken, where anything was added. From the source's own
        // thread.
        void _native_heard(_watch_native_t *native, const char *const *paths, size_t count);
        // A path in the watch - `first` and `rest` joined, relative to its root - into the pending set under the mutex,
        // for a source that names its events by where the walk found them (Linux's). True where it was news: the caller
        // wakes the loop then, and only then.
        bool _native_relative(_watch_native_t *native, string_t first, string_t rest);
        // Events lost (an overflow, a buffer that cannot be read): the watch walked whole. The caller wakes the loop.
        void _native_lost(_watch_native_t *native);
        // Whether `path` is `prefix` or under it, by whole components, and the rest of it past the prefix.
        bool _under(const char *path, size_t length, const char *prefix, size_t prefix_length, string_t *rest);

        // ---- a platform's ----------------------------------------------------------------------------

        // What a watch's directory can be heard by: no native source on this platform, one but not on this volume (a
        // network mount, where the system hears only this machine's changes), or one. `none` is valid as zero.
        enum class _hearing_t : uint32_t
        {
            none,
            not_local,
            local,
        };
        _hearing_t _source_hearing(const char *directory);

        // A watcher's queue, made at create and gone at destroy (none where the platform has no native source). False
        // where its room was refused, and nothing is left made: the watcher is not made either.
        bool _queue_open(watcher_slot_t *watcher);
        void _queue_close(watcher_slot_t *watcher);

        // What hears the watch's root (`native->root`): false where the system refused, and nothing is left made.
        bool _source_start(watcher_slot_t *watcher, _watch_native_t *native);
        // Everything that hears the watch stopped, and a callback in flight ended, before it returns.
        void _source_stop(watcher_slot_t *watcher, _watch_native_t *native);
        // The directories outside the root that `needed` names heard, and no other: those no longer needed stopped,
        // those not yet heard started and put in `started`. False with `unheard` and `why` where one cannot be heard:
        // the caller falls the whole watch back to the poll.
        bool _source_targets(watcher_slot_t *watcher, _watch_native_t *native, const list_t<const char *> *needed, list_t<const char *> *started, const char **unheard, const char **why);
        // A directory the core's walk is about to read made heard, where a platform's source is not recursive (Linux's):
        // the walk's start on the main thread before `open`, and every other directory **before it is listed, on the
        // thread that lists it** (the walk's hook) - a worker of the watcher's pool among them, while the main thread
        // may forget others, so a platform's own record of them is under the native's mutex, taken after the queue's
        // own (each platform's lock order). False with `why` where it cannot be (a limit reached): the caller falls the
        // whole watch back to the poll, on the main thread.
        bool _source_directory(watcher_slot_t *watcher, _watch_native_t *native, string_t relative, const char *full_path, const char **why);
        // The directories that dormant links' targets lie in (`_followed_t`), each heard for an entry made, removed or
        // renamed in it alone - NEVER recursively - and no other: those no longer needed stopped, and dead ones (the
        // directory moved, removed or replaced) made again; those not yet heard started and put in `started`, so the
        // links waiting on them are asked again after - the hearing first, then the asking. A platform whose root hearing
        // is recursive skips those under the root, which it hears already. False with `unheard` and `why` where one cannot
        // be heard (not a local volume, a limit reached): the caller falls the whole watch back to the poll.
        bool _source_entries(watcher_slot_t *watcher, _watch_native_t *native, const list_t<const char *> *needed, list_t<const char *> *started, const char **unheard, const char **why);
        // What was heard at `relative` and under it, no directory there any more: forgotten.
        void _source_forget(watcher_slot_t *watcher, _watch_native_t *native, string_t relative);
        // **What hears a watch that is not recursive** (a single path, a directory with `recursive`
        // false), made to match what the core asks - NEVER recursively, but past WATCH_FILE_HEARINGS on macOS:
        // - `heard`'s entries made, removed or renamed in it, and its own move or removal: the watch's own directory (the
        //   root) while it stands, else the deepest directory standing on the way to it, which hears it come back;
        // - each directory above `heard`, to "/", for its own move or removal: the path to it changed;
        // - and while `heard` is the root, `files` - the files the watch holds, as the system names them - each for its
        //   own writes and its going, where the platform's hearing of a directory does not tell of a write in place
        //   (macOS's vnode, a single path's on Linux). One whose file has been replaced at its path (a save by rename, a
        //   link led elsewhere) is made again. Past WATCH_FILE_HEARINGS of them, macOS hears the root by a stream instead,
        //   said once: a vnode a file is a descriptor each.
        // Every path heard is handed to `_native_heard`, which keeps only what is the watch's. `moved`: what hears the
        // directory was made anew (moved down or up, made again, or the stream begun or ended), so the core asks the
        // watch again whole - the hearing first, then the asking. `started`: the files whose hearing was made anew, each
        // asked again. False with `why` where something cannot be heard: the caller falls the watch back to the poll.
        bool _source_shallow(watcher_slot_t *watcher, _watch_native_t *native, const char *heard, const list_t<const char *> *files, bool *moved, list_t<const char *> *started, const char **why);
        // What hears a native watch's root and its targets by a stream or a read of its own (`_watcher_streams`, for a
        // case): one for a recursive root, none for a watch heard by its entries and its files.
        uint32_t _source_count(const _watch_native_t *native);
    } // namespace filesystem
} // namespace pyco
