// drag.cpp - the drag in flight: one per process, because there is one pointer. Its
// flavours' bytes in one block, the operations its source allows, and its end - which frees the
// block, or hands it to a caller that reports the end to something still reading it. The ui begins
// a session for an item's payload and ends it at the drop; nothing here knows that, and nothing
// here needs SDL, so a headless ui with no application::init drags exactly as a windowed one does.
//
// And the drag from another application: which window the OS's drag is over, where it
// last was, what was read of it ahead of its drop and what was dropped - content, and never a
// session. A session is begun from that content by whoever resolves the drag, through
// `_drop_session`, and ended by it; what is here only keeps the content until then, says whether
// the read and the drop agree, and holds the one hand: while such a drag is over a window no other
// session begins. events.cpp makes these calls out of SDL's drop events; a case makes them itself.

#include "internal.h"
#include <string.h> // memcpy, memcmp, strlen

namespace pyco
{
    namespace application
    {
        static bool _flavor_has_bytes(const clipboard_flavor_t &flavor)
        {
            return flavor.mime_type && flavor.mime_type[0] && flavor.data && flavor.size;
        }

        // Where each kept flavour's bytes and mime type go: the array first, then per flavour its
        // bytes - aligned as an allocation is, so a target reading an id or a struct out of them
        // meets no unaligned load - and its mime type after them. The size and the copy are one
        // walk with and without a block to write to, so the two cannot disagree about the layout.
        static bool _flavor_kept(const clipboard_flavor_t &flavor, bool external);

        static size_t _drag_layout(const clipboard_flavor_t *flavors, uint32_t count, uint32_t kept, uint8_t *block, bool external)
        {
            clipboard_flavor_t *copies = (clipboard_flavor_t *)block;
            size_t cursor = sizeof(clipboard_flavor_t) * kept;
            uint32_t written = 0;
            for (uint32_t index = 0; index < count; index++)
            {
                const clipboard_flavor_t &flavor = flavors[index];
                if (!_flavor_kept(flavor, external))
                {
                    continue;
                }
                cursor = align_up(cursor, DEFAULT_ALIGNMENT);
                size_t data_at = cursor;
                cursor += flavor.size;
                size_t name_at = cursor;
                size_t name_size = strlen(flavor.mime_type) + 1;
                cursor += name_size;
                if (block)
                {
                    memcpy(block + data_at, flavor.data, flavor.size);
                    memcpy(block + name_at, flavor.mime_type, name_size);
                    copies[written] = {(const char *)(block + name_at), block + data_at, flavor.size};
                }
                written++;
            }
            return cursor;
        }

        // **A name under OWN_FORMAT_PREFIX is the process's own** (the constant): the lists'
        // flavour names a list by an id of this process and the game family's holds a pointer,
        // which is sound inside one process and nowhere else. So a session begun from outside
        // carries no flavour of that namespace, whatever offered it - and a
        // pattern with a star in it takes none of them either, the ui's format rule asking this
        // very function. Asked of the name as a mime type is compared - without regard to case,
        // and with the blanks the ui's parser reads as nothing at the start and round the '/'
        // read so here too, so the two doors cannot disagree about a spelling - and of the
        // namespace and not of the names in it today. The prefix is lowercase (its static_assert), so the
        // given name's case alone is folded.
        static const char *_own_part(const char *at, const char *part, uint32_t length)
        {
            for (uint32_t index = 0; index < length; index++, part++, at++)
            {
                char character = *at >= 'A' && *at <= 'Z' ? (char)(*at - 'A' + 'a') : *at;
                if (character != *part)
                {
                    return nullptr;
                }
            }
            return at;
        }

        static const char *_own_blanks(const char *at)
        {
            while (*at == ' ' || *at == '\t')
            {
                at++;
            }
            return at;
        }

        bool _own_namespace(const char *mime_type)
        {
            // the prefix's two parts either side of its one '/'
            uint32_t type_length = 0;
            while (OWN_FORMAT_PREFIX[type_length] != '/')
            {
                type_length++;
            }
            const char *subtype = OWN_FORMAT_PREFIX + type_length + 1;
            const char *at = mime_type ? _own_part(_own_blanks(mime_type), OWN_FORMAT_PREFIX, type_length) : nullptr;
            at = at ? _own_part(_own_blanks(at), "/", 1) : nullptr;
            return at && _own_part(_own_blanks(at), subtype, (uint32_t)strlen(subtype)) != nullptr;
        }

