// watcher.cpp - the watcher (pyco_base.h, filesystem): what changed under a directory or in a file, as created,
// modified and removed events, read by the app once an iteration of the loop. The platform-free core: the
// platforms' sources are behind the seam in internal.h, beside this file.
//
// Two sources, one reconciliation:
// - **A native source** where the system has one and the volume is local: FSEvents on macOS (apple.cpp), one stream a
//   watch, on a dispatch queue of the watcher's own. Its thread only puts the paths an event names into the watch's
//   pending set and wakes the loop; nothing else happens there.
// - **The poll** elsewhere, on a volume that is not local (a network mount, where the system hears only this
//   machine's changes) and for a watch that asks for it: every interval, one walk of the watch.
// Either way **the snapshot and a path's own lstat are the truth, an event is a hint**: FSEvents' flags say what has
// happened at a path lately, not what happened - a second write arrives as `Created Modified`, and a file made,
// written and removed within one latency arrives as one event saying all three (scratch probe). So the main
// thread asks each path named what it is now and compares that with the snapshot: present and new is created, its
// size or time changed is a change, absent is removed - and everything under it that was a directory - and a
// directory not known is walked from it, which is the walk with its rules. A change is reported `modified`
// once the file has stopped changing for the watcher's interval, as the poll always said it: one save written in
// pieces is one event.
//
// The pending set has a bound (`pending_paths`): past it the watch is walked whole instead, as the system's own
// overflow is - the same path, which is how a case drives it: a burst of 100,000 changes at latency 0 delivered every
// event, and no drop flag could be provoked to test it with.
#include "internal.h"
#include <string.h>

namespace pyco
{
    namespace filesystem
    {
        static pool_t<watcher_slot_t> g_watchers; // the registry: the only static of the watcher

        static watcher_slot_t *_watcher_slot(watcher_t watcher)
        {
            if (!g_watchers.items)
            {
                return nullptr;
            }
            watcher_slot_t *slot = pool_get(&g_watchers, watcher.handle);
            return slot && slot->active ? slot : nullptr;
        }

        static bool _watch_join(char *out, size_t capacity, const char *directory, string_t name)
        {
            int written = name.length ? snprintf(out, capacity, "%s/%.*s", directory, (int)name.length, name.data) : snprintf(out, capacity, "%s", directory);
            return written > 0 && (size_t)written < capacity;
        }

        // **A room refused on the main thread**: the snapshot left as it was, or as far as a whole step took
        // it, and the watch walked whole again at the poll's next turn (`update`), so a change is told late and never
        // wrongly. Said once, until that walk begins.
        static void _watch_lost(watch_slot_t *watch, const char *what)
        {
            if (!watch->lost)
            {
                set_error("filesystem::watch(%s): the room for %s was refused: walked whole again", watch->path, what);
            }
            watch->lost = true;
        }

        // A string of the watcher's own, or null where its room was refused.
        static char *_watch_copy(allocator_t *allocator, string_t text)
        {
            char *copy = (char *)allocate(allocator, text.length + 1, 1);
            if (copy)
            {
                memcpy(copy, text.data, text.length);
                copy[text.length] = 0;
            }
            return copy;
        }

        // Whether `path` is `prefix` or under it, by whole components - /out/A is not under /out/AB - and the rest of
        // it past the prefix (empty for the prefix itself), its trailing separators off.
        bool _under(const char *path, size_t length, const char *prefix, size_t prefix_length, string_t *rest)
        {
            if (prefix_length == 0)
            {
                *rest = {path, (uint32_t)length};
                return true;
            }
            if (length < prefix_length || memcmp(path, prefix, prefix_length) != 0 || (length > prefix_length && path[prefix_length] != '/'))
            {
                return false;
            }
            size_t at = length > prefix_length ? prefix_length + 1 : prefix_length;
            *rest = {path + at, (uint32_t)(length - at)};
            while (rest->length && rest->data[rest->length - 1] == '/')
            {
                rest->length--;
            }
            return true;
        }

        // ---- the links a native watch followed --------------------------------------------------------

        static void _targets_sync(watcher_slot_t *watcher, watch_slot_t *watch);

        // The records at `under` or below it dropped ("" every one), under the mutex the callback reads them by.
        static void _followed_drop(watch_slot_t *watch, string_t under)
        {
            _watch_native_t *native = watch->native;
            if (!native)
            {
                return;
            }
            lock(native->mutex);
            for (uint32_t index = 0; index < native->followed.length;)
            {
                _followed_t record = native->followed.data[index];
                string_t rest = {};
                if (!_under(record.relative, strlen(record.relative), under.data, under.length, &rest))
                {
                    index++;
                    continue;
                }
                pyco::free(native->allocator, record.relative, strlen(record.relative) + 1);
                pyco::free(native->allocator, record.target, strlen(record.target) + 1);
                pyco::free(native->allocator, record.heard, strlen(record.heard) + 1);
                native->followed.data[index] = native->followed.data[--native->followed.length];
            }
            unlock(native->mutex);
        }

        // A link the snapshot holds nothing through - leading nowhere, to a FIFO or a socket, to a directory the walk does
        // not enter - recorded dormant (`_followed_t`): where it leads, and the deepest directory on the way that exists,
        // which is what a source hears for it. A loop of links leads nowhere to hear: no record, and nothing said - a
        // person's tree may hold one.
        // A record kept, under the mutex the callback reads them by - `target` its own from here. A refused room gives back
        // what was made and loses the hearing: a link no record names is a link nothing hears, so the watch falls
        // back to the poll (`_targets_sync`), never left deaf to it unsaid.
        static void _followed_record(watch_slot_t *watch, string_t relative, char *target, string_t heard, bool dormant)
        {
            _watch_native_t *native = watch->native;
            char *copy = _watch_copy(native->allocator, relative);
            char *heard_copy = copy ? _watch_copy(native->allocator, heard) : nullptr;
            bool kept = false;
            if (heard_copy)
            {
                lock(native->mutex);
                kept = list_push(&native->followed, {copy, target, heard_copy, dormant}) != nullptr;
                unlock(native->mutex);
            }
            if (kept)
            {
                return;
            }
            if (heard_copy)
            {
                pyco::free(native->allocator, heard_copy, heard.length + 1);
            }
            if (copy)
            {
                pyco::free(native->allocator, copy, relative.length + 1);
            }
            pyco::free(native->allocator, target, strlen(target) + 1);
            watch->hearing_refused = true;
        }

        static void _followed_dormant(watch_slot_t *watch, string_t relative, const char *full_path)
        {
            _watch_native_t *native = watch->native;
            char *target = nullptr;
            size_t existing = 0;
            bool refused = false;
            if (!native || !_link_destination(native->allocator, full_path, nullptr, &target, &existing, &refused))
            {
                watch->hearing_refused = watch->hearing_refused || refused; // a refused room is a link still to hear; a loop is none
                return;
            }
            // Where the next name would be made: the deepest directory that exists - or, where all of it exists (a FIFO, a
            // directory not entered) or the deepest is no directory, the one that holds it.
            string_t heard = {target, (uint32_t)existing};
            path_info_t heard_info = {};
            char heard_path[MAXIMUM_PATH];
            snprintf(heard_path, sizeof(heard_path), "%.*s", (int)heard.length, heard.data);
            if (existing >= strlen(target) || !info(heard_path, &heard_info) || heard_info.kind != path_kind_t::directory)
            {
                heard = path_directory(heard);
                heard.length = heard.length ? heard.length : 1; // "/x" is in "/"
            }
            _followed_record(watch, relative, target, heard, true);
        }

        // `file`: the link leads to a file, and a stream hears the file's directory. One whose target cannot be named now -
        // gone since the walk found it, or a start the walk could not read (fresh seed 3003: the walk from a followed link
        // whose directory had just been moved out) - is recorded dormant: nothing else would map its target's coming back.
        static void _followed_add(watch_slot_t *watch, string_t relative, const char *full_path, bool file)
        {
            _watch_native_t *native = watch->native;
            bool refused = false;
            char *target = native ? _canonical_path(native->allocator, full_path, &refused) : nullptr;
            if (refused)
            {
                watch->hearing_refused = true; // never read as a target gone
                return;
            }
            if (!target)
            {
                _followed_dormant(watch, relative, full_path);
                return;
            }
            _followed_record(watch, relative, target, file ? path_directory(string(target)) : string(target), false);
        }

        // Whether a record is the link at `relative` itself: the main thread alone writes them, so it reads them unlocked.
        static bool _followed_has(const watch_slot_t *watch, string_t relative)
        {
            const _watch_native_t *native = watch->native;
            for (uint32_t index = 0; native && index < native->followed.length; index++)
            {
                if (string_equals(string(native->followed.data[index].relative), relative))
                {
                    return true;
                }
            }
            return false;
        }

        // A link reconciled one path at a time: its records dropped, and recorded again when it leads to a file.
        static void _followed_link(watcher_slot_t *watcher, watch_slot_t *watch, string_t relative, const char *full_path, bool to_file)
        {
            if (!watch->native)
            {
                return;
            }
            _followed_drop(watch, relative);
            if (to_file)
            {
                _followed_add(watch, relative, full_path, true);
            }
            else if (is_symbolic_link(full_path))
            {
                _followed_dormant(watch, relative, full_path); // it leads to nothing the watch has: where it leads, heard
            }
            _targets_sync(watcher, watch);
        }

        static void _followed_free(_watch_native_t *native)
        {
            for (uint32_t index = 0; index < native->followed.length; index++)
            {
                pyco::free(native->allocator, native->followed.data[index].relative, strlen(native->followed.data[index].relative) + 1);
                pyco::free(native->allocator, native->followed.data[index].target, strlen(native->followed.data[index].target) + 1);
                pyco::free(native->allocator, native->followed.data[index].heard, strlen(native->followed.data[index].heard) + 1);
            }
            list_free(&native->followed);
        }

        // ---- the snapshot -----------------------------------------------------------------------

        struct scan_context_t
        {
            watcher_slot_t *watcher;
            watch_slot_t *watch;
            uint64_t mark; // the walk's, or a look's of one path: what it visits is marked seen by it
        };

        // **The room an event needs, asked before the snapshot changes**: a place in the events and its path's
        // copy in scratch, into `*told_path` - null for an event the watch is not told (a directory, to a watch that does
        // not ask), which needs none. False where it was refused: the caller leaves the snapshot as it
        // was, for the next whole walk to find the change again. So no event is lost after its change is made.
        static bool _event_room(watcher_slot_t *watcher, const watch_slot_t *watch, const char *path, bool directory, const char **told_path)
        {
            *told_path = nullptr;
            if (directory && !watch->directories && !watch->single_path)
            {
                return true;
            }
            if (!list_reserve_more(&watcher->events, 1))
            {
                return false;
            }
            *told_path = string_duplicate(allocator_temporary(), path);
            return *told_path != nullptr;
        }

        // An event, of a file or of a directory - held all the same, so the snapshot is one model whatever is told; a
        // single path is told whatever it comes as. Its room was asked first (`_event_room`), so it cannot fail;
        // a null `told_path` is an event not told.
        static void _report(watcher_slot_t *watcher, watch_slot_t *watch, watch_event_type_t type, const char *told_path, bool directory, bool is_link)
        {
            if (!told_path)
            {
                return;
            }
            PYCO_ASSERT(watcher->events.length < watcher->events.capacity); // its room asked before the change
            watcher->events.data[watcher->events.length++] = {watch->self, type, told_path, directory ? path_kind_t::directory : path_kind_t::file, is_link};
        }

        // Whether a path is told as a link: only to a watch that asks, so one that does not holds and tells
        // what it always has.
        static bool _told_link(const watch_slot_t *watch, bool is_link) { return watch->link_targets && is_link; }

        // What a link leads to, asked here on the main thread: a path an event named, one at a time. Counted, for a case
        // (`_watcher_link_target_asks`): a walk's links are answered on the walk's thread (`link_targets`), never here.
        static bool _link_target_here(watcher_slot_t *watcher, const char *path, path_info_t *target)
        {
            watcher->link_target_asks++;
            return info(path, target);
        }

        // ---- the index: the directories holding entries ----------------------------------

        // The directory `path` is in, never above the watch's root: a root that keeps its separator ("/", "C:/") is the
        // directory of what is directly in it, where `path_directory` would answer "" or "C:".
        static string_t _directory_above(const watch_slot_t *watch, string_t path)
        {
            string_t directory = path_directory(path);
            uint32_t root_length = (uint32_t)strlen(watch->path);
            if (directory.length < root_length)
            {
                directory.length = root_length;
            }
            return directory;
        }

