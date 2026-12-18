// pyco_base/src/ui/components/lists.cpp - what the list-shaped components share among themselves:
// the sorted id set, the label matcher, the selection rules and the visible
// window. None of that touches a context or a builder, which is what lets tests/core exercise it
// headlessly - and none of it belongs to one component, which is what it is doing in a file of
// its own rather than in the first component that happened to need it. It also
// holds what a drag from a list is, the rows a list declared, and a rename in place: the halves
// two lists would otherwise each write out, and then write differently.
//
// A caller's selection is public API - it is their struct - and these are the rules that operate
// on it, so they take no builder and are as usable outside a frame as inside one.

#include "pyco_base.h"
#include "internal.h"

#include <stdio.h>
#include <stdlib.h> // qsort
#include <string.h>

namespace pyco
{
    namespace ui
    {
        char _lower_ascii(char character)
        {
            return character >= 'A' && character <= 'Z' ? (char)(character - 'A' + 'a') : character;
        }

        bool _id_listed(const uint64_t *ids, uint32_t count, uint64_t id)
        {
            uint32_t low = 0;
            uint32_t high = count;
            while (low < high)
            {
                uint32_t middle = low + (high - low) / 2;
                if (ids[middle] < id)
                {
                    low = middle + 1;
                }
                else
                {
                    high = middle;
                }
            }
            return low < count && ids[low] == id;
        }

        static int _compare_ids(const void *first, const void *second)
        {
            uint64_t left = *(const uint64_t *)first;
            uint64_t right = *(const uint64_t *)second;
            return left < right ? -1 : (left > right ? 1 : 0);
        }

        // ---- a drag from a list ----------------------------------------------------------------

        struct _list_drag_item_t
        {
            const _list_drag_t *drag; // the frame's, never the caller's
            uint64_t id;
        };

        _list_drag_t *_list_drag_begin(allocator_t *frame, uint64_t list, drag_ids_provide_t provide, void *user_data)
        {
            _list_drag_t *drag = allocate_struct<_list_drag_t>(frame);
            *drag = {};
            drag->list = list;
            drag->provide = provide;
            drag->user_data = user_data;
            return drag;
        }

        const char *const *_list_drag_formats(allocator_t *frame, const char *const *formats, uint32_t count)
        {
            const char **announced = allocate_array<const char *>(frame, count + 1);
            announced[0] = LIST_ITEM_FORMAT.text;
            for (uint32_t index = 0; index < count; index++)
            {
                announced[index + 1] = formats[index];
            }
            return announced;
        }

        void *_list_drag_item(allocator_t *frame, const _list_drag_t *drag, uint64_t id)
        {
            _list_drag_item_t *item = allocate_struct<_list_drag_item_t>(frame);
            *item = {drag, id};
            return item;
        }

        uint64_t *_list_drag_selection(allocator_t *frame, _list_drag_t *drag, const uint64_t *selection, uint32_t selection_count, uint32_t count)
        {
            if (selection_count < 2 || !count)
            {
                return nullptr; // the pressed one is all a drag can carry: nothing to copy
            }
            uint64_t *chosen = allocate_array<uint64_t>(frame, selection_count);
            memcpy(chosen, selection, (size_t)selection_count * sizeof(uint64_t));
            uint64_t *ids = allocate_array<uint64_t>(frame, count);
            drag->selection = chosen;
            drag->selection_count = selection_count;
            drag->ids = ids;
            drag->count = count;
            return ids;
        }

        void _list_drag_borrow(allocator_t *frame, _list_drag_t *drag, const uint64_t *selection, uint32_t selection_count, const uint64_t *ids, uint32_t count)
        {
            if (selection_count < 2 || !count)
            {
                return; // the pressed one is all a drag can carry
            }
            uint64_t *chosen = allocate_array<uint64_t>(frame, selection_count);
            memcpy(chosen, selection, (size_t)selection_count * sizeof(uint64_t));
            drag->selection = chosen;
            drag->selection_count = selection_count;
            drag->ids = ids;
            drag->count = count;
        }