        // What a session carries of what it is offered: every flavour with a name and bytes - and,
        // from outside, none of the process's own namespace. One predicate for the count and for
        // the layout's two walks, so they cannot disagree about which flavours those are.
        static bool _flavor_kept(const clipboard_flavor_t &flavor, bool external)
        {
            return _flavor_has_bytes(flavor) && !(external && _own_namespace(flavor.mime_type));
        }

        static uint64_t _drag_begin_as(const clipboard_flavor_t *flavors, uint32_t count, uint32_t operations, bool carried, bool external)
        {
            if (state.drag.serial)
            {
                return 0; // one pointer, one drag: a second is refused whoever asks for it
            }
            uint32_t kept = 0;
            for (uint32_t index = 0; flavors && index < count; index++)
            {
                if (_flavor_kept(flavors[index], external))
                {
                    kept++;
                }
            }
            if (!kept)
            {
                return 0; // a drag that carries nothing is the caller's bare gesture, not a session
            }
            allocator_t *owner = allocator();
            size_t size = _drag_layout(flavors, count, kept, nullptr, external);
            uint8_t *block = (uint8_t *)allocate(owner, size, DEFAULT_ALIGNMENT);
            if (!block)
            {
                set_error("application: the drag's payload (%zu bytes) could not be allocated", size);
                return 0;
            }
            _drag_layout(flavors, count, kept, block, external);
            uint32_t allowed = operations & (DROP_COPY | DROP_MOVE | DROP_LINK);
            state.drag.serial = ++state.drag_serial; // never 0, and never one handed out before
            state.drag.block = block;
            state.drag.block_size = size;
            state.drag.allocator = owner;
            state.drag.flavors = (clipboard_flavor_t *)block;
            state.drag.count = kept;
            state.drag.operations = allowed ? allowed : DROP_COPY;
            state.drag.carried = carried;
            state.drag.external = external;
            return state.drag.serial;
        }

        uint64_t _drag_begin(const clipboard_flavor_t *flavors, uint32_t count, uint32_t operations, bool carried)
        {
            if (state.drop.in_flight)
            {
                return 0; // one hand: a drag from another application is over a window of the process, and it is the drag
            }
            return _drag_begin_as(flavors, count, operations, carried, false);
        }

        uint64_t _drag_begin_external(const clipboard_flavor_t *flavors, uint32_t count, uint64_t drop)
        {
            if (!drop || drop != state.drop.id)
            {
                return 0; // an OS drag application no longer knows - or never did
            }
            return _drag_begin_as(flavors, count, DROP_COPY | DROP_LINK, false, true);
        }

        // Is `session` the one in flight? A stale serial - a session that ended, whoever ended it -
        // is answered as nothing, never as whatever has begun since.
        static bool _drag_current(uint64_t session)
        {
            return session != 0 && session == state.drag.serial;
        }

        void _drag_end(uint64_t session, uint32_t operation, _drag_remains_t *remains)
        {
            // A drop is **one** operation: the negotiation picked it out of what both sides allow.
            // Nothing here keeps it past the end - it goes with the remains to whoever took them,
            // and an outcome that has to reach someone else (an external drop's source, the window
            // a drag left) is recorded where that end is reported.
            PYCO_ASSERT(operation == 0 || operation == DROP_COPY || operation == DROP_MOVE || operation == DROP_LINK);
            PYCO_ASSERT(!remains || !remains->block); // a receiver still holding a block would lose it
            if (!_drag_current(session))
            {
                return;
            }
            if (remains)
            {
                // Handed over, not freed and not copied: the block stays where it is, so every
                // pointer the caller took out of `_drag_flavors` while the session was in flight
                // still reads right, and is the receiver's to give back.
                *remains = {session, state.drag.block, state.drag.block_size, state.drag.allocator, state.drag.flavors, state.drag.count, state.drag.operations, operation};
                state.drag = {};
                state.drag_windows.length = 0;
                return;
            }
            _drag_shutdown();
        }

        void _drag_remains_free(_drag_remains_t *remains)
        {
            if (remains->block)
            {
                free(remains->allocator, remains->block, remains->block_size);
            }
            *remains = {};
        }