        // The directory an entry is in. False for a single file's watch, whose entry is its root and in no directory of
        // the watch.
        static bool _directory_of(const watch_slot_t *watch, const char *entry_path, string_t *directory)
        {
            string_t path = string(entry_path);
            if (path.length <= strlen(watch->path))
            {
                return false;
            }
            *directory = _directory_above(watch, path);
            return true;
        }

        static void _node_prune(watcher_slot_t *watcher, watch_slot_t *watch, _node_t *node);

        // A directory's node, made where it has none - and its parent's, to the watch's root - each linked into its parent.
        // **Whole or not at all**: every room - the node, its path, a place in its parent, its key - asked
        // before it is linked; on a refusal null, and the nodes made on the way to it, holding nothing, let go.
        static _node_t *_node_made(watcher_slot_t *watcher, watch_slot_t *watch, string_t directory)
        {
            _node_t **found = map_get(&watch->nodes, directory);
            if (found)
            {
                return *found;
            }
            _node_t *parent = nullptr;
            if (directory.length > strlen(watch->path))
            {
                parent = _node_made(watcher, watch, _directory_above(watch, directory));
                if (!parent)
                {
                    return nullptr;
                }
            }
            _node_t *node = (_node_t *)allocate(watcher->allocator, sizeof(_node_t));
            char *path = node ? _watch_copy(watcher->allocator, directory) : nullptr;
            bool held = path && (!parent || list_reserve_more(&parent->children, 1)) && map_set(&watch->nodes, string_t{path, directory.length}, node);
            if (!held)
            {
                if (path)
                {
                    pyco::free(watcher->allocator, path, directory.length + 1);
                }
                if (node)
                {
                    pyco::free(watcher->allocator, node, sizeof(_node_t));
                }
                _node_prune(watcher, watch, parent); // the nodes made for it hold nothing
                return nullptr;
            }
            *node = {};
            node->path = path;
            list_init(&node->entries, watcher->allocator);
            list_init(&node->children, watcher->allocator);
            if (parent)
            {
                node->parent = parent;
                node->index_in_parent = parent->children.length;
                parent->children.data[parent->children.length++] = node; // its room reserved above
            }
            return node;
        }

        // Nodes left holding nothing let go, from `node` up: a node is there only while something is under it.
        static void _node_prune(watcher_slot_t *watcher, watch_slot_t *watch, _node_t *node)
        {
            while (node && node->entries.length == 0 && node->children.length == 0)
            {
                _node_t *parent = node->parent;
                if (parent)
                {
                    _node_t *moved = parent->children.data[--parent->children.length];
                    if (moved != node)
                    {
                        parent->children.data[node->index_in_parent] = moved;
                        moved->index_in_parent = node->index_in_parent;
                    }
                }
                map_remove(&watch->nodes, string(node->path)); // out of the map before its key's characters go
                list_free(&node->entries);
                list_free(&node->children);
                pyco::free(watcher->allocator, node->path, strlen(node->path) + 1);
                pyco::free(watcher->allocator, node, sizeof(_node_t));
                node = parent;
            }
        }

        static void _remove_entry(watcher_slot_t *watcher, watch_slot_t *watch, char *path);

        // **An entry's kind is part of what it is**: a path held as the other kind - a file where a
        // directory was, or the reverse - is told removed and let go, so what is there now is made fresh and told
        // created, never modified. So is a link where what it leads to was, or the reverse, to a watch told of links.
        // What a directory held is the caller's to remove: it is under the path, not at it.
        // `refused`: the removal's event had no room - the entry left as it was, the watch lost, and the caller
        // goes no further with the path.
        static snapshot_entry_t *_entry_of_kind(scan_context_t *context, const char *full_path, bool directory, bool is_link, bool *refused)
        {
            watch_slot_t *watch = context->watch;
            snapshot_entry_t *entry = map_get(&watch->entries, string(full_path));
            if (entry && (entry->directory != directory || entry->is_link != is_link))
            {
                const char *told_path = nullptr;
                if (!_event_room(context->watcher, watch, entry->path, entry->directory, &told_path))
                {
                    _watch_lost(watch, "an event");
                    *refused = true;
                    return nullptr;
                }
                _report(context->watcher, watch, watch_event_type_t::removed, told_path, entry->directory, entry->is_link);
                _remove_entry(context->watcher, watch, entry->path);
                return nullptr;
            }
            return entry;
        }

        // An entry new to the snapshot: in its directory's node, and told created once the watch has its first snapshot.
        // **Its directory is held first** where the snapshot has none: a walk hands a directory back
        // before what it holds, but a native watch's paths are reconciled in the pending set's order, and a file made in a
        // directory just made may be asked first - so a directory is told created before what it holds whatever the
        // order, and every node has its directory's entry. What is in a directory is evidence the directory is there, its
        // rules passed: a path the rules refuse is never made. One held is left as it is - a walk's start is marked only
        // once the walk has run (`_run_end`).
        // **Every room first** - its event's, its path, its directory's node and a place in it, its key - so a
        // refusal leaves the snapshot as it was and the watch lost, for the next whole walk to make it: false then. Its
        // directory, made first, is a whole step of its own: it stays, told.
        static bool _entry_made(scan_context_t *context, const char *full_path, bool directory, uint64_t size, int64_t modified_time, bool is_link)
        {
            watcher_slot_t *watcher = context->watcher;
            watch_slot_t *watch = context->watch;
            string_t parent = {};
            bool in_directory = _directory_of(watch, full_path, &parent);
            if (in_directory && parent.length > strlen(watch->path))
            {
                char parent_path[MAXIMUM_PATH];
                memcpy(parent_path, parent.data, parent.length);
                parent_path[parent.length] = 0;
                bool parent_link = watch->link_targets && is_symbolic_link(parent_path); // a followed link's directory, asked only where links are told
                bool refused = false;
                if (!_entry_of_kind(context, parent_path, true, parent_link, &refused) && (refused || !_entry_made(context, parent_path, true, 0, 0, parent_link)))
                {
                    return false; // its directory not held: neither is it
                }
            }
            const char *told_path = nullptr;
            if (watch->scanned_once && !_event_room(watcher, watch, full_path, directory, &told_path))
            {
                _watch_lost(watch, "an event");
                return false;
            }
            snapshot_entry_t fresh = {};
            fresh.path = string_duplicate(watcher->allocator, full_path);
            fresh.directory = directory;
            fresh.is_link = is_link;
            fresh.size = size;
            fresh.modified_time = modified_time;
            fresh.mark = context->mark;
            _node_t *node = nullptr;
            bool held = fresh.path != nullptr;
            if (held && in_directory)
            {
                node = _node_made(watcher, watch, parent); // its directory's, and those above it
                held = node && list_reserve_more(&node->entries, 1);
                fresh.index_in_directory = node ? node->entries.length : 0;
            }
            held = held && map_set(&watch->entries, string(fresh.path), fresh) != nullptr;
            if (!held)
            {
                _node_prune(watcher, watch, node); // one made for it holds nothing
                if (fresh.path)
                {
                    pyco::free(watcher->allocator, fresh.path, strlen(fresh.path) + 1);
                }
                _watch_lost(watch, "an entry");
                return false;
            }
            if (node)
            {
                node->entries.data[node->entries.length++] = fresh.path; // its room reserved above
            }
            _report(watcher, watch, watch_event_type_t::created, told_path, directory, is_link);
            return true;
        }

        // A directory seen by a walk - handed back, or a walk's own start - or named by an event, there now: made where
        // the snapshot has none, and otherwise only marked seen. Never modified, never settling (`snapshot_entry_t`).
        static void _visit_directory(scan_context_t *context, const char *full_path, bool is_link)
        {
            is_link = _told_link(context->watch, is_link);
            bool refused = false;
            snapshot_entry_t *entry = _entry_of_kind(context, full_path, true, is_link, &refused);
            if (refused)
            {
                return; // the watch lost
            }
            if (!entry)
            {
                _entry_made(context, full_path, true, 0, 0, is_link);
                return;
            }
            entry->mark = context->mark;
        }

        // A file seen by a walk or named by an event, and what it is now. A change is reported once it has stopped
        // changing: for the poll, two looks in a row seeing it the same; for a native watch, the interval with it
        // unchanged, checked by `update`.
        static void _visit_file(scan_context_t *context, const char *full_path, uint64_t size, int64_t modified_time, bool is_link)
        {
            watch_slot_t *watch = context->watch;
            is_link = _told_link(watch, is_link);
            bool refused = false;
            snapshot_entry_t *entry = _entry_of_kind(context, full_path, false, is_link, &refused);
            if (refused)
            {
                return; // the watch lost
            }
            if (!entry)
            {
                _entry_made(context, full_path, false, size, modified_time, is_link);
                return;
            }
            entry->mark = context->mark;
            bool changed = entry->size != size || entry->modified_time != modified_time;
            if (!changed)
            {
                entry->pending = false;
                return;
            }
            // A native watch's change is reported once it has held for the interval (the settle of an update or a
            // scan), and by nothing else: two of its looks can come at one instant - an event's and a scan's walk - and
            // agreeing then says nothing about whether the file has stopped changing. A look that sees the change moved
            // restarts the wait.
            bool settled = entry->pending && entry->pending_size == size && entry->pending_modified_time == modified_time;
            if (watch->native)
            {
                if (!entry->pending && !list_push(&watch->settling, entry->path))
                {
                    _watch_lost(watch, "a change to settle"); // left as it was: the next whole walk sees the change again
                    return;
                }
                if (!settled)
                {
                    entry->pending_since = now();
                }
                entry->pending = true;
                entry->pending_size = size;
                entry->pending_modified_time = modified_time;
                return;
            }
            if (settled)
            {
                const char *told_path = nullptr;
                if (!_event_room(context->watcher, watch, full_path, false, &told_path))
                {
                    _watch_lost(watch, "an event"); // still pending: the next look tells it
                    return;
                }
                entry->size = size;
                entry->modified_time = modified_time;
                entry->pending = false;
                _report(context->watcher, watch, watch_event_type_t::modified, told_path, false, entry->is_link);
                return;
            }
            entry->pending = true;
            entry->pending_size = size;
            entry->pending_modified_time = modified_time;
        }

        // One entry out of the snapshot, already reported: out of the settling list and its directory's node (the nodes
        // left empty let go), out of the map, then its path, which is the key's.
        static void _remove_entry(watcher_slot_t *watcher, watch_slot_t *watch, char *path)
        {
            for (uint32_t settling = 0; settling < watch->settling.length; settling++)
            {
                if (watch->settling.data[settling] == path)
                {
                    watch->settling.data[settling] = watch->settling.data[--watch->settling.length];
                    break;
                }
            }
            string_t directory = {};
            _node_t **found = _directory_of(watch, path, &directory) ? map_get(&watch->nodes, directory) : nullptr;
            if (found)
            {
                _node_t *node = *found;
                uint32_t index = map_get(&watch->entries, string(path))->index_in_directory;
                char *moved = node->entries.data[--node->entries.length];
                if (moved != path)
                {
                    node->entries.data[index] = moved;
                    map_get(&watch->entries, string(moved))->index_in_directory = index;
                }
                _node_prune(watcher, watch, node);
            }
            map_remove(&watch->entries, string(path));
            pyco::free(watcher->allocator, path, strlen(path) + 1);
        }

        // Every entry at and under a node onto `out` - with `by_mark`, only those no walk has seen since the one marked
        // `mark` began - its own entries, then its children's: so a directory, an entry of its parent's node, comes
        // before what it holds (the order promised in pyco_base.h).
        // False where `out`'s room was refused.
        static bool _node_collect(watcher_slot_t *watcher, watch_slot_t *watch, const _node_t *node, bool by_mark, uint64_t mark, list_t<char *> *out)
        {
            for (uint32_t index = 0; index < node->entries.length; index++)
            {
                watcher->entries_visited++;
                const snapshot_entry_t *entry = map_get(&watch->entries, string(node->entries.data[index]));
                if ((!by_mark || entry->mark < mark) && !list_push(out, node->entries.data[index]))
                {
                    return false;
                }
            }
            for (uint32_t index = 0; index < node->children.length; index++)
            {
                if (!_node_collect(watcher, watch, node->children.data[index], by_mark, mark, out))
                {
                    return false;
                }
            }
            return true;
        }