        uint32_t _list_dragged_ids(const _list_drag_t &drag, uint64_t pressed, uint64_t *out)
        {
            uint32_t carried = 0;
            if (drag.ids && _id_listed(drag.selection, drag.selection_count, pressed))
            {
                for (uint32_t index = 0; index < drag.count && carried < drag.selection_count; index++)
                {
                    if (_id_listed(drag.selection, drag.selection_count, drag.ids[index]))
                    {
                        out[carried++] = drag.ids[index];
                    }
                }
            }
            if (!carried)
            {
                out[carried++] = pressed; // not in the selection, or the only one selected
            }
            return carried;
        }

        bool _list_drag_select(const _list_drag_t *before, uint64_t pressed, list_t<uint64_t> *selection)
        {
            uint32_t capacity = before && before->selection_count ? before->selection_count : 1;
            uint64_t *carried = allocate_array<uint64_t>(allocator_temporary(), capacity);
            if (!carried)
            {
                set_error("ui: the room for the %u items a drag carries was refused: the selection is as it was", capacity);
                return false;
            }
            uint32_t count = 1;
            carried[0] = pressed;
            if (before)
            {
                count = _list_dragged_ids(*before, pressed, carried);
            }
            // as a set: the selection is kept sorted, and what is carried is in display order
            qsort(carried, count, sizeof(uint64_t), _compare_ids);
            if (count == selection->length && memcmp(carried, selection->data, sizeof(uint64_t) * (size_t)count) == 0)
            {
                return false;
            }
            return _id_set_assign(selection, carried, count); // refused, the selection as it was and nothing changed
        }

        // Asked with the item a drag began on, and asks the app with **what that drag carries**.
        // That is the rule the declaration applies when it sees the drag begin (an unselected item
        // is selected alone), said here first because the core asks before that declaration runs.
        bool _list_drag_provide(void *user_data, const char *mime_type, allocator_t *allocator, void **data, size_t *size)
        {
            const _list_drag_item_t *item = (const _list_drag_item_t *)user_data;
            const _list_drag_t *drag = item->drag;
            uint64_t *carried = allocate_array<uint64_t>(allocator_temporary(), drag->selection_count ? drag->selection_count : 1);
            uint32_t count = _list_dragged_ids(*drag, item->id, carried);
            if (strcmp(mime_type, LIST_ITEM_FORMAT.text) == 0)
            {
                // The lists' own: the list, the item the drag began on, and the very ids the
                // app's provider is handed below - sorted by id, for the search a declared row
                // makes of them.
                qsort(carried, count, sizeof(uint64_t), _compare_ids);
                _list_item_payload_t named = {drag->list, item->id};
                *size = sizeof(named) + sizeof(uint64_t) * (size_t)count;
                uint8_t *bytes = (uint8_t *)allocate(allocator, *size, alignof(uint64_t));
                memcpy(bytes, &named, sizeof(named));
                memcpy(bytes + sizeof(named), carried, sizeof(uint64_t) * (size_t)count);
                *data = bytes;
                return true;
            }
            return drag->provide && drag->provide(drag->user_data, carried, count, mime_type, allocator, data, size);
        }

        _list_rows_t *_list_rows_begin(allocator_t *frame, uint32_t capacity)
        {
            _list_rows_t *rows = allocate_struct<_list_rows_t>(frame);
            *rows = {};
            rows->rows = capacity ? allocate_array<_list_declared_t>(frame, capacity) : nullptr;
            rows->capacity = capacity;
            return rows;
        }

        void _list_rows_add(_list_rows_t *rows, uint64_t id, uint64_t element)
        {
            if (rows && rows->count < rows->capacity)
            {
                rows->rows[rows->count++] = {id, element};
            }
        }

        uint64_t _list_dropped_row(builder_t builder, const _list_rows_t *before)
        {
            // A drop is told in the frame its drag ends in, taken - and in no other. So that is
            // the only frame anything is asked in: a list at rest pays for a pointer.
            const drag_payload_t *payload = drag_payload(builder);
            if (!before || !payload || !payload->ended || payload->operation == 0)
            {
                return 0;
            }
            for (uint32_t index = 0; index < before->count; index++)
            {
                if (interaction(builder, before->rows[index].element).dropped)
                {
                    return before->rows[index].id;
                }
            }
            return 0;
        }