        uint64_t _drag_session() { return state.drag.serial; }

        uint32_t _drag_operations(uint64_t session) { return _drag_current(session) ? state.drag.operations : 0; }

        bool _drag_carried(uint64_t session) { return _drag_current(session) && state.drag.carried; }

        bool _drag_external(uint64_t session) { return _drag_current(session) && state.drag.external; }

        uint32_t _drag_flavors(uint64_t session, const clipboard_flavor_t **out)
        {
            bool current = _drag_current(session);
            if (out)
            {
                *out = current ? state.drag.flavors : nullptr;
            }
            return current ? state.drag.count : 0;
        }

        void _drag_cancel(uint64_t session, _drag_remains_t *remains)
        {
            _drag_end(session, 0, remains);
        }

        void _drag_shutdown()
        {
            if (state.drag.block)
            {
                free(state.drag.allocator, state.drag.block, state.drag.block_size);
            }
            state.drag = {};
            state.drag_windows.length = 0;
        }

        // ---- a drag that crosses windows --------------------------------------

        void _drag_cross(uint64_t session, window_t holder, mouse_button_t button, const window_t *windows, uint32_t count, float32_t x, float32_t y)
        {
            if (!_drag_current(session) || !state.initialized || count < 1)
            {
                return;
            }
            if (!state.drag_windows.allocator)
            {
                list_init(&state.drag_windows, state.allocator, 4);
            }
            state.drag_windows.length = 0;
            for (uint32_t index = 0; index < count; index++)
            {
                if (_window_slot(windows[index]))
                {
                    list_push(&state.drag_windows, windows[index]);
                }
            }
            // a carried drag crosses nothing - the pointer's events go to the window it is over,
            // which follows it by its own - and a group of one has nothing to cross into
            state.drag.crosses = !state.drag.carried && state.drag_windows.length > 1;
            state.drag.holder = holder;
            state.drag.holder_button = button;
            state.drag.place_window = holder; // the press was in it, and nothing has moved it since
            state.drag.place_x = 0.0f;
            state.drag.place_y = 0.0f;
            state.drag.released = false;
            window_slot_t *slot = _window_slot(holder);
            state.drag.located = slot != nullptr;
            state.drag.desktop_x = slot ? (float32_t)slot->origin_x + x : 0.0f;
            state.drag.desktop_y = slot ? (float32_t)slot->origin_y + y : 0.0f;
        }

        static bool _drag_crosses_into(window_t window)
        {
            for (uint32_t index = 0; index < state.drag_windows.length; index++)
            {
                if (handle_equals(state.drag_windows.data[index].handle, window.handle))
                {
                    return true;
                }
            }
            return false;
        }

        static void _drag_record(_drag_place_kind_t kind, window_t window, uint32_t event_index, float32_t x, float32_t y, bool inside, bool other)
        {
            if (!state.drag_records.allocator)
            {
                list_init(&state.drag_records, state.allocator, 8);
            }
            list_push(&state.drag_records, _drag_place_record_t{kind, state.drag.serial, window, event_index, x, y, inside, other});
        }