        // Every entry at `prefix` or under it that the walk marked `mark` did not see is gone (`by_mark`) - one a later
        // walk saw while it ran counts as seen - or every one. `below_only`, under it and not at it. The index answers
        // what lies there: nothing, in two lookups (an event at a file no directory ever was); an entry
        // alone (a file removed); or a directory's entries, walked through its node in what it holds - never the whole
        // snapshot. The whole watch is its root's node.
        static void _remove_unseen(watcher_slot_t *watcher, watch_slot_t *watch, const char *prefix, bool by_mark, uint64_t mark, bool below_only = false)
        {
            string_t path = string(prefix);
            list_t<char *> removed = {};
            list_init(&removed, allocator_temporary());
            bool held = true;
            snapshot_entry_t *entry = below_only ? nullptr : map_get(&watch->entries, path);
            if (entry)
            {
                watcher->entries_visited++;
                if (!by_mark || entry->mark < mark)
                {
                    held = list_push(&removed, entry->path) != nullptr;
                }
            }
            _node_t **node = map_get(&watch->nodes, path);
            if (held && node)
            {
                held = _node_collect(watcher, watch, *node, by_mark, mark, &removed);
            }
            // **Every removal's event room first, all of them or none**: a directory is never let go with what
            // it held still under it, and nothing is removed untold. Refused: the snapshot as it was, the watch lost, and
            // the next whole walk removes them.
            const char **told = held && removed.length ? allocate_array<const char *>(allocator_temporary(), removed.length) : nullptr;
            held = held && (removed.length == 0 || (told && list_reserve_more(&watcher->events, removed.length)));
            for (uint32_t index = 0; held && index < removed.length; index++)
            {
                const snapshot_entry_t *gone = map_get(&watch->entries, string(removed.data[index]));
                held = _event_room(watcher, watch, removed.data[index], gone->directory, &told[index]);
            }
            if (!held)
            {
                _watch_lost(watch, "the events of what is gone");
                return;
            }
            for (uint32_t index = 0; index < removed.length; index++)
            {
                const snapshot_entry_t *gone = map_get(&watch->entries, string(removed.data[index]));
                _report(watcher, watch, watch_event_type_t::removed, told[index], gone->directory, gone->is_link);
            }
            for (uint32_t index = 0; index < removed.length; index++)
            {
                _remove_entry(watcher, watch, removed.data[index]);
            }
        }

        static void _native_stop(watcher_slot_t *watcher, watch_slot_t *watch);
        static void _reconcile(watcher_slot_t *watcher, watch_slot_t *watch, string_t relative);

        // A directory the walk reads, heard where the platform's source is not recursive; where that cannot be - a limit
        // reached - the whole watch falls back to the poll, said once, its snapshot kept for the poll's first look.
        static void _heard_directory(watcher_slot_t *watcher, watch_slot_t *watch, string_t relative, const char *full_path)
        {
            const char *why = nullptr;
            if (!_source_directory(watcher, watch->native, relative, full_path, &why))
            {
                log_info("filesystem::watch(%s): %s: watched by polling", watch->path, why);
                _native_stop(watcher, watch);
            }
        }

        // The walk's hook (`_walk_hook_t`): each directory a run reads, its start aside, heard before it is listed, on
        // the thread that lists it - a worker of the watcher's pool, or this one. The start was heard on the main thread
        // before `open`: its hearing may make the root's again, which the main thread alone does. A directory that cannot
        // be heard is told to the main thread, which falls the watch back to the poll once the walk is closed: the
        // native is freed by nothing while a walk of it is open.
        static void _run_heard(void *user_data, string_t relative, const char *full_path)
        {
            _walk_run_t *run = (_walk_run_t *)user_data;
            if (string_equals(relative, string(run->start)))
            {
                return;
            }
            _watch_native_t *native = run->watch->native;
            const char *why = nullptr;
            if (!_source_directory(run->watcher, native, relative, full_path, &why))
            {
                lock(native->mutex);
                run->unheard = run->unheard ? run->unheard : why;
                unlock(native->mutex);
            }
        }

        // The walk's other hook: a directory read by the pool for a rescan, which an update pulls without waiting - the
        // loop woken, from the worker, to pull it.
        static void _run_listed(void *user_data)
        {
            atomic_add(&((_walk_run_t *)user_data)->watcher->listed_wakes, 1);
            application::_wake();
        }

        // One walk of the watch from `start` (relative to its root; "" the whole of it) begun, with its rules and its own
        // mark: what it covers forgotten, and its start heard before `open`. A link to a file is watched as what it leads
        // to; a link to a directory is entered only with follow_links, as the walk has it. Its directories are read by
        // the watcher's pool where it has one; a rescan's (`pulled`) wake the loop as they are read.
        static void _run_begin(watcher_slot_t *watcher, watch_slot_t *watch, _walk_run_t *run, string_t start, bool pulled)
        {
            *run = {};
            run->watcher = watcher;
            run->watch = watch;
            run->mark = ++watch->scan_mark;
            run->start = _watch_copy(watcher->allocator, start);
            if (!run->start)
            {
                run->refused = true; // nothing forgotten, nothing opened: `_run_end` keeps the snapshot
                return;
            }
            // The walk reads every rule file at and under its start again, so the rules a native watch asks one path at a
            // time forget them too: a whole walk after the bound, or a directory moved in under a name the tree knew,
            // would else leave events asked of rules the disk no longer has (the consistency fuzz).
            forget(&watch->rules, start);
            // A native watch knows the links its snapshot holds things through: what this walk covers is dropped and
            // recorded again from what it finds - the directories it entered through a link, the start among them when
            // it is a link the walk did not refuse, and the links that lead to a file.
            if (watch->native)
            {
                _followed_drop(watch, start);
            }
            // A platform whose source is not recursive hears each directory the walk reads before it is listed: the
            // start now, the others by the walk's hook (`_run_heard`).
            char directory_path[MAXIMUM_PATH];
            if (watch->native && _watch_join(directory_path, sizeof(directory_path), watch->path, start))
            {
                _heard_directory(watcher, watch, start, directory_path); // which may fall the watch back to the poll
            }
            walk_description_t description = watch->walk;
            description.start = start.length ? run->start : nullptr;
            description.jobs = watcher->jobs;
            _walk_hook_t hook = {};
            hook.before_listing = watch->native ? _run_heard : nullptr;
            hook.listed = pulled && jobs::is_valid(watcher->jobs) ? _run_listed : nullptr;
            hook.user_data = run;
            run->opened = _walk_open_hooked(watcher->allocator, description, hook, &run->walk, &run->refused);
            // A start that is a link had its record dropped with what the walk covers: recorded again - dormant, by
            // `_followed_add`, where its target is gone (fresh seed 3003: a rule file's edit under a followed link walked
            // from the link in the round its directory was moved out). A start refused as a loop needs none: asked again,
            // it is the same loop.
            char start_path[MAXIMUM_PATH];
            if (run->opened && watch->native && start.length && !_walk_start_refused(&run->walk) && _watch_join(start_path, sizeof(start_path), watch->path, start) && is_symbolic_link(start_path))
            {
                _followed_add(watch, start, start_path, false);
            }
        }

        // One entry the run's walk handed back, into the snapshot.
        static void _run_entry(_walk_run_t *run, const walk_entry_t &entry)
        {
            watcher_slot_t *watcher = run->watcher;
            watch_slot_t *watch = run->watch;
            char full_path[MAXIMUM_PATH];
            if (!_watch_join(full_path, sizeof(full_path), watch->path, entry.path))
            {
                return;
            }
            // A link not followed is handed back as itself, and watched as what it leads to: asked of what that is first.
            uint64_t size = entry.size;
            int64_t modified_time = entry.modified_time;
            path_kind_t kind = entry.kind;
            bool unfollowed = entry.is_link && !watch->walk.follow_links;
            if (unfollowed)
            {
                kind = entry.target_kind; // the walk's answer, asked on its thread (`link_targets`): none on this one
                size = entry.target_size;
                modified_time = entry.target_modified_time;
            }
            if (kind == path_kind_t::directory)
            {
                // A directory link handed back and not entered is a loop or past the depth - asked again, it is the same -
                // so it needs no record; one not followed is dormant, heard for the day it leads to a file.
                if (watch->native && entry.is_link && entry.entered)
                {
                    _followed_add(watch, entry.path, full_path, false);
                }
                else if (watch->native && unfollowed)
                {
                    _followed_dormant(watch, entry.path, full_path);
                }
                // Every directory handed back is one of the snapshot's, entered or not - but one handed
                // back unreadable may be gone since its parent listed it: kept only while it is a directory still.
                path_info_t now_info = {};
                if (!entry.unreadable || (info(full_path, &now_info) && now_info.kind == path_kind_t::directory))
                {
                    scan_context_t context = {watcher, watch, run->mark};
                    _visit_directory(&context, full_path, entry.is_link);
                }
                return;
            }
            if (!path_has_extension(entry.path, watch->extensions))
            {
                if (watch->native && entry.is_link)
                {
                    _followed_dormant(watch, entry.path, full_path); // no file of the watch's, but one day a directory
                }
                return;
            }
            if (kind == path_kind_t::file)
            {
                scan_context_t context = {watcher, watch, run->mark};
                _visit_file(&context, full_path, size, modified_time, entry.is_link);
                if (watch->native && entry.is_link)
                {
                    _followed_add(watch, entry.path, full_path, true);
                }
            }
            else if (watch->native && entry.is_link)
            {
                _followed_dormant(watch, entry.path, full_path); // leading nowhere, or to a FIFO or a socket
            }
        }

        // The run's walk pulled until it ends (true) or, with a `deadline`, until the time is spent or the pool has
        // nothing read yet (false, `waiting` saying which: the next update goes on). One entry at least, so a run always
        // moves. No deadline (0): to its end, waiting on the pool.
        static bool _run_step(_walk_run_t *run, float64_t deadline)
        {
            run->waiting = false;
            if (!run->opened)
            {
                return true;
            }
            walk_entry_t entry = {};
            for (;;)
            {
                walk_state_t state = next(&run->walk, &entry, deadline == 0.0);
                if (state == walk_state_t::pending)
                {
                    run->waiting = true;
                    return false;
                }
                if (state != walk_state_t::entry)
                {
                    // Done; or failed, which is a refused room and never "gone": `_run_end` keeps what it did
                    // not see.
                    run->refused = state == walk_state_t::failed;
                    return true;
                }
                _run_entry(run, entry);
                if (deadline > 0.0 && now() >= deadline)
                {
                    return false;
                }
            }
        }

        // The run ended: its walk closed, what was under its start and not seen since it began removed, and - unless a
        // directory could not be heard, which falls the watch back to the poll - the sources its links need made.
        static void _run_end(_walk_run_t *run)
        {
            watcher_slot_t *watcher = run->watcher;
            watch_slot_t *watch = run->watch;
            if (run->opened)
            {
                close(&run->walk); // with a pool, after the directories in flight: no hook runs past here
            }
            const char *unheard = nullptr;
            if (watch->native)
            {
                lock(watch->native->mutex);
                unheard = run->unheard;
                unlock(watch->native->mutex);
            }
            if (run->refused)
            {
                // **A walk that refused a room saw part of what is there**: what it handed over stands - each
                // entry was asked of the disk as it is - and what it did not see is kept, never told removed; the start,
                // the root's record and the targets as they were. The watch is lost: walked whole again.
                if (run->start)
                {
                    pyco::free(watcher->allocator, run->start, strlen(run->start) + 1);
                    run->start = nullptr;
                }
                _watch_lost(watch, "a walk");
                if (unheard)
                {
                    log_info("filesystem::watch(%s): %s: watched by polling", watch->path, unheard);
                    _native_stop(watcher, watch);
                }
                return;
            }
            char prefix[MAXIMUM_PATH];
            _watch_join(prefix, sizeof(prefix), watch->path, string(run->start));
            // **The start is a directory of the snapshot's too**, and a walk never hands its start back:
            // marked seen once the walk has run, where it is a directory still - so one that exists and cannot be read, or
            // is refused as a loop, stays, as the whole walk keeps it (handed back), and one gone between its event and the
            // walk goes with what was under it. The walk says nothing of its start (one that cannot be read is an empty
            // batch), so the disk is asked. A start removed after this look is its own event's to take out: the system
            // tells of it as of any other. A start new to the snapshot was made before what it holds by the first of them
            // (`_entry_made` holds an entry's directory first), or here when it holds nothing.
            path_info_t start_info = {};
            if (run->start[0] && info(prefix, &start_info) && start_info.kind == path_kind_t::directory)
            {
                scan_context_t context = {watcher, watch, run->mark};
                _visit_directory(&context, prefix, watch->link_targets && is_symbolic_link(prefix)); // a start the walk came to by a link
            }
            _remove_unseen(watcher, watch, prefix, true, run->mark);
            watch->scanned_once = watch->scanned_once || !watch->lost; // only a first walk that lost nothing is the baseline
            if (!run->start[0])
            {
                // A whole walk: the root as it found it, which the root's own news is asked against (`_reconcile`).
                path_info_t root_info = {};
                watch->root_seen = info(watch->path, &root_info) && root_info.kind == path_kind_t::directory;
                watch->root_readable = watch->root_seen && _walk_directory_readable(watch->path);
            }
            pyco::free(watcher->allocator, run->start, strlen(run->start) + 1);
            run->start = nullptr;
            if (unheard)
            {
                log_info("filesystem::watch(%s): %s: watched by polling", watch->path, unheard);
                _native_stop(watcher, watch);
                return;
            }
            _targets_sync(watcher, watch);
        }