        // ---- a rename in place ------------------------------------------------------------------

        struct _list_rename_seed_t // what the field was given: the store's, under the field's id, while the field is declared
        {
            char text[LIST_RENAME_CAPACITY];
        };

        static state_kind_t _list_rename_kind(context_t owner)
        {
            return register_state(owner, "ui.list.rename", sizeof(_list_rename_seed_t), alignof(_list_rename_seed_t), state_lifetime_t::while_declared);
        }

        bool _list_rename_escaped(const item_t &list)
        {
            for (uint32_t index = 0; index < list.key_count; index++)
            {
                if (list.keys[index].key == application::key_t::escape)
                {
                    return true;
                }
            }
            return false;
        }

        _list_rename_t _list_rename_field(builder_t builder, char *text, uint32_t capacity, bool *begins, source_t source)
        {
            PYCO_ASSERT(capacity <= LIST_RENAME_CAPACITY);
            // **The seed is taken on the frame the rename begins** - said by the list's flag,
            // never by an entry being absent - so a rename begun again while its field is up is
            // given its new name to be compared with. It goes through the store's ordinary
            // door: a copy, applied at the frame's `end`, after the solve - which is what makes
            // it sound for a field that is declared inside one, the tile view's - so the frames
            // after read it, and the frame it begins in compares with its own copy.
            uint64_t field = id(builder, "##rename");
            state_kind_t kind = _list_rename_kind(context(builder));
            bool beginning = *begins;
            _list_rename_seed_t given = {};
            const _list_rename_seed_t *seed = nullptr;
            if (beginning)
            {
                snprintf(given.text, sizeof(given.text), "%s", text);
                _list_rename_seed_t *kept = (_list_rename_seed_t *)write_state(builder, field, kind);
                if (kept)
                {
                    *kept = given;
                }
                seed = &given;
            }
            else
            {
                seed = (const _list_rename_seed_t *)state(builder, field, kind);
            }
            field_event_t typed = text_field(builder, "##rename", text, capacity, {.width = 0.0f, .select_all_on_focus = true, .auto_focus = beginning, .source = source}, source);
            *begins = false;

            // Enter, and the keyboard leaving after an edit, both commit - as a rename does in a
            // file browser; Escape puts back what was there; the keyboard leaving an untouched
            // field ends it with nothing to say. Whether a commit is a *rename* is the seed's to
            // answer. (A rename nobody began through its list's own door has no seed, and every
            // commit of it is told.)
            _list_rename_t said = {};
            if (typed.committed || typed.cancelled || typed.deactivated)
            {
                said.ended = true;
                said.renamed = typed.committed && (!seed || strcmp(seed->text, text) != 0);
                said.keyboard = !typed.deactivated;
            }
            return said;
        }

        uint64_t _list_drag_from(const void *bytes, size_t size, uint64_t list)
        {
            if (!bytes || size < sizeof(_list_item_payload_t) || (size - sizeof(_list_item_payload_t)) % sizeof(uint64_t) != 0)
            {
                return 0;
            }
            _list_item_payload_t carried = {};
            memcpy(&carried, bytes, sizeof(carried));
            return carried.list == list ? carried.item : 0;
        }

        bool _list_drag_carries(const void *bytes, size_t size, uint64_t list, uint64_t id)
        {
            uint64_t began_on = _list_drag_from(bytes, size, list);
            if (!began_on)
            {
                return false;
            }
            if (began_on == id)
            {
                return true;
            }
            // The ids after the header, sorted: read one at a time through memcpy, the drag's
            // block promising a flavour's bytes no alignment.
            const uint8_t *ids = (const uint8_t *)bytes + sizeof(_list_item_payload_t);
            size_t low = 0;
            size_t high = (size - sizeof(_list_item_payload_t)) / sizeof(uint64_t);
            while (low < high)
            {
                size_t middle = low + (high - low) / 2;
                uint64_t probe = 0;
                memcpy(&probe, ids + middle * sizeof(uint64_t), sizeof(probe));
                if (probe == id)
                {
                    return true;
                }
                if (probe < id)
                {
                    low = middle + 1;
                }
                else
                {
                    high = middle;
                }
            }
            return false;
        }