        // **Where a held drag that crosses windows is**, as each event of the holding window's
        // pointer is translated - a motion, or a button of it - before the event of that index:
        // the desktop point of the event, through the holding window's origin as it stood when
        // the event was queued, and the window of the set it is over by the platform's answer. A
        // window of the process outside the set, in front of one in it, is over nothing of the
        // drag's. Told as records, to each window the place is in, every event (its pointer is
        // the place: no event of its own arrives while the holding window has the pointer); to a
        // window it leaves, once; and to the holding window whenever whether it is in it, or in
        // another window of the set, changes - it has its own events for where. And **the
        // holding button coming up with the drag in another window** is that window's to decide:
        // a release record to it, and the session says so (`released`) - and from then on nothing
        // more is written, no button holding it: the pointer's events are the window's it is over.
        //
        // **And where every drag that was handed its windows is**: its desktop
        // point and the window of its set under it, below the window the drag moves - a held one's
        // by the holding window's events, a carried one's by each window's own - for every such
        // drag and not for a crossing one alone; records are written for a crossing one only.
        void _drag_note_pointer(const event_t &event, uint32_t event_index)
        {
            drag_session_t *drag = &state.drag;
            if (!drag->serial || !drag->located || drag->external || drag->released)
            {
                return;
            }
            if (!drag->carried && !handle_equals(event.window.handle, drag->holder.handle))
            {
                return; // a held drag's pointer is the holding window's: the others' events are their own
            }
            window_slot_t *from = _window_slot(event.window);
            if (!from)
            {
                return;
            }
            float32_t desktop_x = (float32_t)from->origin_x + event.x;
            float32_t desktop_y = (float32_t)from->origin_y + event.y;
            window_t over = _window_at(desktop_x, desktop_y, drag->moved);
            if (!_drag_crosses_into(over))
            {
                over = {};
            }
            window_slot_t *slot = _window_slot(over);
            float32_t x = slot ? desktop_x - (float32_t)slot->origin_x : 0.0f;
            float32_t y = slot ? desktop_y - (float32_t)slot->origin_y : 0.0f;
            drag->desktop_x = desktop_x;
            drag->desktop_y = desktop_y;
            if (!drag->crosses)
            {
                drag->place_window = over;
                drag->place_x = x;
                drag->place_y = y;
                return; // nothing to cross into: where it is is known, and nothing is written for it
            }
            window_t was = drag->place_window;
            bool in_holder = handle_equals(over.handle, drag->holder.handle);
            bool in_other = slot && !in_holder;
            bool was_in_holder = handle_equals(was.handle, drag->holder.handle);
            bool was_in_other = handle_is_valid(was.handle) && !was_in_holder; // a window gone since is still where the holder was last told it was
            bool was_crossed = _drag_crosses_into(was);                        // destroyed, or its member gone: told nothing more
            if (in_holder != was_in_holder || in_other != was_in_other)
            {
                _drag_record(_drag_place_kind_t::place, drag->holder, event_index, in_holder ? x : 0.0f, in_holder ? y : 0.0f, in_holder, in_other);
            }
            if (was_in_other && was_crossed && !handle_equals(was.handle, over.handle))
            {
                _drag_record(_drag_place_kind_t::place, was, event_index, 0.0f, 0.0f, false, false);
            }
            if (in_other)
            {
                _drag_record(_drag_place_kind_t::place, over, event_index, x, y, true, false);
            }
            drag->place_window = over;
            drag->place_x = x;
            drag->place_y = y;
            if (event.type == event_type_t::mouse_up && event.button == drag->holder_button && in_other)
            {
                _drag_record(_drag_place_kind_t::release, over, event_index, x, y, true, false);
                drag->released = true;
            }
        }

        bool _drag_where(uint64_t session, window_t *window, float32_t *x, float32_t *y)
        {
            *window = {};
            *x = 0.0f;
            *y = 0.0f;
            if (!_drag_current(session))
            {
                return false;
            }
            if (state.drag.external)
            {
                // where the OS last said: the window it named and its point there, through that window's origin
                window_slot_t *slot = state.drop.in_flight && state.drop.placed ? _window_slot(state.drop.window) : nullptr;
                if (!slot)
                {
                    return false;
                }
                *window = state.drop.window;
                *x = (float32_t)slot->origin_x + state.drop.x;
                *y = (float32_t)slot->origin_y + state.drop.y;
                return true;
            }
            if (!state.drag.located)
            {
                return false;
            }
            *window = state.drag.place_window;
            *x = state.drag.desktop_x;
            *y = state.drag.desktop_y;
            return true;
        }

        void _drag_set_window(uint64_t session, window_t window, bool picture)
        {
            if (_drag_current(session))
            {
                state.drag.moved = _window_slot(window) ? window : window_t{};
                state.drag.picture = picture && _window_slot(window) != nullptr;
            }
        }

        window_t _drag_window(uint64_t session, bool *picture)
        {
            bool current = _drag_current(session);
            if (picture)
            {
                *picture = current && state.drag.picture;
            }
            return current ? state.drag.moved : window_t{};
        }

        const _drag_place_record_t *_drag_place_records(uint32_t *count)
        {
            *count = state.drag_records.length;
            return state.drag_records.data;
        }

        // A window out of the set while a drag may cross into it (src/internal.h): the place is
        // over nothing there from the holding window's next event - which tells the holder so, the
        // place having been in that window as it was last told.
        void _drag_window_gone(window_t window)
        {
            for (uint32_t index = 0; index < state.drag_windows.length; index++)
            {
                if (handle_equals(state.drag_windows.data[index].handle, window.handle))
                {
                    list_remove_ordered(&state.drag_windows, index);
                    break;
                }
            }
        }