        // One walk of the watch from `start`, whole, now: the first walk, and the small walks an event makes. A single
        // path's watch looks at its path alone: a file, or a directory - never what it holds.
        static void _walk_from(watcher_slot_t *watcher, watch_slot_t *watch, string_t start)
        {
            if (watch->single_path)
            {
                scan_context_t context = {watcher, watch, ++watch->scan_mark};
                path_info_t path_info;
                bool present = info(watch->path, &path_info);
                if (present && path_info.kind == path_kind_t::file)
                {
                    _visit_file(&context, watch->path, path_info.size, path_info.modified_time, watch->link_targets && is_symbolic_link(watch->path));
                }
                else if (present && path_info.kind == path_kind_t::directory)
                {
                    _visit_directory(&context, watch->path, watch->link_targets && is_symbolic_link(watch->path));
                }
                _remove_unseen(watcher, watch, watch->path, true, context.mark);
                watch->scanned_once = watch->scanned_once || !watch->lost; // only a first look that lost nothing is the baseline
                return;
            }
            _walk_run_t run = {};
            _run_begin(watcher, watch, &run, start, false);
            _run_step(&run, 0.0);
            _run_end(&run);
        }

        // ---- the rescan: a whole walk over iterations ----------------------------------------------

        static void _held_clear(watcher_slot_t *watcher, watch_slot_t *watch)
        {
            for (uint32_t slot = 0; map_next(&watch->held, &slot); slot++)
            {
                pyco::free(watcher->allocator, (void *)watch->held.keys[slot].data, watch->held.keys[slot].length + 1);
            }
            map_clear(&watch->held);
        }

        // The rescan in progress given up, its walk closed - with a pool, after the directories in flight.
        static void _rescan_close(watcher_slot_t *watcher, watch_slot_t *watch)
        {
            if (!watch->rescanning)
            {
                return;
            }
            watch->rescanning = false;
            if (watch->rescan.opened)
            {
                close(&watch->rescan.walk);
            }
            if (watch->rescan.start)
            {
                pyco::free(watcher->allocator, watch->rescan.start, strlen(watch->rescan.start) + 1); // none where its room was refused
            }
            watch->rescan = {};
        }

        // A whole walk the watch needs, begun - one in progress given up for it, and the paths held for it dropped: a
        // walk begun after their events sees what they named. A single file's is one look, made now.
        static void _rescan_begin(watcher_slot_t *watcher, watch_slot_t *watch)
        {
            _rescan_close(watcher, watch);
            _held_clear(watcher, watch);
            watch->lost = false; // the whole walk a lost watch waits for: one refused in turn loses it again
            if (watch->single_path)
            {
                _walk_from(watcher, watch, {});
                return;
            }
            _run_begin(watcher, watch, &watch->rescan, {}, true);
            watch->rescanning = true;
            watcher->rescans_begun++;
        }

        // The rescan pulled until `deadline` (0: to its end). At its end the paths held while it ran are asked of the
        // snapshot it made, each once: an event under it is neither lost nor reported twice.
        static void _rescan_step(watcher_slot_t *watcher, watch_slot_t *watch, float64_t deadline)
        {
            if (!watch->rescanning || !_run_step(&watch->rescan, deadline))
            {
                return;
            }
            watch->rescanning = false; // before its end, which may sync the targets and fall the watch to the poll
            _run_end(&watch->rescan);  // in place: the walk's hook holds the run's address until the walk is closed
            watch->rescan = {};
            map_t<string_t, bool> held = watch->held;
            map_init(&watch->held, watcher->allocator, 16);
            for (uint32_t slot = 0; map_next(&held, &slot); slot++)
            {
                _reconcile(watcher, watch, held.keys[slot]);
            }
            for (uint32_t slot = 0; map_next(&held, &slot); slot++)
            {
                pyco::free(watcher->allocator, (void *)held.keys[slot].data, held.keys[slot].length + 1);
            }
            map_free(&held);
        }

        // A path an event named waits for the rescan in progress, asked once it ends: a rescan is the whole watch, so
        // every path is at or under its start, and a walk from one now would mark what the rescan marks.
        static bool _held_back(watcher_slot_t *watcher, watch_slot_t *watch, string_t relative)
        {
            if (!watch->rescanning)
            {
                return false;
            }
            if (!map_get(&watch->held, relative))
            {
                char *copy = _watch_copy(watcher->allocator, relative);
                if (!copy || !map_set(&watch->held, string_t{copy, relative.length}, true))
                {
                    if (copy)
                    {
                        pyco::free(watcher->allocator, copy, relative.length + 1);
                    }
                    _watch_lost(watch, "a path to ask after the rescan"); // another whole walk after this one
                }
            }
            return true;
        }

        // ---- the native source ------------------------------------------------------------------------

        static bool _rule_file(const watch_slot_t *watch, string_t name)
        {
            const char *names = watch->walk.rule_files;
            while (names && *names)
            {
                const char *end = strchr(names, ';');
                size_t length = end ? (size_t)(end - names) : strlen(names);
                if (length == name.length && memcmp(names, name.data, length) == 0)
                {
                    return true;
                }
                names += length + (end ? 1 : 0);
            }
            return false;
        }

        // One path an event named, relative to the watch's root, asked what it is now (the truth) and compared with
        // the snapshot.
        static void _reconcile(watcher_slot_t *watcher, watch_slot_t *watch, string_t relative)
        {
            for (uint32_t index = 0; watch->native && index < watch->native->followed.length; index++)
            {
                const _followed_t *followed = &watch->native->followed.data[index];
                if (followed->dormant && string_equals(string(followed->relative), relative))
                {
                    watcher->dormant_asks++; // the main thread alone writes the records, so it reads them unlocked
                    break;
                }
            }
            if (watch->single_path)
            {
                if (string_equals(relative, string(watch->single_name)))
                {
                    _walk_from(watcher, watch, {});
                }
                return;
            }
            // **The root's own path is the whole watch's**, walked, while it stands (what hears a watch
            // that is not recursive by its directory's entries names the directory, never the entry): never asked as an
            // entry of itself - a root that is a link not followed would be taken for one the walk hands back and holds
            // nothing under. A root gone goes on below: everything under it removed.
            // **A recursive watch's root's own news walks only what it can mean** (one `touch` of a
            // 630-entry root walked all 630). Its entries tell of themselves, so the root's own event changes what the
            // watch holds only where it can be read where it could not, or the reverse - a chmod that leaves it
            // readable, its time or its attributes walk nothing. The root moved, replaced, or moved away and back with
            // what it held changed elsewhere - the same directory, unseen - is told by every source as events lost, a
            // rescan (`_native_lost`: FSEvents' RootChanged, inotify's IN_IGNORED and the root's name in its parent,
            // Windows' parent's read), and so are the system's drops: never through here. A watch that is not recursive
            // hears its entries by its directory's own path: its walk is one directory deep, and always made.
            path_info_t root_info = {};
            if (!relative.length && info(watch->path, &root_info) && root_info.kind == path_kind_t::directory)
            {
                bool same_access = watch->root_seen && _walk_directory_readable(watch->path) == watch->root_readable;
                if (!(watch->native && watch->native->recursive && same_access))
                {
                    _walk_from(watcher, watch, {});
                }
                return;
            }
            string_t name = path_file_name(relative);
            string_t directory = path_directory(relative);
            if (!_walk_reads(&watch->names, directory))
            {
                return; // under a directory the walk never reads: a skipped name, a hidden one, past the depth
            }
            if (_rule_file(watch, name))
            {
                // A rule file's edit changes what is ignored below it: its directory's rules are read again, and
                // everything under it walked with them - unless the walk never enters the directory (ignored, or past
                // a boundary), where the file is never read.
                // The file's own path asks for the boundaries (its directory's included), its directory for the rules
                // (a rule file is read even when a rule names it).
                // A match that could not be made decides nothing: the watch lost, walked whole again.
                bool beyond = false;
                ignore_match_t file_match = match(&watch->rules, relative, false, &beyond);
                ignore_match_t directory_match = !file_match.refused && !beyond && directory.length ? match(&watch->rules, directory, true) : ignore_match_t{};
                if (file_match.refused || directory_match.refused)
                {
                    _watch_lost(watch, "a rule's answer");
                    return;
                }
                if (beyond || directory_match.verdict == ignore_verdict_t::ignored)
                {
                    return;
                }
                _walk_from(watcher, watch, directory); // which forgets the directory's rules, and those below it
                return;
            }
            if (!_walk_hands_back(&watch->names, relative))
            {
                return; // a name the walk never hands back (a rule file is read whatever its name, as the walk reads it)
            }
            char full_path[MAXIMUM_PATH];
            if (!_watch_join(full_path, sizeof(full_path), watch->path, relative))
            {
                return;
            }
            // The rules first, as the walk asks them: a link not followed is asked as a file (the walk hands it back as
            // one, never entered), anything else as what it is - so nothing under an ignored directory is news, a link
            // among it no more than a file (the consistency fuzz).
            bool unfollowed_link = !watch->walk.follow_links && is_symbolic_link(full_path);
            path_info_t own = {};
            bool present = (unfollowed_link ? _link_target_here(watcher, full_path, &own) : info(full_path, &own)) && own.kind != path_kind_t::none;
            bool beyond = false;
            ignore_match_t path_match = present ? match(&watch->rules, relative, own.kind == path_kind_t::directory && !unfollowed_link, &beyond) : ignore_match_t{};
            if (path_match.refused)
            {
                _watch_lost(watch, "a rule's answer"); // never read as "not ignored"
                return;
            }
            if (path_match.verdict == ignore_verdict_t::ignored)
            {
                return; // an ignored path costs nothing past the rules
            }
            if (beyond)
            {
                return;
            }
            // What the path is decides what is under it; the extensions decide only whether the path itself is news. A
            // path that is no directory now - gone, a file, a link not followed, a FIFO - holds nothing: what a directory
            // here held is gone, whatever the path's own name (the consistency fuzz: standing seed 13,
            // and standing seed 99's link with no extension relinked to a file).
            bool listed = present && own.kind == path_kind_t::file && path_has_extension(relative, watch->extensions);
            // A link not followed that leads to a directory is held as the directory it leads to and never entered:
            // nothing is under it, and its record is dormant, for the day it leads to a file.
            if (unfollowed_link && present && own.kind == path_kind_t::directory)
            {
                _remove_unseen(watcher, watch, full_path, false, 0, true); // what a directory here held
                scan_context_t context = {watcher, watch, ++watch->scan_mark};
                _visit_directory(&context, full_path, true);
                _followed_link(watcher, watch, relative, full_path, false);
                return;
            }
            if (!listed && (unfollowed_link || !present || own.kind != path_kind_t::directory))
            {
                // **A path gone is removed from the highest directory gone with it**: the pending set's
                // order may ask a file before the directory it was in, and that directory is told removed before what it
                // held whatever the order. A directory above that is still there stops the climb: one stat a level.
                if (!present)
                {
                    for (string_t above = path_directory(relative); above.length; above = path_directory(above))
                    {
                        char above_path[MAXIMUM_PATH];
                        if (!_watch_join(above_path, sizeof(above_path), watch->path, above) || exists(above_path))
                        {
                            break;
                        }
                        relative = above;
                        memcpy(full_path, above_path, strlen(above_path) + 1);
                    }
                }
                // No file of the watch's: nothing at the path or under it is the watch's any more, as the poll's walk
                // has it - a file the snapshot had here, what a directory here held, a link's record and its stream.
                _remove_unseen(watcher, watch, full_path, false, 0);
                if (watch->native)
                {
                    _source_forget(watcher, watch->native, relative); // a directory that was here: what heard it and under it, where a platform hears a directory at a time
                }
                _followed_link(watcher, watch, relative, full_path, false);
                return;
            }
            // A link as the walk takes one: a link to a file is watched as what it leads to; a link to a directory is
            // entered only with follow_links, and the walk from it refuses a loop.
            if (unfollowed_link)
            {
                _remove_unseen(watcher, watch, full_path, false, 0, true); // what a directory here held
                scan_context_t context = {watcher, watch, ++watch->scan_mark};
                _visit_file(&context, full_path, own.size, own.modified_time, true);
                _followed_link(watcher, watch, relative, full_path, true);
                return;
            }
            if (own.kind == path_kind_t::directory)
            {
                // A directory that appeared - moved in, made - or one that was known and only had an entry made or
                // removed: walked from it. Its own entries' events come as well, and asking twice changes nothing.
                // So a directory event always walks, and the system's MustScanSubDirs - look under it - needs nothing
                // of its own; the walk holds the directory itself too (`_run_begin`, `_run_end`). One the walk hands back
                // and never enters (a watch that is not recursive) holds nothing the watch has: a walk from it would
                // count its depth from it, and hand back what is below - so it is visited, as the walk hands it back.
                if (_walk_reads(&watch->names, relative))
                {
                    _walk_from(watcher, watch, relative);
                }
                else
                {
                    scan_context_t context = {watcher, watch, ++watch->scan_mark};
                    _visit_directory(&context, full_path, watch->link_targets && is_symbolic_link(full_path));
                }
                return;
            }
            // A file of the watch's where a directory was - made so, or a followed link now leading to a file - holds
            // nothing either: what the directory held is gone. Nothing under the path, the snapshot's count says in a
            // lookup, so a known file's change looks no further.
            _remove_unseen(watcher, watch, full_path, false, 0, true);
            bool link = is_symbolic_link(full_path);
            scan_context_t context = {watcher, watch, ++watch->scan_mark};
            _visit_file(&context, full_path, own.size, own.modified_time, link);
            // A followed link to a file is recorded for its target's news; a file where a link was is not.
            if (link || _followed_has(watch, relative))
            {
                _followed_link(watcher, watch, relative, full_path, link);
            }
        }