        uint32_t _list_drag_count(const void *bytes, size_t size, uint64_t list)
        {
            uint64_t began_on = _list_drag_from(bytes, size, list); // the header and the size checked, as `_list_drag_carries` does
            if (!began_on)
            {
                return 0;
            }
            size_t ids = (size - sizeof(_list_item_payload_t)) / sizeof(uint64_t);
            // The row it began on is in the sorted ids where it was in the selection then, and is one row either way.
            const uint8_t *listed = (const uint8_t *)bytes + sizeof(_list_item_payload_t);
            bool among = false;
            size_t low = 0;
            size_t high = ids;
            while (low < high && !among)
            {
                size_t middle = low + (high - low) / 2;
                uint64_t probe = 0;
                memcpy(&probe, listed + middle * sizeof(uint64_t), sizeof(probe));
                among = probe == began_on;
                if (probe < began_on)
                {
                    low = middle + 1;
                }
                else
                {
                    high = middle;
                }
            }
            size_t count = ids + (among ? 0u : 1u);
            return count > UINT32_MAX ? UINT32_MAX : (uint32_t)count;
        }

        bool _id_set_listed(list_t<uint64_t> *ids, uint64_t id, bool listed)
        {
            uint32_t low = 0;
            uint32_t high = ids->length;
            while (low < high)
            {
                uint32_t middle = low + (high - low) / 2;
                if (ids->data[middle] < id)
                {
                    low = middle + 1;
                }
                else
                {
                    high = middle;
                }
            }
            bool present = low < ids->length && ids->data[low] == id;
            if (listed && !present)
            {
                if (!list_insert(ids, low, id)) // the room had before anything moves
                {
                    set_error("ui: the room for one more of %u listed id(s) was refused: the set is left as it was", ids->length);
                    return false;
                }
            }
            else if (!listed && present)
            {
                for (uint32_t slot = low; slot + 1 < ids->length; slot++)
                {
                    ids->data[slot] = ids->data[slot + 1];
                }
                ids->length--;
            }
            return true;
        }

        bool _id_set_range_room(list_t<uint64_t> *ids, uint32_t low, uint32_t high)
        {
            // The set is emptied before the range goes in, so it needs room for the range, not the range past its length.
            uint64_t count = high >= low ? (uint64_t)high - low + 1 : 0;
            if (count > UINT32_MAX || !list_reserve(ids, (uint32_t)count))
            {
                set_error("ui: the room for a selection of %llu item(s) was refused: the selection is left as it was", (unsigned long long)count);
                return false;
            }
            return true;
        }

        bool _id_set_assign(list_t<uint64_t> *ids, const uint64_t *values, uint32_t count)
        {
            if (!list_resize(ids, count))
            {
                set_error("ui: the room for a selection of %u was refused: the selection is as it was", count);
                return false;
            }
            if (!count)
            {
                return true;
            }
            memcpy(ids->data, values, sizeof(uint64_t) * (size_t)count);
            qsort(ids->data, count, sizeof(uint64_t), _compare_ids);
            uint32_t unique = 0;
            for (uint32_t index = 0; index < count; index++)
            {
                if (unique == 0 || ids->data[unique - 1] != ids->data[index])
                {
                    ids->data[unique++] = ids->data[index];
                }
            }
            list_truncate(ids, unique);
            return true;
        }

        bool _label_matches(const char *label, const char *filter)
        {
            if (!filter || filter[0] == 0)
            {
                return true;
            }
            if (!label)
            {
                return false;
            }
            const char *remaining = filter;
            for (const char *character = label; *character != 0 && *remaining != 0; character++)
            {
                if (_lower_ascii(*character) == _lower_ascii(*remaining))
                {
                    remaining++;
                }
            }
            return *remaining == 0;
        }