        // ---- a drag from another application -------------------------------------------------

        // **The room for the next piece**. Refused, the content is marked so and said once: a drop of three
        // files with one left out, or a text with a line missing, is a different drop, so none of it is handed on and
        // the pieces after are not gathered - the drop is lost, as a refused drop is anywhere.
        // **Its length in 64 bits**: a piece is another program's bytes, a size_t, and the list holds at
        // most UINT32_MAX - a length past that is refused by the same rule, said, never cut to 32 bits and copied whole.
        static bool _content_room(drop_content_t *content, uint64_t length)
        {
            if (content->refused)
            {
                return false;
            }
            if (length > UINT32_MAX)
            {
                set_error("application: a drop of %llu bytes was refused: past the %u a drop holds, the drop is lost", (unsigned long long)length, UINT32_MAX);
                content->refused = true;
                return false;
            }
            if (!content->bytes.allocator)
            {
                list_init(&content->bytes, allocator());
            }
            if (!list_resize(&content->bytes, (uint32_t)length))
            {
                set_error("application: the room for %llu bytes of a drop was refused: the drop is lost", (unsigned long long)length);
                content->refused = true;
                return false;
            }
            return true;
        }

        void _drop_content_clear(drop_content_t *content)
        {
            content->bytes.length = 0; // the block is kept: a drag that comes back gathers into it again
            content->size = 0;
            content->count = 0;
            content->files = false;
            content->refused = false;
        }

        static void _content_free(drop_content_t *content)
        {
            if (content->bytes.allocator)
            {
                list_free(&content->bytes);
            }
            *content = {};
        }

        void _drop_content_file(drop_content_t *content, const char *path)
        {
            if (!path || !path[0])
            {
                return;
            }
            if (!content->files)
            {
                _drop_content_clear(content); // a content is files or it is text: files, from the first one
                content->files = true;
            }
            // the sum in 64 bits: `content->size` is at most what the list holds, so a path's length cannot wrap it
            size_t length = strlen(path) + 1;
            size_t at = content->size;
            if (!_content_room(content, (uint64_t)at + (uint64_t)length))
            {
                return;
            }
            memcpy(content->bytes.data + at, path, length);
            content->size += length;
            content->count++;
        }

        void _drop_content_text(drop_content_t *content, const char *text, size_t size)
        {
            if (content->files)
            {
                _drop_content_clear(content);
            }
            // a second piece after a line feed, written over the NUL that ended the first
            // the sum in 64 bits: `at` is at most what the list holds, and a `size` past it is refused
            // before it is added - so neither the sum nor the `+ 1` can wrap
            size_t at = content->size;
            uint32_t joint = content->count ? 1u : 0u;
            uint64_t length = size > UINT32_MAX ? (uint64_t)UINT32_MAX + 1 : (uint64_t)at + joint + (uint64_t)size + 1;
            if (!_content_room(content, length))
            {
                return;
            }
            if (joint)
            {
                content->bytes.data[at] = '\n';
            }
            if (size)
            {
                memcpy(content->bytes.data + at + joint, text, size);
            }
            content->bytes.data[at + joint + size] = 0;
            content->size = at + joint + size;
            content->count = 1;
        }

        // Where a text's next non-empty line is, from `*cursor` on: SDL cuts a dropped string at
        // every carriage return and line feed and sends what is between them, so a blank line is
        // nothing. False at the end.
        static bool _next_line(const char *text, size_t size, size_t *cursor, string_t *line)
        {
            size_t at = *cursor;
            while (at < size && (text[at] == '\r' || text[at] == '\n'))
            {
                at++;
            }
            size_t start = at;
            while (at < size && text[at] != '\r' && text[at] != '\n')
            {
                at++;
            }
            *cursor = at;
            *line = {text + start, (uint32_t)(at - start)};
            return at > start;
        }