        // The pending set taken whole under its mutex, then reconciled here, on the main thread - a path that meets the
        // rescan in progress held until it ends. False where there was nothing to take.
        static bool _drain(watcher_slot_t *watcher, watch_slot_t *watch)
        {
            _watch_native_t *native = watch->native;
            lock(native->mutex);
            bool rescan_all = native->rescan_all;
            native->rescan_all = false;
            map_t<string_t, bool> paths = native->paths;
            map_init(&native->paths, native->allocator, 64);
            unlock(native->mutex);
            bool taken = rescan_all || paths.length > 0;
            if (rescan_all)
            {
                _rescan_begin(watcher, watch); // events lost: a whole walk, one in progress begun again
            }
            else
            {
                for (uint32_t slot = 0; map_next(&paths, &slot); slot++)
                {
                    if (!_held_back(watcher, watch, paths.keys[slot]))
                    {
                        _reconcile(watcher, watch, paths.keys[slot]);
                    }
                }
            }
            for (uint32_t slot = 0; map_next(&paths, &slot); slot++)
            {
                pyco::free(watcher->allocator, (void *)paths.keys[slot].data, paths.keys[slot].length + 1); // the native source's allocator, which may be gone: a reconciliation can fall back to the poll
            }
            map_free(&paths);
            return taken;
        }

        // A native watch's changes that have held for the interval are reported; one still moving waits again.
        static float64_t _settle(watcher_slot_t *watcher, watch_slot_t *watch, float64_t at)
        {
            float64_t next_due = 0.0;
            for (uint32_t index = 0; index < watch->settling.length;)
            {
                snapshot_entry_t *entry = map_get(&watch->entries, string(watch->settling.data[index]));
                if (!entry || !entry->pending)
                {
                    watch->settling.data[index] = watch->settling.data[--watch->settling.length];
                    continue;
                }
                float64_t due = entry->pending_since + watcher->interval;
                if (at < due)
                {
                    next_due = next_due == 0.0 || due < next_due ? due : next_due;
                    index++;
                    continue;
                }
                path_info_t now_info = {};
                bool present = info(entry->path, &now_info) && now_info.kind == path_kind_t::file;
                const char *told_path = nullptr;
                bool unmoved = present && now_info.size == entry->pending_size && now_info.modified_time == entry->pending_modified_time;
                if (unmoved && !_event_room(watcher, watch, entry->path, false, &told_path))
                {
                    _watch_lost(watch, "an event"); // still settling: told at a later turn
                    next_due = next_due == 0.0 || at + watcher->interval < next_due ? at + watcher->interval : next_due;
                    index++;
                    continue;
                }
                if (unmoved)
                {
                    entry->size = now_info.size;
                    entry->modified_time = now_info.modified_time;
                    entry->pending = false;
                    _report(watcher, watch, watch_event_type_t::modified, told_path, false, entry->is_link); // only a file settles
                    watch->settling.data[index] = watch->settling.data[--watch->settling.length];
                    continue;
                }
                if (present)
                {
                    entry->pending_size = now_info.size; // still moving: it has to hold for another interval
                    entry->pending_modified_time = now_info.modified_time;
                    entry->pending_since = at;
                    next_due = next_due == 0.0 || at + watcher->interval < next_due ? at + watcher->interval : next_due;
                }
                index++; // absent: its own event's reconciliation removes it
            }
            return next_due;
        }

        // ---- the native source, what every platform's shares --------------------------------------------

        // A path into the pending set - `first` and `rest` joined - unless it is there already; past the bound, the
        // watch walked whole instead, as the system's own overflow is - and so for a path too long to be held: an event
        // that cannot be asked about is an event lost, never one dropped in silence. True where it is news for the main
        // thread: the path added, or the watch to be walked whole from now.
        static bool _pending_add(_watch_native_t *native, string_t first, string_t rest)
        {
            char joined[MAXIMUM_PATH];
            int written = first.length && rest.length ? snprintf(joined, sizeof(joined), "%.*s/%.*s", (int)first.length, first.data, (int)rest.length, rest.data) : snprintf(joined, sizeof(joined), "%.*s", (int)(first.length ? first.length : rest.length), first.length ? first.data : rest.data);
            bool lost_before = native->rescan_all;
            if (written < 0 || (size_t)written >= sizeof(joined))
            {
                native->rescan_all = true;
                return !lost_before;
            }
            string_t relative = {joined, (uint32_t)written};
            if (map_get(&native->paths, relative))
            {
                return false;
            }
            if (native->paths.length >= native->limit)
            {
                native->rescan_all = true;
                return !lost_before;
            }
            // A refused room is events lost, as a full set is: the watch walked whole, said once.
            char *copy = (char *)allocate(native->allocator, relative.length + 1, 1);
            if (copy)
            {
                memcpy(copy, relative.data, relative.length + 1);
            }
            if (!copy || !map_set(&native->paths, string_t{copy, relative.length}, true))
            {
                if (copy)
                {
                    pyco::free(native->allocator, copy, relative.length + 1);
                }
                if (!lost_before)
                {
                    set_error("filesystem::watch(%s): the room for a path heard was refused: walked whole again", native->root);
                }
                native->rescan_all = true;
                return !lost_before;
            }
            native->pending_added++;
            return true;
        }

        // **What of its root a watch that is not recursive keeps** - the core's filter, whatever the
        // source and whatever it hands over: Linux's directory watch hearing every sibling's writes, Windows' read of a
        // single path's directory, a stream past WATCH_FILE_HEARINGS hearing all that lies under the directory. A path
        // under the root (`rest` of it), or above it (`above`: a directory on the way to it), goes into the pending set:
        // - for a single path, as its own name, asked whole: the path itself, its directory ("" - its entries changed),
        //   or a directory on the way to it; nothing else of its directory, and nothing under the path - one that comes
        //   as a directory is told as that path alone;
        // - for a directory, as an entry of it, or as "" - the directory itself, or one on the way to it - which walks it
        //   whole; nothing deeper.
        // True where it is news.
        static bool _shallow_add(_watch_native_t *native, string_t rest, bool above)
        {
            if (native->single_name)
            {
                if (above || rest.length == 0 || string_equals(rest, string(native->single_name)))
                {
                    return _pending_add(native, {}, string(native->single_name));
                }
                return false;
            }
            if (above)
            {
                return _pending_add(native, {}, {});
            }
            for (uint32_t at = 0; at < rest.length; at++)
            {
                if (rest.data[at] == '/')
                {
                    return false; // deeper than the directory's entries
                }
            }
            return _pending_add(native, {}, rest);
        }

        void _native_heard(_watch_native_t *native, const char *const *paths, size_t count)
        {
            lock(native->mutex);
            bool news = false;
            native->handed += count;
            // A path the system names, under the root as it names it, is that path in the watch - all of it for a watch
            // that is recursive, what is the watch's for one that is not (`_shallow_add`); at or under what a recorded
            // link leads to, it is also the link's path and the rest - once for each link that leads there; above it - a
            // directory over the target moved or removed - it is the link's own path, asked again whole.
            for (size_t index = 0; index < count && !native->rescan_all; index++)
            {
                const char *path = paths[index];
                size_t length = strlen(path);
                string_t rest = {};
                bool recursive = _under(path, length, native->root, native->root_length, &rest); // a recursive hearing's to deliver
                if (recursive && native->recursive)
                {
                    news = _pending_add(native, {}, rest) || news;
                }
                else if (recursive)
                {
                    news = _shallow_add(native, rest, false) || news;
                }
                else if (!native->recursive && _under(native->root, native->root_length, path, length, &rest))
                {
                    recursive = true; // on the way to the root: what hears the way to it, the root's own
                    news = _shallow_add(native, {}, true) || news;
                }
                for (uint32_t record = 0; record < native->followed.length && !native->rescan_all; record++)
                {
                    const _followed_t *followed = &native->followed.data[record];
                    size_t target_length = strlen(followed->target);
                    if (followed->dormant)
                    {
                        // At or above where it leads - the thing made there, or a directory on its way: the link asked
                        // again whole. Under it is never its news: a directory it is not followed into.
                        if (_under(followed->target, target_length, path, length, &rest))
                        {
                            news = _pending_add(native, string(followed->relative), {}) || news;
                        }
                        continue;
                    }
                    recursive = recursive || _under(path, length, followed->target, target_length, &rest);
                    if (_under(path, length, followed->target, target_length, &rest))
                    {
                        news = _pending_add(native, string(followed->relative), rest) || news; // at or under the target
                    }
                    else if (_under(followed->target, target_length, path, length, &rest))
                    {
                        news = _pending_add(native, string(followed->relative), {}) || news; // above it: the link asked again whole
                    }
                }
                // Outside the root and every followed target: a path only a dormant link's hearing delivers - a
                // directory's entries made or gone, never what lies deeper (`_watcher_dormant_heard`, a case's).
                native->dormant_heard += recursive ? 0 : 1;
            }
            if (native->rescan_all)
            {
                for (uint32_t slot = 0; map_next(&native->paths, &slot); slot++)
                {
                    pyco::free(native->allocator, (void *)native->paths.keys[slot].data, native->paths.keys[slot].length + 1);
                }
                map_clear(&native->paths);
            }
            // **The loop is woken only for news**: what a source hands over and the watch keeps none of
            // - a single path's sibling, what lies under a directory not watched recursively, a path already waiting - is
            // no turn of the loop's.
            native->wakes += news ? 1 : 0;
            unlock(native->mutex);
            if (news)
            {
                application::_wake();
            }
        }

        bool _native_relative(_watch_native_t *native, string_t first, string_t rest)
        {
            lock(native->mutex);
            bool news = false;
            if (!native->rescan_all)
            {
                native->handed++;
                news = _pending_add(native, first, rest);
            }
            if (native->rescan_all)
            {
                for (uint32_t slot = 0; map_next(&native->paths, &slot); slot++)
                {
                    pyco::free(native->allocator, (void *)native->paths.keys[slot].data, native->paths.keys[slot].length + 1);
                }
                map_clear(&native->paths);
            }
            native->wakes += news ? 1 : 0; // the caller's wake, counted where it is decided
            unlock(native->mutex);
            return news;
        }

        void _native_lost(_watch_native_t *native)
        {
            lock(native->mutex);
            native->rescan_all = true;
            for (uint32_t slot = 0; map_next(&native->paths, &slot); slot++)
            {
                pyco::free(native->allocator, (void *)native->paths.keys[slot].data, native->paths.keys[slot].length + 1);
            }
            map_clear(&native->paths);
            unlock(native->mutex);
        }

        // **The directory a watch that is not recursive hears now**: its root while that is a directory,
        // else the deepest one standing on the way to it - a prefix of the root as the watch names it, so whatever it
        // hears maps by `_native_heard`'s own comparison, at or above the root. "/" stands, and a drive's root.
        static void _shallow_directory(const _watch_native_t *native, char *out, size_t capacity)
        {
            string_t at = {native->root, native->root_length};
            for (;;)
            {
                snprintf(out, capacity, "%.*s", (int)at.length, at.data);
                path_info_t at_info = {};
                if (info(out, &at_info) && at_info.kind == path_kind_t::directory)
                {
                    return;
                }
                string_t up = path_directory(at);
                if (up.length == 0 && at.length && at.data[0] == '/')
                {
                    up.length = 1; // "/x" is in "/"
                }
                else if (up.length && up.data[up.length - 1] == ':')
                {
                    up.length++; // "C:/x" is in "C:/", never "C:" - the drive's working directory
                }
                if (up.length == 0 || up.length >= at.length)
                {
                    return; // nothing above: what the system answers for it is the answer
                }
                at = up;
            }
        }