        _selection_press_t _selection_press(int32_t anchor, uint32_t index, bool additive, bool range, bool multiple_selection)
        {
            _selection_press_t press = {};
            if (!multiple_selection)
            {
                additive = false;
                range = false;
            }
            if (range && anchor >= 0)
            {
                // The anchor does NOT move: that is what lets a second shift-press grow or shrink
                // the same range instead of walking it away from where it started. The cursor does
                // move, which is what lets a second shift-arrow extend the range at all.
                press.low = (uint32_t)anchor < index ? (uint32_t)anchor : index;
                press.high = (uint32_t)anchor < index ? index : (uint32_t)anchor;
                press.replace = true;
                return press;
            }
            press.low = index;
            press.high = index;
            press.toggle = additive;
            press.replace = !additive;
            press.set_anchor = true;
            return press;
        }

        bool _list_typed(_list_typed_t *typed, float64_t now, const char *text)
        {
            if (now - typed->time > LIST_TYPED_RESET)
            {
                typed->length = 0;
            }
            typed->time = now;
            for (const char *character = text; character && *character; character++)
            {
                if (*character >= ' ' && typed->length + 1 < LIST_TYPED_MAXIMUM)
                {
                    typed->text[typed->length++] = *character;
                }
            }
            typed->text[typed->length] = 0;
            return typed->length > 0;
        }

        int32_t _list_type_ahead(uint32_t count, int32_t current, const char *typed, _list_label_t label, void *user_data)
        {
            if (count == 0 || !typed || typed[0] == 0 || !label)
            {
                return current;
            }
            size_t typed_length = strlen(typed);
            // With more than one letter typed the current item is tried first: typing further
            // letters refines the match under the cursor instead of jumping past it.
            uint32_t first_offset = typed_length > 1 && current >= 0 ? 0 : 1;
            int32_t start = current < 0 ? -1 : current;
            for (uint32_t offset = first_offset; offset <= count; offset++)
            {
                uint32_t index = (uint32_t)(start + (int32_t)offset) % count;
                const char *text = label(user_data, index);
                bool matches = text != nullptr;
                for (size_t position = 0; matches && position < typed_length; position++)
                {
                    matches = text[position] != 0 && _lower_ascii(text[position]) == _lower_ascii(typed[position]);
                }
                if (matches)
                {
                    return (int32_t)index;
                }
            }
            return current; // a mistyped letter must not throw the selection away
        }

        void _visible_window(float64_t offset, float32_t viewport, float32_t row_height, uint32_t count, uint32_t slack, uint32_t *first, uint32_t *last)
        {
            uint32_t start = 0;
            uint32_t end = count;
            if (row_height > 0.0f && viewport > 0.0f)
            {
                // The offset is **last frame's** and the count is this frame's, so it can name a
                // place the content no longer has: a tree whose folders were just collapsed, a
                // list a filter has just cut down. It is clamped to the last screenful here
                // rather than trusted, because the rows are placed after a spacer standing in for
                // the `first` of them - so an offset past the end pushes what is left of the
                // content below the viewport and leaves the rows sitting at the bottom of it, or
                // the window empty.
                //
                // The solve corrects an offset the content cannot hold and writes the corrected
                // one back, so the store is not lying - but it corrects it *during* the solve,
                // which is after this. The offset read here is the one the store held at the top
                // of the frame, and the count is this frame's: for the one frame the content
                // shrank in, the two disagree and this is what settles it.
                float64_t room = (float64_t)count * (float64_t)row_height - (float64_t)viewport;
                offset = offset > 0.0 ? offset : 0.0;
                offset = room > 0.0 ? (offset < room ? offset : room) : 0.0;
                // `first` floors, so the partly-visible row at the top is already in. The slack is
                // therefore only needed below - and it is needed at all because the viewport this
                // reads is last frame's: the frame after a resize would otherwise stop declaring
                // short of the new bottom edge.
                float64_t rows_down = offset / (float64_t)row_height;
                start = rows_down > 0.0 ? (uint32_t)rows_down : 0;
                start = start < count ? start : count;
                uint32_t window = (uint32_t)(viewport / row_height) + 1 + slack;
                end = count - start < window ? count : start + window;
            }
            *first = start;
            *last = end;
        }
    } // namespace ui
} // namespace pyco