        // **The same**, of what was read ahead and what was dropped: files as one list in order;
        // text where the string's non-empty lines are the lines that were dropped. The drop is
        // lines joined by a line feed and the read is the pasteboard's own string, blank lines
        // and all, so they are compared line by line and not as bytes.
        static bool _content_same(const drop_content_t &ahead, const drop_content_t &late)
        {
            if (!ahead.size || !late.size || ahead.files != late.files)
            {
                return false;
            }
            if (ahead.files)
            {
                return ahead.count == late.count && ahead.size == late.size && memcmp(ahead.bytes.data, late.bytes.data, ahead.size) == 0;
            }
            size_t first = 0, second = 0;
            string_t read = {}, dropped = {};
            for (;;)
            {
                bool more_read = _next_line(ahead.bytes.data, ahead.size, &first, &read);
                bool more_dropped = _next_line(late.bytes.data, late.size, &second, &dropped);
                if (!more_read || !more_dropped)
                {
                    return more_read == more_dropped;
                }
                if (read.length != dropped.length || memcmp(read.data, dropped.data, read.length) != 0)
                {
                    return false;
                }
            }
        }

        // The read and the drop differ: said once a process, with the two counts and the first
        // thing that differs. The drop is right either way - it is SDL's - so this is for whoever
        // updates SDL: the reader mirrors what SDL's own code takes off the pasteboard at a drop
        // (Cocoa's performDragOperation), and after an update this is the only sign that it no
        // longer does.
        static void _warn_mismatch(const drop_content_t &ahead, const drop_content_t &late)
        {
            uint32_t read = 0, dropped = 0, differs = 0;
            string_t first = {}, second = {};
            bool found = false;
            if (ahead.files != late.files)
            {
                log_warn("application: what was read of a drag ahead of its drop is not what was dropped - %s were read and %s dropped. The drop is taken as SDL sent it; the reader mirrors SDL's own at a drop, so after an SDL update this says the mirror broke (said once)",
                         ahead.files ? "files" : "text", late.files ? "files" : "text");
                return;
            }
            const char *read_cursor = ahead.bytes.data, *dropped_cursor = late.bytes.data;
            size_t read_at = 0, dropped_at = 0;
            for (;;)
            {
                string_t one = {}, other = {};
                bool more_read = false, more_dropped = false;
                if (ahead.files)
                {
                    more_read = read < ahead.count;
                    more_dropped = dropped < late.count;
                    one = more_read ? string_t{read_cursor, (uint32_t)strlen(read_cursor)} : string_t{};
                    other = more_dropped ? string_t{dropped_cursor, (uint32_t)strlen(dropped_cursor)} : string_t{};
                    read_cursor += more_read ? one.length + 1 : 0;
                    dropped_cursor += more_dropped ? other.length + 1 : 0;
                }
                else
                {
                    more_read = _next_line(ahead.bytes.data, ahead.size, &read_at, &one);
                    more_dropped = _next_line(late.bytes.data, late.size, &dropped_at, &other);
                }
                if (!more_read && !more_dropped)
                {
                    break;
                }
                if (!found && (more_read != more_dropped || one.length != other.length || memcmp(one.data, other.data, one.length) != 0))
                {
                    found = true;
                    differs = more_read ? read : dropped;
                    first = more_read ? one : string_t{};
                    second = more_dropped ? other : string_t{};
                }
                read += more_read ? 1 : 0;
                dropped += more_dropped ? 1 : 0;
            }
            const char *what = ahead.files ? "file(s)" : "line(s)";
            log_warn("application: what was read of a drag ahead of its drop is not what was dropped - %u %s read and %u dropped, the first that differs being number %u: \"%.*s\" read, \"%.*s\" dropped. The drop is taken as SDL sent it; the reader mirrors SDL's own at a drop, so after an SDL update this says the mirror broke (said once)",
                     read, what, dropped, differs + 1, (int)first.length, first.data ? first.data : "", (int)second.length, second.data ? second.data : "");
        }

        static void _record(_drop_kind_t kind)
        {
            drop_state_t *drop = &state.drop;
            if (!drop->records.allocator)
            {
                list_init(&drop->records, allocator());
            }
            _drop_record_t record = {};
            record.kind = kind;
            record.drop = drop->id;
            record.window = drop->window;
            record.event_index = state.events.length;
            record.told = state.events_told;
            record.x = drop->x;
            record.y = drop->y;
            record.placed = drop->placed;
            record.dropped = kind == _drop_kind_t::complete && drop->dropped;
            // Two positions with nothing told between them but the first one's own event are one:
            // a drag has no travel to add up, only a place, and a stalled frame's thousand
            // positions are the last of them.
            _drop_record_t *last = drop->records.length ? &drop->records.data[drop->records.length - 1] : nullptr;
            if (kind == _drop_kind_t::position && last && last->kind == _drop_kind_t::position && last->drop == record.drop && state.events_told <= last->told + 1)
            {
                *last = record;
                return;
            }
            list_push(&drop->records, record);
        }