        // A native source for the watch, when the platform has one and the volume is local: false for one that is not -
        // the system hears only this machine's changes on a network mount - or that the system refused. Its root is the
        // directory as the system names it - a single path's directory; for a path watched before it exists
        // (`allow_missing`), what stands of it canonical and the rest as written (`_link_destination`).
        static bool _native_start(watcher_slot_t *watcher, watch_slot_t *watch)
        {
            char directory[MAXIMUM_PATH];
            snprintf(directory, sizeof(directory), "%s", watch->path);
            if (watch->single_path)
            {
                // "/x" is in "/", "C:/x" in "C:/" - never "C:", the drive's working directory - and "x" in ".".
                string_t parent = path_directory(string(watch->path));
                const char *after = parent.length == 0 ? (watch->path[0] == '/' ? "/" : ".") : (parent.data[parent.length - 1] == ':' ? "/" : "");
                snprintf(directory, sizeof(directory), "%.*s%s", (int)parent.length, parent.data, after);
            }
            bool refused = false;
            char *root = _canonical_path(watcher->allocator, directory, &refused);
            size_t existing = 0;
            if (!root && !refused && !_link_destination(watcher->allocator, directory, nullptr, &root, &existing, &refused) && !refused)
            {
                return false;
            }
            // A hearing whose room was refused is a watch heard by the poll, said once - never one left deaf.
            _watch_native_t *native = root ? (_watch_native_t *)allocate(watcher->allocator, sizeof(_watch_native_t)) : nullptr;
            if (!native)
            {
                if (root)
                {
                    pyco::free(watcher->allocator, root, strlen(root) + 1);
                }
                log_info("filesystem::watch(%s): the room to hear it was refused: watched by polling", watch->path);
                return false;
            }
            *native = {};
            native->root = root;
            native->root_length = (uint32_t)strlen(root);
            char standing[MAXIMUM_PATH];
            _shallow_directory(native, standing, sizeof(standing));
            _hearing_t hearing = _source_hearing(standing);
            if (hearing != _hearing_t::local)
            {
                if (hearing == _hearing_t::not_local)
                {
                    log_info("filesystem::watch(%s): not a local volume, watched by polling", watch->path);
                }
                pyco::free(watcher->allocator, native->root, native->root_length + 1);
                pyco::free(watcher->allocator, native, sizeof(_watch_native_t));
                return false; // `none`: no native source on this platform, every watch polled, and that is no news
            }
            native->mutex = mutex_create();
            native->allocator = watcher->allocator;
            native->limit = watcher->pending_paths;
            native->recursive = watch->recursive && !watch->single_path;
            native->single_name = watch->single_path ? watch->single_name : nullptr;
            native->follow_links = watch->walk.follow_links;
            map_init(&native->paths, watcher->allocator, 64);
            list_init(&native->followed, watcher->allocator);
            if (!_source_start(watcher, native))
            {
                pyco::destroy(native->mutex);
                map_free(&native->paths);
                list_free(&native->followed);
                pyco::free(watcher->allocator, native->root, native->root_length + 1);
                pyco::free(watcher->allocator, native, sizeof(_watch_native_t));
                return false;
            }
            watch->native = native;
            return true;
        }

        static void _native_stop(watcher_slot_t *watcher, watch_slot_t *watch)
        {
            _watch_native_t *native = watch->native;
            if (!native)
            {
                return;
            }
            // No rescan is open: its hook would reach the native freed below. Nothing stops a watch while one is - every
            // event waits for its end, which closes it first, and a watch's release closes it itself.
            PYCO_ASSERT(!watch->rescanning);
            _source_stop(watcher, native); // and a callback in flight ended, before anything goes
            _followed_free(native);
            for (uint32_t slot = 0; map_next(&native->paths, &slot); slot++)
            {
                pyco::free(native->allocator, (void *)native->paths.keys[slot].data, native->paths.keys[slot].length + 1);
            }
            map_free(&native->paths);
            pyco::destroy(native->mutex);
            pyco::free(watcher->allocator, native->root, native->root_length + 1);
            pyco::free(watcher->allocator, native, sizeof(_watch_native_t));
            watch->native = nullptr;
        }

        // The sources a watch's followed targets need, made to match its records after a walk or a removal: one for
        // each target outside the root and outside every other such target - two links to one directory, or to one
        // inside another, share it - and none for one no record names any more. A source made is followed by a walk
        // from every link that leads into it - the source first, then the walk, as at the watch's start - so a change
        // between the walk that found the link and the source is heard. A target on a volume that is not local cannot
        // be heard: the whole watch falls back to the poll, once, its snapshot kept for the poll's first look to
        // compare with. No case can make such a volume, so that path is unprovoked, as the dropped flags are.
        static void _targets_sync(watcher_slot_t *watcher, watch_slot_t *watch)
        {
            _watch_native_t *native = watch->native;
            if (!native)
            {
                return;
            }
            // A followed link's record refused its room: what it leads to is heard by nothing, so the whole
            // watch falls back to the poll - here, where no walk of it is open.
            if (watch->hearing_refused)
            {
                watch->hearing_refused = false;
                log_info("filesystem::watch(%s): the room to hear a link's target was refused: watched by polling", watch->path);
                _native_stop(watcher, watch);
                return;
            }
            // The main thread alone writes the records, so it reads them here without the mutex. A dormant record is
            // heard for its entries alone, below; it covers nothing and needs no recursive hearing.
            bool held = true;
            list_t<const char *> needed = {};
            list_init(&needed, allocator_temporary());
            for (uint32_t index = 0; index < native->followed.length; index++)
            {
                if (native->followed.data[index].dormant)
                {
                    continue;
                }
                const char *target = native->followed.data[index].heard;
                size_t length = strlen(target);
                string_t rest = {};
                bool covered = _under(target, length, native->root, native->root_length, &rest);
                for (uint32_t other = 0; other < native->followed.length && !covered; other++)
                {
                    if (native->followed.data[other].dormant)
                    {
                        continue;
                    }
                    const char *above = native->followed.data[other].heard;
                    size_t above_length = strlen(above);
                    // Under another outside target, or the same one met earlier.
                    covered = other != index && !_under(above, above_length, native->root, native->root_length, &rest) && _under(target, length, above, above_length, &rest) && (rest.length || other < index);
                }
                if (!covered)
                {
                    held = held && list_push(&needed, (const char *)target);
                }
            }
            // The directories dormant targets lie in, each once, but those a recursive hearing above covers - the root's
            // is the platform's to skip (`_source_entries`), a followed target's here.
            list_t<const char *> entries = {};
            list_init(&entries, allocator_temporary());
            for (uint32_t index = 0; index < native->followed.length; index++)
            {
                if (!native->followed.data[index].dormant)
                {
                    continue;
                }
                const char *directory = native->followed.data[index].heard;
                size_t length = strlen(directory);
                string_t rest = {};
                bool covered = false;
                for (uint32_t other = 0; other < needed.length && !covered; other++)
                {
                    covered = _under(directory, length, needed.data[other], strlen(needed.data[other]), &rest);
                }
                for (uint32_t other = 0; other < entries.length && !covered; other++)
                {
                    covered = strcmp(entries.data[other], directory) == 0;
                }
                if (!covered)
                {
                    held = held && list_push(&entries, directory);
                }
            }
            if (!held)
            {
                log_info("filesystem::watch(%s): the room to hear its links' targets was refused: watched by polling", watch->path);
                _native_stop(watcher, watch);
                return;
            }
            list_t<const char *> started = {};
            list_init(&started, allocator_temporary());
            list_t<const char *> entries_started = {};
            list_init(&entries_started, allocator_temporary());
            const char *unheard = nullptr;
            const char *why = nullptr;
            if (!_source_targets(watcher, native, &needed, &started, &unheard, &why))
            {
                log_info("filesystem::watch(%s): %s, reached through a link, cannot be heard (%s): watched by polling", watch->path, unheard, why);
                _native_stop(watcher, watch);
                return;
            }
            if (!_source_entries(watcher, native, &entries, &entries_started, &unheard, &why))
            {
                log_info("filesystem::watch(%s): %s, where a link leads, cannot be heard (%s): watched by polling", watch->path, unheard, why);
                _native_stop(watcher, watch);
                return;
            }
            // The links into what was just started, asked again - a directory's walked, a file's reconciled, a dormant
            // one's asked whole: copied first, as each records its links again.
            list_t<char *> walks = {};
            list_t<char *> asks = {};
            list_init(&walks, allocator_temporary());
            list_init(&asks, allocator_temporary());
            for (uint32_t index = 0; index < native->followed.length; index++)
            {
                const _followed_t *followed = &native->followed.data[index];
                const list_t<const char *> *begun = followed->dormant ? &entries_started : &started;
                for (uint32_t at = 0; at < begun->length; at++)
                {
                    string_t rest = {};
                    if (_under(followed->heard, strlen(followed->heard), begun->data[at], strlen(begun->data[at]), &rest))
                    {
                        bool asked = followed->dormant || strcmp(followed->heard, followed->target) != 0; // a dormant link, or one to a file
                        char *copy = string_duplicate(allocator_temporary(), followed->relative);
                        held = held && copy && list_push(asked ? &asks : &walks, copy);
                        break;
                    }
                }
            }
            if (!held)
            {
                _watch_lost(watch, "the links to ask again"); // the whole walk asks every one of them
            }
            for (uint32_t index = 0; index < walks.length; index++)
            {
                _walk_from(watcher, watch, string(walks.data[index]));
            }
            for (uint32_t index = 0; index < asks.length; index++)
            {
                _reconcile(watcher, watch, string(asks.data[index]));
            }
        }

        // ---- a watch that is not recursive ----------------------------------------------

        // The files a watch that is not recursive holds, as the system names them, each for its own hearing: a single
        // path's while it is a file, and a directory's file entries.
        // False where a room was refused: a file left out would be a file nothing hears.
        static bool _shallow_files(const watch_slot_t *watch, list_t<const char *> *files)
        {
            const _watch_native_t *native = watch->native;
            if (watch->single_path)
            {
                const snapshot_entry_t *entry = map_get(&watch->entries, string(watch->path));
                if (entry && !entry->directory)
                {
                    const char *file = path_join(allocator_temporary(), string(native->root), string(watch->single_name));
                    return file && list_push(files, file);
                }
                return true;
            }
            _node_t *const *node = map_get(&watch->nodes, string(watch->path));
            for (uint32_t index = 0; node && index < (*node)->entries.length; index++)
            {
                const char *entry_path = (*node)->entries.data[index];
                if (!map_get(&watch->entries, string(entry_path))->directory)
                {
                    const char *file = path_join(allocator_temporary(), string(native->root), path_file_name(string(entry_path)));
                    if (!file || !list_push(files, file))
                    {
                        return false;
                    }
                }
            }
            return true;
        }

        // **What hears a watch that is not recursive, made to match it** (`_source_shallow`): its
        // directory's entries - or, where that does not stand, the deepest directory on the way to it - the way above it,
        // and the files it holds. At the watch's start, after every update that took news, and when a rescan ends; never
        // while one is open, which a walk beside would mark. What hears the directory made anew asks the watch again
        // whole - the hearing first, then the asking - and what the asking finds is made to match in turn, until what is
        // heard holds: a directory made on the way while the hearing moved down is a deeper one to hear at the next turn
        // round. A file's hearing made anew asks the file again: written between its look and its hearing, it is seen.
        static void _shallow_sync(watcher_slot_t *watcher, watch_slot_t *watch)
        {
            for (;;)
            {
                _watch_native_t *native = watch->native;
                if (!native || native->recursive || watch->rescanning)
                {
                    return;
                }
                char heard[MAXIMUM_PATH];
                _shallow_directory(native, heard, sizeof(heard));
                list_t<const char *> files = {};
                list_init(&files, allocator_temporary());
                if (strcmp(heard, native->root) == 0 && !_shallow_files(watch, &files))
                {
                    log_info("filesystem::watch(%s): the room to hear its files was refused: watched by polling", watch->path);
                    _native_stop(watcher, watch);
                    return;
                }
                list_t<const char *> started = {};
                list_init(&started, allocator_temporary());
                bool moved = false;
                const char *why = nullptr;
                if (!_source_shallow(watcher, native, heard, &files, &moved, &started, &why))
                {
                    log_info("filesystem::watch(%s): %s cannot be heard (%s): watched by polling", watch->path, heard, why);
                    _native_stop(watcher, watch);
                    return;
                }
                if (moved)
                {
                    _walk_from(watcher, watch, {});
                    continue;
                }
                list_t<char *> asks = {};
                list_init(&asks, allocator_temporary());
                bool held = true;
                for (uint32_t index = 0; index < started.length && held; index++)
                {
                    string_t name = watch->single_path ? string(watch->single_name) : path_file_name(string(started.data[index]));
                    char *copy = _watch_copy(allocator_temporary(), name);
                    held = copy && list_push(&asks, copy);
                }
                if (!held)
                {
                    _watch_lost(watch, "the files to ask again"); // the whole walk asks every one of them
                }
                for (uint32_t index = 0; index < asks.length; index++)
                {
                    _reconcile(watcher, watch, string(asks.data[index]));
                }
                return;
            }
        }