        void _drop_begin_kept(window_t window, bool gathers, bool ahead_applies)
        {
            drop_state_t *drop = &state.drop;
            if (drop->in_flight)
            {
                _drop_end(); // the OS has moved on: the one before it is gone
            }
            drop->id = ++state.drag_serial; // out of the sessions' own counter: an OS drag and a session never share a number
            drop->in_flight = true;
            drop->window = window;
            drop->placed = false;
            drop->x = 0.0f;
            drop->y = 0.0f;
            drop->gathers = gathers;
            drop->sent = false;
            drop->dropped = false;
            drop->agrees = false;
            drop->ahead_applies = ahead_applies && drop->ahead.size != 0 && !drop->ahead.refused; // a content lost is no content
            _drop_content_clear(&drop->late);
            _record(_drop_kind_t::begin);
        }

        uint64_t _drop_begin(window_t window, const _drop_content_t *ahead, bool gathers)
        {
            drop_state_t *drop = &state.drop;
            if (drop->in_flight)
            {
                _drop_end();
            }
            bool read = ahead && (ahead->path_count || ahead->text_size);
            if (read)
            {
                _drop_content_clear(&drop->ahead);
                for (uint32_t index = 0; index < ahead->path_count; index++) // files where there are files: a path is not text
                {
                    _drop_content_file(&drop->ahead, ahead->paths[index]);
                }
                if (!ahead->path_count)
                {
                    _drop_content_text(&drop->ahead, ahead->text, ahead->text_size);
                }
                drop->board.known = false; // (a case's: read at no count of the board's)
            }
            _drop_begin_kept(window, gathers, read);
            return drop->id;
        }

        void _drop_move(float32_t x, float32_t y)
        {
            drop_state_t *drop = &state.drop;
            if (!drop->in_flight)
            {
                return;
            }
            drop->placed = true;
            drop->x = x;
            drop->y = y;
            _record(_drop_kind_t::position);
        }

        void _drop_file(const char *path)
        {
            drop_state_t *drop = &state.drop;
            if (!drop->in_flight || !path || !path[0])
            {
                return;
            }
            drop->sent = true;
            if (drop->gathers)
            {
                _drop_content_file(&drop->late, path);
            }
        }

        void _drop_text(const char *line)
        {
            drop_state_t *drop = &state.drop;
            if (!drop->in_flight || !line || !line[0])
            {
                return;
            }
            // Gathered whether or not anything takes drops on the window: the lines joined are
            // what `text_dropped` says, once a drop, and that event is told for every window.
            drop->sent = true;
            _drop_content_text(&drop->late, line, strlen(line));
        }

        void _drop_end()
        {
            drop_state_t *drop = &state.drop;
            if (!drop->in_flight)
            {
                return;
            }
            drop->in_flight = false;
            drop->dropped = drop->sent;
            if (drop->dropped && drop->board.counted)
            {
                // The drag that wrote the board at this count was dropped here and is over: what
                // the board still holds at that count is nothing's to read again.
                drop->board.spent = drop->board.count;
                drop->board.has_spent = true;
            }
            drop->agrees = drop->dropped && drop->ahead_applies && !drop->late.refused && _content_same(drop->ahead, drop->late);
            if (drop->dropped && drop->gathers && drop->ahead_applies && !drop->agrees && drop->late.size && !drop->late.refused && !drop->mismatch_warned)
            {
                drop->mismatch_warned = true;
                _warn_mismatch(drop->ahead, drop->late);
            }
            if (drop->agrees && !drop->late.files)
            {
                // the pasteboard's own string, blank lines and all, where its lines are the lines
                // SDL sent: what a field is handed is what was dragged
                _drop_content_clear(&drop->late);
                _drop_content_text(&drop->late, drop->ahead.bytes.data, drop->ahead.size);
            }
            _record(_drop_kind_t::complete);
        }

        const _drop_record_t *_drop_records(uint32_t *count)
        {
            *count = state.drop.records.length;
            return state.drop.records.data;
        }