        // ---- the watcher -----------------------------------------------------------------------------

        static void _watcher_update_hook(void *user_data)
        {
            watcher_slot_t *slot = (watcher_slot_t *)user_data;
            update(slot->self);
            // What a look found is the app's to read for this iteration and no longer (`update` clears it at the next),
            // so an iteration whose look found a change is followed by a frame. A look that found none says nothing.
            if (slot->events.length)
            {
                application::_frame_wanted();
            }
            if (!slot->active)
            {
                return;
            }
            // The next turn the watcher needs: the poll's next look, if any watch is polled, and the nearest change
            // still settling. A native watch at rest asks for none - its system wakes the loop.
            float64_t at = now();
            float64_t soonest = 0.0;
            bool any_polled = false;
            bool rescan_ready = false; // a rescan with more to pull now: a pool's still reading wakes the loop itself
            for (uint32_t watch_index = 0; watch_index < slot->watches.capacity; watch_index++)
            {
                watch_slot_t *watch = &slot->watches.items[watch_index];
                if (!watch->path)
                {
                    continue;
                }
                any_polled = any_polled || !watch->native || watch->lost; // a lost watch waits for the poll's turn
                rescan_ready = rescan_ready || (watch->rescanning && !watch->rescan.waiting);
                for (uint32_t index = 0; index < watch->settling.length; index++)
                {
                    snapshot_entry_t *entry = map_get(&watch->entries, string(watch->settling.data[index]));
                    if (entry && entry->pending)
                    {
                        float64_t due = entry->pending_since + slot->interval - at;
                        soonest = soonest == 0.0 || due < soonest ? (due > 0.0 ? due : 0.001) : soonest;
                    }
                }
            }
            if (rescan_ready)
            {
                application::_iteration_by(0.0);
            }
            if (any_polled)
            {
                uint64_t ticks = SDL_GetTicksNS();
                uint64_t interval_ns = (uint64_t)(slot->interval * 1.0e9f);
                uint64_t since = slot->last_scan_ticks ? ticks - slot->last_scan_ticks : interval_ns;
                float64_t poll_due = since < interval_ns ? (float64_t)(interval_ns - since) / 1.0e9 : 0.0;
                soonest = soonest == 0.0 || poll_due < soonest ? poll_due : soonest;
                application::_iteration_by(soonest);
                slot->clock_asks++;
            }
            else if (soonest > 0.0)
            {
                application::_iteration_by(soonest);
                slot->clock_asks++;
            }
        }

        watcher_t create_watcher(const watcher_description_t &description)
        {
            // The registry on the filesystem's own allocator (`_filesystem_allocator`, which a case may refuse):
            // refused, nothing is made, and the next create asks again.
            if (!g_watchers.items && !pool_init(&g_watchers, _filesystem_allocator(), handle_type_t::watcher, MAXIMUM_WATCHERS))
            {
                set_error("filesystem::create_watcher: the room for the watchers was refused");
                return {};
            }
            handle_t handle = pool_alloc(&g_watchers);
            if (!handle_is_valid(handle))
            {
                set_error("filesystem::create_watcher: too many watchers (MAXIMUM_WATCHERS = %u)", MAXIMUM_WATCHERS);
                return {};
            }
            watcher_slot_t *slot = pool_get(&g_watchers, handle);
            slot->allocator = description.allocator ? description.allocator : allocator_default();
            slot->interval = description.interval > 0.0f ? description.interval : 0.25f;
            slot->pending_paths = description.pending_paths ? description.pending_paths : WATCH_PENDING_PATHS;
            slot->jobs = description.jobs;
            slot->rescan_budget = WATCH_RESCAN_BUDGET;
            slot->self = {handle};
            list_init(&slot->events, slot->allocator);
            // Its watches' pool and its queue, or no watcher: never one whose every watch is refused.
            bool held = pool_init(&slot->watches, slot->allocator, handle_type_t::watch, MAXIMUM_WATCHES, handle_index(handle) + 1);
            if (!held || !_queue_open(slot))
            {
                if (held)
                {
                    pool_free(&slot->watches);
                }
                pool_release(&g_watchers, handle);
                set_error("filesystem::create_watcher: the room for its watches was refused");
                return {};
            }
            slot->active = true;
            slot->hooked = application::_add_hook(_watcher_update_hook, slot);
            if (!slot->hooked)
            {
                log_debug("filesystem: no application; call filesystem::update(watcher) yourself");
            }
            return {handle};
        }

        static void _watch_release(watcher_slot_t *watcher, handle_t handle)
        {
            watch_slot_t *watch = pool_get(&watcher->watches, handle);
            if (!watch)
            {
                return;
            }
            _rescan_close(watcher, watch); // first, with a pool after the directories in flight: its hook reaches the native
            _held_clear(watcher, watch);
            map_free(&watch->held);
            _native_stop(watcher, watch);
            for (uint32_t entry_slot = 0; map_next(&watch->entries, &entry_slot); entry_slot++)
            {
                snapshot_entry_t *entry = &watch->entries.values[entry_slot];
                pyco::free(watcher->allocator, entry->path, strlen(entry->path) + 1);
            }
            map_free(&watch->entries);
            for (uint32_t node_slot = 0; map_next(&watch->nodes, &node_slot); node_slot++)
            {
                _node_t *node = watch->nodes.values[node_slot];
                list_free(&node->entries);
                list_free(&node->children);
                pyco::free(watcher->allocator, node->path, strlen(node->path) + 1);
                pyco::free(watcher->allocator, node, sizeof(_node_t));
            }
            map_free(&watch->nodes);
            list_free(&watch->settling);
            close(&watch->rules);
            _walk_names_close(watcher->allocator, &watch->names);
            const char *const strings[] = {watch->path, watch->extensions, watch->single_name, watch->walk.rule_files, watch->walk.skip_names, watch->walk.boundary_names};
            for (uint32_t index = 0; index < PYCO_COUNT_OF(strings); index++)
            {
                if (strings[index])
                {
                    pyco::free(watcher->allocator, (void *)strings[index], strlen(strings[index]) + 1);
                }
            }
            if (watch->walk.extras)
            {
                pyco::free(watcher->allocator, (void *)watch->walk.extras, sizeof(ignore_rules_t *) * watch->walk.extra_count);
            }
            pool_release(&watcher->watches, handle);
        }

        void destroy(watcher_t watcher)
        {
            watcher_slot_t *slot = _watcher_slot(watcher);
            if (!slot)
            {
                return;
            }
            if (slot->hooked)
            {
                application::_remove_hook(slot);
            }
            for (uint32_t watch_index = 0; watch_index < slot->watches.capacity; watch_index++)
            {
                if (slot->watches.items[watch_index].path)
                {
                    _watch_release(slot, slot->watches.items[watch_index].self.handle);
                }
            }
            _queue_close(slot);
            pool_free(&slot->watches);
            list_free(&slot->events);
            pool_release(&g_watchers, watcher.handle);
        }

        bool is_valid(watcher_t watcher) { return _watcher_slot(watcher) != nullptr; }

        bool _watchers_table_reset()
        {
            if (!g_watchers.items)
            {
                return true; // no registry was ever made
            }
            if (g_watchers.count != 0)
            {
                set_error("filesystem::_watchers_table_reset: %u watcher(s) alive, so the registry stays", g_watchers.count);
                return false;
            }
            pool_free(&g_watchers);
            return true;
        }

        watch_t watch(watcher_t watcher, const watch_description_t &description)
        {
            watcher_slot_t *slot = _watcher_slot(watcher);
            if (!slot)
            {
                set_error("filesystem::watch: invalid watcher");
                return {};
            }
            if (!description.path || !description.path[0])
            {
                set_error("filesystem::watch: path is required");
                return {};
            }
            // A path that does not exist is refused unless the description allows it: then it is a
            // single path's watch, heard where it would be made, told created when it comes - whatever it comes as.
            path_info_t path_info = {};
            bool present = info(description.path, &path_info) && path_info.kind != path_kind_t::none;
            if (!present && !description.allow_missing)
            {
                set_error("filesystem::watch(%s): does not exist", description.path);
                return {};
            }
            handle_t handle = pool_alloc(&slot->watches);
            if (!handle_is_valid(handle))
            {
                set_error("filesystem::watch: too many watches (MAXIMUM_WATCHES = %u)", MAXIMUM_WATCHES);
                return {};
            }
            watch_slot_t *watch_slot = pool_get(&slot->watches, handle);
            watch_slot->self = {handle};
            watch_slot->path = path_normalize(slot->allocator, string(description.path));
            watch_slot->extensions = description.extensions ? string_duplicate(slot->allocator, description.extensions) : nullptr;
            // **Every room asked**: a refusal answers {} + error, and `_watch_release` gives back a slot as far
            // as it got - never a watch with half its names, its rules or its snapshot.
            bool held = watch_slot->path && (!description.extensions || watch_slot->extensions);
            watch_slot->recursive = description.recursive;
            watch_slot->directories = description.directories;
            watch_slot->link_targets = description.link_targets;
            watch_slot->single_path = !present || path_info.kind != path_kind_t::directory;
            if (held && watch_slot->single_path)
            {
                watch_slot->single_name = _watch_copy(slot->allocator, path_file_name(string(watch_slot->path)));
                held = watch_slot->single_name != nullptr;
            }
            walk_description_t *walk = &watch_slot->walk;
            walk->root = watch_slot->path;
            walk->rule_files = description.rule_files ? string_duplicate(slot->allocator, description.rule_files) : nullptr;
            walk->skip_names = description.skip_names ? string_duplicate(slot->allocator, description.skip_names) : nullptr;
            walk->boundary_names = description.boundary_names ? string_duplicate(slot->allocator, description.boundary_names) : nullptr;
            held = held && (!description.rule_files || walk->rule_files) && (!description.skip_names || walk->skip_names) && (!description.boundary_names || walk->boundary_names);
            if (held && description.extra_count)
            {
                const ignore_rules_t **extras = (const ignore_rules_t **)allocate(slot->allocator, sizeof(ignore_rules_t *) * description.extra_count);
                if (extras)
                {
                    memcpy(extras, description.extras, sizeof(ignore_rules_t *) * description.extra_count);
                    walk->extras = extras;
                    walk->extra_count = description.extra_count;
                }
                held = extras != nullptr;
            }
            walk->rule_options = description.rule_options;
            walk->boundary_fresh = description.boundary_fresh;
            walk->skip_hidden = description.skip_hidden;
            walk->follow_links = description.follow_links;
            walk->with_details = true;
            walk->link_targets = true; // what a link leads to, the target's size and time with it: the walk's to ask, never the main thread's
            walk->maximum_depth = description.recursive ? 0 : 1;
            held = held && _walk_names_open(slot->allocator, *walk, &watch_slot->names);
            map_init(&watch_slot->entries, slot->allocator);
            map_init(&watch_slot->nodes, slot->allocator);
            map_init(&watch_slot->held, slot->allocator);
            list_init(&watch_slot->settling, slot->allocator);
            held = held && map_reserve(&watch_slot->entries, 64) && map_reserve(&watch_slot->nodes, 64) && map_reserve(&watch_slot->held, 16);
            if (held && !watch_slot->single_path)
            {
                held = open(slot->allocator, {.root = watch_slot->path, .rule_files = walk->rule_files, .extras = walk->extras, .extra_count = walk->extra_count, .rule_options = walk->rule_options, .boundary_names = walk->boundary_names, .boundary_fresh = walk->boundary_fresh}, &watch_slot->rules);
            }
            if (!held)
            {
                _watch_release(slot, handle);
                set_error("filesystem::watch(%s): the room for the watch was refused", description.path);
                return {};
            }
            // What hears it first, then the first walk: a change made between the two is heard, and asking it again of a
            // file the walk saw changes nothing. A watch that is not recursive makes its hearing to match it, whose first
            // asking is the first walk (`_shallow_sync`).
            if (!description.poll)
            {
                _native_start(slot, watch_slot);
            }
            if (watch_slot->native && watch_slot->native->recursive)
            {
                _walk_from(slot, watch_slot, {});
            }
            else if (watch_slot->native)
            {
                _shallow_sync(slot, watch_slot);
            }
            // **Every watch's first walk is here**, polled too - and one whose hearing fell back to the poll
            // before its first asking: its baseline is the tree as `watch` found it, so a change after is told, never
            // taken into a first look made later in silence.
            if (!watch_slot->scanned_once && !watch_slot->lost)
            {
                _walk_from(slot, watch_slot, {});
            }
            // **A first walk that refused a room** is no watch: synchronous, its caller waits on it, and a watch
            // holding part of what is there would be a door that said yes and meant no.
            if (watch_slot->lost)
            {
                _watch_release(slot, handle);
                set_error("filesystem::watch(%s): the room for its first walk was refused", description.path);
                return {};
            }
            return {handle};
        }