        void _drop_records_clear() { state.drop.records.length = 0; }

        uint64_t _drop_over() { return state.drop.in_flight ? state.drop.id : 0; }

        static const drop_content_t *_drop_content(uint64_t id, bool dropped)
        {
            const drop_state_t *drop = &state.drop;
            if (!id || id != drop->id)
            {
                return nullptr;
            }
            if (dropped)
            {
                return drop->dropped && drop->gathers && drop->late.size && !drop->late.refused ? &drop->late : nullptr;
            }
            return drop->ahead_applies && drop->ahead.size && !drop->ahead.refused ? &drop->ahead : nullptr;
        }

        bool _drop_agrees(uint64_t id) { return id != 0 && id == state.drop.id && state.drop.agrees; }

        uint32_t _drop_count(uint64_t id, bool dropped)
        {
            const drop_content_t *content = _drop_content(id, dropped);
            return content ? (content->files ? content->count : 1u) : 0u;
        }

        uint64_t _drop_session(uint64_t id, bool dropped)
        {
            const drop_content_t *content = _drop_content(id, dropped);
            if (!content || state.drag.serial)
            {
                return 0;
            }
            clipboard_flavor_t flavor = {FORMAT_TEXT, content->bytes.data, content->size};
            if (content->files)
            {
                // the paths as the list every source of files offers: `text/uri-list`
                const char **paths = allocate_array<const char *>(allocator_temporary(), content->count);
                if (!paths)
                {
                    // the count is the files another program dropped: no session, said
                    set_error("a drop's session: the room for its %u path(s) was refused", content->count);
                    return 0;
                }
                const char *cursor = content->bytes.data;
                for (uint32_t index = 0; index < content->count; index++)
                {
                    paths[index] = cursor;
                    cursor += strlen(cursor) + 1;
                }
                void *list = nullptr;
                size_t size = 0;
                if (!filesystem::uri_list_from_paths(allocator_temporary(), paths, content->count, &list, &size))
                {
                    return 0; // a path that is no absolute one: said by set_error, and no session
                }
                flavor = {FORMAT_FILES, list, size};
            }
            return _drag_begin_external(&flavor, 1, id);
        }

        static void _drop_give_back()
        {
            drop_state_t *drop = &state.drop;
            _content_free(&drop->ahead);
            _content_free(&drop->late);
            drop->ahead_applies = false;
            drop->agrees = false;
            drop->gathers = false;
            drop->board.known = false;
        }

        void _drop_taker(window_t window, bool takes)
        {
            window_slot_t *slot = _window_slot(window);
            if (!slot)
            {
                return;
            }
            if (takes)
            {
                slot->drop_takers++;
                return;
            }
            if (slot->drop_takers && --slot->drop_takers == 0 && handle_equals(state.drop.window.handle, window.handle))
            {
                _drop_give_back(); // nobody is left to begin a session from it
            }
        }

        void _drop_forget(window_t window)
        {
            if (!handle_is_valid(window.handle) || !handle_equals(state.drop.window.handle, window.handle))
            {
                return;
            }
            _drop_end(); // over, as gone: nothing for a window that is no more
            _drop_give_back();
            state.drop.window = {};
        }

        void _drop_shutdown()
        {
            _content_free(&state.drop.ahead);
            _content_free(&state.drop.late);
            if (state.drop.records.allocator)
            {
                list_free(&state.drop.records);
            }
            bool warned = state.drop.mismatch_warned; // once a process, like the serials: neither shutdown nor init makes it be said again
            state.drop = {};
            state.drop.mismatch_warned = warned;
        }

        drop_read_t _drop_board_decide(const drop_board_t &board, int64_t count)
        {
            if (board.started && count == board.start)
            {
                return drop_read_t::nothing; // no drag has written the board since the process began: what is on it is some earlier drag's
            }
            if (board.has_spent && count == board.spent)
            {
                return drop_read_t::nothing; // the drag at this count was dropped here: it is over, and the board is what it left
            }
            return board.known && count == board.read ? drop_read_t::reuse : drop_read_t::read; // the drag that left and came back is read once
        }

        bool _drop_fallback(drop_mouse_t kind, uint32_t buttons) { return kind == drop_mouse_t::press || buttons == 0; }
    } // namespace application
} // namespace pyco