        void unwatch(watcher_t watcher, watch_t watch_handle)
        {
            watcher_slot_t *slot = _watcher_slot(watcher);
            if (slot)
            {
                _watch_release(slot, watch_handle.handle);
            }
        }

        // Every watch walked now, whatever its source: the poll's look, and a native watch's correction of last resort.
        // A native watch's change is told once it has held for the interval, by whichever look finds it held - an
        // update's settle or this one's (a follow-up): a scan alone, with no application to update, tells a
        // rewrite once one scan has seen it and a later one, past the interval, finds it unmoved. Every watch is
        // settled after its walk: only a native look parks a change to settle, so a polled watch has nothing waiting.
        void scan(watcher_t watcher)
        {
            watcher_slot_t *slot = _watcher_slot(watcher);
            if (!slot)
            {
                return;
            }
            uint64_t ticks = SDL_GetTicksNS();
            slot->last_scan_ticks = ticks ? ticks : 1;
            list_clear(&slot->events);
            for (uint32_t watch_index = 0; watch_index < slot->watches.capacity; watch_index++)
            {
                watch_slot_t *watch = &slot->watches.items[watch_index];
                if (watch->path)
                {
                    if (watch->native)
                    {
                        _drain(slot, watch); // what the system said first, so nothing it named is asked twice later
                    }
                    _rescan_begin(slot, watch); // one in progress begun again, and finished now
                    _rescan_step(slot, watch, 0.0);
                    _shallow_sync(slot, watch);
                    _settle(slot, watch, now()); // held for the interval, told; first seen by this walk, not yet
                }
            }
        }

        void update(watcher_t watcher)
        {
            watcher_slot_t *slot = _watcher_slot(watcher);
            if (!slot)
            {
                return;
            }
            list_clear(&slot->events); // events are only valid for the iteration after the look that found them
            float64_t at = now();
            float64_t deadline = at + slot->rescan_budget; // the rescans' time in this update, every watch's together
            bool poll_due = false;
            uint64_t ticks = SDL_GetTicksNS();
            uint64_t interval_ns = (uint64_t)(slot->interval * 1.0e9f);
            if (!slot->last_scan_ticks || ticks - slot->last_scan_ticks >= interval_ns)
            {
                poll_due = true;
                slot->last_scan_ticks = ticks ? ticks : 1;
            }
            for (uint32_t watch_index = 0; watch_index < slot->watches.capacity; watch_index++)
            {
                watch_slot_t *watch = &slot->watches.items[watch_index];
                if (!watch->path)
                {
                    continue;
                }
                bool native = watch->native != nullptr;
                bool taken = native && _drain(slot, watch);
                // The poll's look - one still going when the next is due goes on - or a lost watch walked whole again,
                // at the poll's turn too: a refusal that holds costs a walk an interval, never a loop spun.
                if (poll_due && !watch->rescanning && (!native || watch->lost))
                {
                    _rescan_begin(slot, watch);
                }
                bool rescanning = watch->rescanning;
                _rescan_step(slot, watch, deadline);
                if (taken || (rescanning && !watch->rescanning))
                {
                    _shallow_sync(slot, watch); // what it holds may have changed: its hearing made to match
                }
                // Every watch is settled after its walk: only a native look parks a change to settle, so a polled watch
                // has nothing waiting.
                _settle(slot, watch, at);
            }
        }

        uint32_t event_count(watcher_t watcher)
        {
            watcher_slot_t *slot = _watcher_slot(watcher);
            return slot ? slot->events.length : 0;
        }

        const watch_event_t *events(watcher_t watcher)
        {
            watcher_slot_t *slot = _watcher_slot(watcher);
            return slot ? slot->events.data : nullptr;
        }

        void set_interval(watcher_t watcher, float32_t interval)
        {
            watcher_slot_t *slot = _watcher_slot(watcher);
            if (slot)
            {
                slot->interval = interval > 0.0f ? interval : 0.25f;
            }
        }

        // From filesystem's own _shutdown: the hooks go before the loop that runs them.
        uint32_t _watcher_streams(watcher_t watcher)
        {
            watcher_slot_t *slot = _watcher_slot(watcher);
            uint32_t streams = 0;
            for (uint32_t watch_index = 0; slot && watch_index < slot->watches.capacity; watch_index++)
            {
                const _watch_native_t *native = slot->watches.items[watch_index].path ? slot->watches.items[watch_index].native : nullptr;
                if (native)
                {
                    streams += _source_count(native);
                }
            }
            return streams;
        }

        uint64_t _watcher_entries_visited(watcher_t watcher)
        {
            watcher_slot_t *slot = _watcher_slot(watcher);
            return slot ? slot->entries_visited : 0;
        }

        void _watcher_rescan_budget(watcher_t watcher, float64_t seconds)
        {
            watcher_slot_t *slot = _watcher_slot(watcher);
            if (slot)
            {
                slot->rescan_budget = seconds;
            }
        }

        uint64_t _watcher_rescans_begun(watcher_t watcher)
        {
            watcher_slot_t *slot = _watcher_slot(watcher);
            return slot ? slot->rescans_begun : 0;
        }

        uint64_t _watcher_dormant_asks(watcher_t watcher)
        {
            watcher_slot_t *slot = _watcher_slot(watcher);
            return slot ? slot->dormant_asks : 0;
        }

        uint64_t _watcher_clock_asks(watcher_t watcher)
        {
            watcher_slot_t *slot = _watcher_slot(watcher);
            return slot ? slot->clock_asks : 0;
        }

        uint64_t _watcher_link_target_asks(watcher_t watcher)
        {
            watcher_slot_t *slot = _watcher_slot(watcher);
            return slot ? slot->link_target_asks : 0;
        }

        uint64_t _watcher_dormant_heard(watcher_t watcher)
        {
            watcher_slot_t *slot = _watcher_slot(watcher);
            uint64_t heard = 0;
            for (uint32_t watch_index = 0; slot && watch_index < slot->watches.capacity; watch_index++)
            {
                _watch_native_t *native = slot->watches.items[watch_index].path ? slot->watches.items[watch_index].native : nullptr;
                if (native)
                {
                    lock(native->mutex);
                    heard += native->dormant_heard;
                    unlock(native->mutex);
                }
            }
            return heard;
        }

        _watcher_heard_t _watcher_heard(watcher_t watcher)
        {
            watcher_slot_t *slot = _watcher_slot(watcher);
            _watcher_heard_t heard = {};
            for (uint32_t watch_index = 0; slot && watch_index < slot->watches.capacity; watch_index++)
            {
                _watch_native_t *native = slot->watches.items[watch_index].path ? slot->watches.items[watch_index].native : nullptr;
                if (native)
                {
                    lock(native->mutex);
                    heard.handed += native->handed;
                    heard.pending += native->pending_added;
                    heard.wakes += native->wakes;
                    unlock(native->mutex);
                }
            }
            return heard;
        }

        uint32_t _watcher_listed_wakes(watcher_t watcher)
        {
            watcher_slot_t *slot = _watcher_slot(watcher);
            return slot ? (uint32_t)atomic_load(&slot->listed_wakes) : 0;
        }

        void _watcher_walk_from(watcher_t watcher, const char *relative)
        {
            watcher_slot_t *slot = _watcher_slot(watcher);
            if (!slot)
            {
                return;
            }
            list_clear(&slot->events);
            for (uint32_t watch_index = 0; watch_index < slot->watches.capacity; watch_index++)
            {
                watch_slot_t *watch = &slot->watches.items[watch_index];
                if (watch->path && !watch->single_path)
                {
                    _walk_from(slot, watch, string(relative));
                }
            }
        }

        bool _watcher_pending_has(watcher_t watcher, const char *relative)
        {
            watcher_slot_t *slot = _watcher_slot(watcher);
            bool has = false;
            for (uint32_t watch_index = 0; slot && watch_index < slot->watches.capacity && !has; watch_index++)
            {
                _watch_native_t *native = slot->watches.items[watch_index].path ? slot->watches.items[watch_index].native : nullptr;
                if (native)
                {
                    lock(native->mutex);
                    has = map_get(&native->paths, string(relative)) != nullptr;
                    unlock(native->mutex);
                }
            }
            return has;
        }

        void _watcher_events_lost(watcher_t watcher)
        {
            watcher_slot_t *slot = _watcher_slot(watcher);
            for (uint32_t watch_index = 0; slot && watch_index < slot->watches.capacity; watch_index++)
            {
                if (slot->watches.items[watch_index].path && slot->watches.items[watch_index].native)
                {
                    _native_lost(slot->watches.items[watch_index].native);
                }
            }
        }

        bool _watcher_rescanning(watcher_t watcher)
        {
            watcher_slot_t *slot = _watcher_slot(watcher);
            for (uint32_t watch_index = 0; slot && watch_index < slot->watches.capacity; watch_index++)
            {
                if (slot->watches.items[watch_index].path && slot->watches.items[watch_index].rescanning)
                {
                    return true;
                }
            }
            return false;
        }

        bool _watcher_index_agrees(watcher_t watcher)
        {
            watcher_slot_t *slot = _watcher_slot(watcher);
            for (uint32_t watch_index = 0; slot && watch_index < slot->watches.capacity; watch_index++)
            {
                watch_slot_t *watch = &slot->watches.items[watch_index];
                if (!watch->path)
                {
                    continue;
                }
                // Every entry in its directory's node, where its index says; the directories' entries counted.
                map_t<string_t, uint32_t> direct = {};
                map_init(&direct, allocator_temporary(), 64);
                for (uint32_t entry_slot = 0; map_next(&watch->entries, &entry_slot); entry_slot++)
                {
                    const snapshot_entry_t *entry = &watch->entries.values[entry_slot];
                    string_t directory = {};
                    if (!_directory_of(watch, entry->path, &directory))
                    {
                        continue; // a single file's, in no directory of the watch
                    }
                    _node_t **node = map_get(&watch->nodes, directory);
                    if (!node || entry->index_in_directory >= (*node)->entries.length || (*node)->entries.data[entry->index_in_directory] != entry->path)
                    {
                        return false;
                    }
                    uint32_t *count = map_get(&direct, directory);
                    if (count)
                    {
                        (*count)++;
                    }
                    else
                    {
                        map_set(&direct, directory, 1u);
                    }
                }
                // Every node holding something, its files exactly its directory's entries, linked where its index says
                // into its parent, the node of the directory above it - and the children, every node but the root's.
                size_t root_length = strlen(watch->path);
                uint32_t children = 0;
                bool has_root = false;
                for (uint32_t node_slot = 0; map_next(&watch->nodes, &node_slot); node_slot++)
                {
                    const _node_t *node = watch->nodes.values[node_slot];
                    const uint32_t *count = map_get(&direct, string(node->path));
                    if (node->entries.length + node->children.length == 0 || node->entries.length != (count ? *count : 0))
                    {
                        return false;
                    }
                    children += node->children.length;
                    if (strlen(node->path) <= root_length)
                    {
                        has_root = true;
                        if (node->parent)
                        {
                            return false;
                        }
                        continue;
                    }
                    _node_t **parent = map_get(&watch->nodes, _directory_above(watch, string(node->path)));
                    if (!parent || node->parent != *parent || node->index_in_parent >= (*parent)->children.length || (*parent)->children.data[node->index_in_parent] != node)
                    {
                        return false;
                    }
                    // And the directory itself an entry of the snapshot's, of its kind.
                    const snapshot_entry_t *own = map_get(&watch->entries, string(node->path));
                    if (!own || !own->directory)
                    {
                        return false;
                    }
                }
                if (children + (has_root ? 1u : 0u) != watch->nodes.length)
                {
                    return false;
                }
            }
            return true;
        }

        void _watchers_shutdown()
        {
            if (!g_watchers.items)
            {
                return;
            }
            for (uint32_t watcher_index = 0; watcher_index < g_watchers.capacity; watcher_index++)
            {
                watcher_slot_t *slot = &g_watchers.items[watcher_index];
                if (slot->active && slot->hooked)
                {
                    application::_remove_hook(slot);
                    slot->hooked = false;
                }
            }
        }
    } // namespace filesystem
} // namespace pyco
