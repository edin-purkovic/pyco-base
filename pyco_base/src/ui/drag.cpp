// drag.cpp - drag and drop's ui half: a drag that carries something. An item says what a
// drag from it carries (drag_source_t) and another what it takes (drop_target_t); this file builds
// the payload when the press crosses the threshold and hands it to application's session, walks
// for the item that takes it, negotiates the operation, ends the session on every path that ends
// the gesture, and keeps the snapshot declaration reads. The resolve (input.cpp) decides *when*;
// what each of those means is written here once.

#include "internal.h"
#include "../builtin_icons.h" // generated: the image's two badges are drawn from pyco base's own set, the one place the core reaches it
#include <string.h>           // memcpy, strlen

namespace pyco
{
    namespace ui
    {
        // ---- formats ----------------------------------------------------------------------

        static char _fold(char character)
        {
            return character >= 'A' && character <= 'Z' ? (char)(character + ('a' - 'A')) : character;
        }

        static bool _is_blank(char character)
        {
            return character == ' ' || character == '\t';
        }

        // A mime type read the way RFC 9110 compares one: case-insensitively, with the optional
        // whitespace around ';' and '=' - and at either end - meaning nothing. A character at a time
        // off the text as it stands, so a comparison allocates nothing and a part declared on a jobs
        // worker can make one. Whitespace anywhere else is compared as it is written.
        struct _mime_reader_t
        {
            const char *text;
            size_t length;
            size_t at;
            char last; // the last character answered; 0 before the first
        };

        static char _mime_next(_mime_reader_t *reader)
        {
            while (reader->at < reader->length)
            {
                char character = reader->text[reader->at];
                if (!_is_blank(character))
                {
                    reader->at++;
                    reader->last = character;
                    return _fold(character);
                }
                size_t end = reader->at;
                while (end < reader->length && _is_blank(reader->text[end]))
                {
                    end++;
                }
                bool optional = reader->last == 0 || reader->last == ';' || reader->last == '=' || end == reader->length ||
                                reader->text[end] == ';' || reader->text[end] == '=';
                if (optional)
                {
                    reader->at = end;
                    continue;
                }
                reader->at++;
                reader->last = ' ';
                return ' ';
            }
            return 0;
        }

        static bool _mime_text_equal(string_t first, string_t second)
        {
            _mime_reader_t one = {first.data, first.length, 0, 0};
            _mime_reader_t other = {second.data, second.length, 0, 0};
            for (;;)
            {
                char left = _mime_next(&one);
                char right = _mime_next(&other);
                if (left != right)
                {
                    return false;
                }
                if (!left)
                {
                    return true;
                }
            }
        }

        // A concrete name against another: the whole of both, read as above.
        static bool _mime_equal(const char *first, const char *second)
        {
            return first && second && _mime_text_equal(string(first), string(second));
        }

        struct _mime_parts_t
        {
            string_t type, subtype; // trimmed
            string_t parameters;    // everything after the first ';', as written
        };

        static string_t _trimmed(const char *text, uint32_t start, uint32_t end)
        {
            while (start < end && _is_blank(text[start]))
            {
                start++;
            }
            while (end > start && _is_blank(text[end - 1]))
            {
                end--;
            }
            return {text + start, (uint32_t)(end - start)};
        }

        // type '/' subtype [';' parameters]; false for text that is no mime type at all.
        static bool _mime_split(const char *text, _mime_parts_t *parts)
        {
            uint32_t length = string(text).length;
            uint32_t semicolon = 0;
            while (semicolon < length && text[semicolon] != ';')
            {
                semicolon++;
            }
            uint32_t slash = 0;
            while (slash < semicolon && text[slash] != '/')
            {
                slash++;
            }
            if (slash >= semicolon)
            {
                return false;
            }
            parts->type = _trimmed(text, 0, slash);
            parts->subtype = _trimmed(text, slash + 1, semicolon);
            parts->parameters = semicolon < length ? string_t{text + semicolon + 1, length - semicolon - 1} : string_t{text + length, 0u};
            return parts->type.length > 0 && parts->subtype.length > 0;
        }

        static bool _is_star(string_t part)
        {
            return part.length == 1 && part.data[0] == '*';
        }

        static bool _mime_is_blank(string_t text) // nothing in it but optional whitespace
        {
            _mime_reader_t reader = {text.data, text.length, 0, 0};
            return _mime_next(&reader) == 0;
        }

        bool format_matches(const char *pattern, const char *format)
        {
            if (!pattern || !format)
            {
                return false;
            }
            _mime_parts_t wanted = {};
            _mime_parts_t offered = {};
            bool typed = _mime_split(pattern, &wanted);
            // **A name of the process's own is taken by its own name alone**:
            // a format under OWN_FORMAT_PREFIX is an agreement between a source and a
            // target that know each other - a list's record, a dock's tab, an app's ids - and a
            // pattern with a star in it is a target that knows nobody. So `*/*` and `application/*`
            // take what a drag offers beside such a flavour and never the flavour: a trash inside a
            // dock's panel does not take a tab, and a target that takes anything is handed a list's
            // drag in the app's format and not in the list's record. Asked of the namespace by the
            // door that keeps it from coming in from outside, so the two cannot disagree.
            if (typed && (_is_star(wanted.type) || _is_star(wanted.subtype)) && application::_own_namespace(format))
            {
                return false;
            }
            // `*/*` takes **anything that has a name** - a format that is no mime type at all too,
            // a private "com.app.node" - because a target that asks for everything means it, and a
            // trash that silently passed over one source's format would be the surprise.
            if (typed && _is_star(wanted.type) && _is_star(wanted.subtype) && _mime_is_blank(wanted.parameters))
            {
                return !_mime_is_blank(string(format));
            }
            if (!typed || !_mime_split(format, &offered))
            {
                return _mime_equal(pattern, format); // not a mime type: only the same text takes it
            }
            // `*/*` takes anything. `type/*` takes any subtype of that type, and the boundary is the
            // '/': the type is compared whole, so `image/*` never takes `imagex/png`.
            if (!(_is_star(wanted.type) && _is_star(wanted.subtype)))
            {
                if (!_mime_text_equal(wanted.type, offered.type))
                {
                    return false;
                }
                if (!_is_star(wanted.subtype) && !_mime_text_equal(wanted.subtype, offered.subtype))
                {
                    return false;
                }
            }
            // HTTP Accept's rule: a pattern that names no parameters takes any, which is what lets
            // `text/plain` take FORMAT_TEXT; one that names some takes exactly those.
            if (_mime_is_blank(wanted.parameters))
            {
                return true;
            }
            return _mime_text_equal(wanted.parameters, offered.parameters);
        }

        // ---- the operation ------------------------------------------------------------------

#if defined(__APPLE__)
        constexpr _drop_keys_t _NATIVE_DROP_KEYS = _drop_keys_t::macos;
#else
        constexpr _drop_keys_t _NATIVE_DROP_KEYS = _drop_keys_t::other;
#endif
        constexpr uint32_t _DROP_ALL = application::DROP_COPY | application::DROP_MOVE | application::DROP_LINK;

        // What the held modifiers ask for, in the platform's own table: the file manager's.
        static uint32_t _drop_asked(uint32_t modifiers, _drop_keys_t keys)
        {
            if (keys == _drop_keys_t::macos)
            {
                bool option = (modifiers & application::MODIFIER_ALT) != 0;
                bool command = (modifiers & application::MODIFIER_SUPER) != 0;
                if (option && command)
                {
                    return application::DROP_LINK;
                }
                if (option)
                {
                    return application::DROP_COPY;
                }
                return command ? application::DROP_MOVE : 0;
            }
            bool control = (modifiers & application::MODIFIER_CONTROL) != 0;
            bool shift = (modifiers & application::MODIFIER_SHIFT) != 0;
            if (control && shift)
            {
                return application::DROP_LINK;
            }
            if (control)
            {
                return application::DROP_COPY;
            }
            return shift ? application::DROP_MOVE : 0;
        }

        uint32_t _drop_operation(uint32_t source_operations, uint32_t target_operations, uint32_t modifiers, _drop_keys_t keys)
        {
            uint32_t source = source_operations & _DROP_ALL;
            uint32_t target = target_operations & _DROP_ALL;
            uint32_t allowed = (source ? source : application::DROP_COPY) & (target ? target : application::DROP_COPY);
            if (!allowed)
            {
                return 0;
            }
            uint32_t asked = _drop_asked(modifiers, keys);
            if (asked & allowed)
            {
                return asked;
            }
            if (allowed & application::DROP_MOVE)
            {
                return application::DROP_MOVE;
            }
            return (allowed & application::DROP_COPY) ? application::DROP_COPY : application::DROP_LINK;
        }

        // ---- declaration ----------------------------------------------------------------------

        // Copied at declaration, because the resolve that reads it is the next frame's and the
        // caller's arrays are as often as not on its stack. What cannot be carried is said and left
        // out - a flavour with no bytes (the clipboard refuses an empty one, and so does a drag),
        // formats nothing can produce - and a source left carrying nothing is no source: its drag
        // is a bare gesture.
        const drag_source_t *_copy_drag_source(_builder_t *builder, uint32_t element, const drag_source_t *source)
        {
            if (!source)
            {
                return nullptr;
            }
            // Each room asked as it is filled: refused, the frame is abandoned, and an abandoned frame's records
            // are never read, so what was had is the arena's.
            allocator_t *arena = &builder->allocator;
            drag_source_t *copy = allocate_array<drag_source_t>(arena, 1);
            if (!copy)
            {
                _abandon(builder, "an item's drag source");
                return nullptr;
            }
            *copy = *source;
            copy->flavors = nullptr;
            copy->flavor_count = 0;
            copy->formats = nullptr;
            copy->format_count = 0;
            if (source->flavor_count && !source->flavors)
            {
                _diagnose(builder, diagnostic_kind_t::invalid_drag_source, element, "drag_source: %u flavour(s) counted and no array of them, so none is carried", source->flavor_count);
            }
            else if (source->flavor_count)
            {
                application::clipboard_flavor_t *flavors = allocate_array<application::clipboard_flavor_t>(arena, source->flavor_count);
                if (!flavors)
                {
                    _abandon(builder, "an item's drag flavours");
                    return nullptr;
                }
                for (uint32_t index = 0; index < source->flavor_count; index++)
                {
                    const application::clipboard_flavor_t &flavor = source->flavors[index];
                    if (!flavor.mime_type || !flavor.mime_type[0] || !flavor.data || !flavor.size)
                    {
                        _diagnose(builder, diagnostic_kind_t::invalid_drag_source, element,
                                  "drag_source: flavour %u (\"%s\") has %s - the clipboard refuses an empty flavour and so does a drag, so it is left out", index,
                                  flavor.mime_type ? flavor.mime_type : "", !flavor.mime_type || !flavor.mime_type[0] ? "no mime type" : "no bytes");
                        continue;
                    }
                    void *bytes = allocate(arena, flavor.size, DEFAULT_ALIGNMENT);
                    if (!bytes)
                    {
                        _abandon(builder, "an item's drag bytes");
                        return nullptr;
                    }
                    memcpy(bytes, flavor.data, flavor.size);
                    flavors[copy->flavor_count++] = {_copy_text(builder, flavor.mime_type), bytes, flavor.size};
                }
                copy->flavors = copy->flavor_count ? flavors : nullptr;
            }
            if (source->format_count && (!source->formats || !source->provide))
            {
                _diagnose(builder, diagnostic_kind_t::invalid_drag_source, element,
                          "drag_source: %u format(s) announced with %s, so nothing can produce their bytes and they are left out", source->format_count,
                          source->formats ? "no provide" : "no array of them");
            }
            else if (source->format_count)
            {
                const char **formats = allocate_array<const char *>(arena, source->format_count);
                if (!formats)
                {
                    _abandon(builder, "an item's drag formats");
                    return nullptr;
                }
                for (uint32_t index = 0; index < source->format_count; index++)
                {
                    const char *format = source->formats[index];
                    if (!format || !format[0])
                    {
                        _diagnose(builder, diagnostic_kind_t::invalid_drag_source, element, "drag_source: announced format %u has no name, so it is left out", index);
                        continue;
                    }
                    formats[copy->format_count++] = _copy_text(builder, format);
                }
                copy->formats = copy->format_count ? formats : nullptr;
            }
            if (!copy->flavor_count && !copy->format_count)
            {
                return nullptr;
            }
            if (source->image.label)
            {
                copy->image.label = _copy_text(builder, source->image.label);
            }
            return copy;
        }

        const drop_target_t *_copy_drop_target(_builder_t *builder, const drop_target_t *target)
        {
            if (!target || !target->formats || !target->format_count)
            {
                return nullptr;
            }
            allocator_t *arena = &builder->allocator;
            drop_target_t *copy = allocate_array<drop_target_t>(arena, 1);
            const char **formats = copy ? allocate_array<const char *>(arena, target->format_count) : nullptr;
            if (!formats)
            {
                _abandon(builder, "an item's drop formats");
                return nullptr;
            }
            *copy = *target;
            copy->format_count = 0;
            for (uint32_t index = 0; index < target->format_count; index++)
            {
                if (target->formats[index] && target->formats[index][0])
                {
                    formats[copy->format_count++] = _copy_text(builder, target->formats[index]);
                }
            }
            copy->formats = formats;
            return copy->format_count ? copy : nullptr;
        }

        // ---- the drag in flight -------------------------------------------------------------

        static bool _carried(const application::clipboard_flavor_t *flavors, uint32_t count, const char *format)
        {
            for (uint32_t index = 0; index < count; index++)
            {
                if (_mime_equal(flavors[index].mime_type, format))
                {
                    return true;
                }
            }
            return false;
        }

        bool _drag_start(_context_t *state, const _item_record_t *record, allocator_t *frame, bool carried)
        {
            const drag_source_t *source = record ? record->options.drag_source : nullptr;
            if (!source || _drag_record(state)->session || application::_drop_over())
            {
                return false; // (one hand, the process's: under a drag from another application over any window of it nothing of its own begins - a pick-up as a press that travels - and no provider is asked)
            }
            // The declared flavours, then each announced format asked of the provider **once**,
            // here - the main thread, inside the resolve that saw the threshold crossed - into the
            // frame's arena, which application copies from. A format already carried is not asked
            // again, and one the provider answers nothing for is absent, as on the clipboard.
            uint32_t capacity = source->flavor_count + source->format_count;
            application::clipboard_flavor_t *payload = allocate_array<application::clipboard_flavor_t>(frame, capacity);
            if (!payload)
            {
                set_error("ui: the room for a drag's payload was refused: the gesture goes on bare"); // nothing begun, as with nothing to carry
                return false;
            }
            uint32_t count = 0;
            for (uint32_t index = 0; index < source->flavor_count; index++)
            {
                if (!_carried(payload, count, source->flavors[index].mime_type))
                {
                    payload[count++] = source->flavors[index];
                }
            }
            for (uint32_t index = 0; index < source->format_count; index++)
            {
                const char *format = source->formats[index];
                if (_carried(payload, count, format))
                {
                    continue;
                }
                void *data = nullptr;
                size_t size = 0;
                if (source->provide(source->user_data, format, frame, &data, &size) && data && size)
                {
                    payload[count++] = {format, data, size};
                }
            }
            // The label's room before the session: a drag begun is one the group holds whole.
            size_t label_size = 0;
            char *label = nullptr;
            if (count && source->image.label)
            {
                label_size = strlen(source->image.label) + 1;
                label = (char *)allocate(state->share->allocator, label_size, 1);
                if (!label)
                {
                    set_error("ui: the room for a drag's label was refused: the gesture goes on bare");
                    return false;
                }
                memcpy(label, source->image.label, label_size);
            }
            uint64_t session = count ? application::_drag_begin(payload, count, source->operations, carried) : 0;
            if (!session)
            {
                if (label)
                {
                    free(state->share->allocator, label, label_size);
                }
                return false; // nothing to carry, or one already in flight: the gesture goes on bare
            }
            _group_drag_t *drag = _drag_record(state);
            *drag = {};
            drag->session = session;
            state->interaction.drag.session = session; // this member's view is of it from here: a view of another was let go as this resolve began
            drag->member = state->member;
            drag->source = record->id;
            drag->put_back = source->put_back;
            drag->button = carried ? 0 : state->interaction.active_button;
            drag->image = source->image;
            drag->image.label = label;
            drag->label_size = label_size;
            _group_ask(state, "the group's drag: begun in another window"); // each other window's snapshot shows it in flight from its next frame
            if (!carried)
            {
                state->interaction.held_session = session;
            }
            // **A held drag may cross into the group's other windows**:
            // `application` is told which, and which window and button hold it, and from the next
            // iteration writes where it is as it translates the holding window's pointer. And
            // **every drag with a window is told its windows** - a group of one its own,
            // a carried drag the group's - so that where it is on the desktop is known of each; only
            // a held one of a group of two or more crosses, and nothing is written for the rest.
            if (handle_is_valid(state->window.handle))
            {
                application::window_t windows[MAXIMUM_CONTEXTS];
                uint32_t window_count = state->share->members > 1 ? _group_windows(state->share, windows, MAXIMUM_CONTEXTS) : 0;
                if (window_count == 0)
                {
                    windows[0] = state->window;
                    window_count = 1;
                }
                application::mouse_button_t button = drag->button == POINTER_BUTTON_RIGHT    ? application::mouse_button_t::right
                                                     : drag->button == POINTER_BUTTON_MIDDLE ? application::mouse_button_t::middle
                                                                                             : application::mouse_button_t::left;
                float32_t scale = state->scale > 0.0f ? state->scale : 1.0f;
                application::_drag_cross(session, state->window, button, windows, window_count, state->interaction.pointer.x / scale, state->interaction.pointer.y / scale);
            }
            return true;
        }

        bool _drag_owned(const _context_t *state)
        {
            const _group_drag_t *drag = _drag_record(state);
            return drag->session != 0 && drag->member == state->member && application::_drag_session() == drag->session;
        }

        bool _drag_flying(const _context_t *state)
        {
            const _group_drag_t *drag = _drag_record(state);
            return drag->session != 0 && application::_drag_session() == drag->session && (!drag->external || drag->member == state->member);
        }

        uint64_t _drag_source_here(const _context_t *state)
        {
            return _drag_owned(state) ? _drag_record(state)->source : 0;
        }

        uint64_t _drag_own_item(const _context_t *state)
        {
            return _drag_flying(state) ? _drag_record(state)->source : 0;
        }

        bool _drag_held(const _context_t *state)
        {
            const _group_drag_t *drag = _drag_record(state);
            return _drag_owned(state) && !application::_drag_carried(drag->session) && !drag->external && !drag->released;
        }

        bool _drag_held_elsewhere(const _context_t *state)
        {
            const _group_drag_t *drag = _drag_record(state);
            return _drag_flying(state) && drag->member != state->member && !application::_drag_carried(drag->session) && !drag->external;
        }

        bool _drag_let_go(const _context_t *state)
        {
            return _drag_flying(state) && _drag_record(state)->released;
        }

        bool _drag_external(const _context_t *state)
        {
            return _drag_owned(state) && _drag_record(state)->external;
        }

        bool _drag_carried(const _context_t *state)
        {
            return _drag_flying(state) && application::_drag_carried(_drag_record(state)->session);
        }

        void _drag_forget(_context_t *state, bool all)
        {
            list_t<_drag_ended_t> *endings = &state->share->endings;
            uint32_t bit = 1u << (state->context_id - 1);
            for (uint32_t index = 0; index < endings->length;)
            {
                _drag_ended_t *ended = &endings->data[index];
                if ((ended->readers & bit) && (all || ended->remains.session <= state->interaction.ended_shown))
                {
                    ended->readers &= ~bit;
                }
                if (!ended->readers)
                {
                    application::_drag_remains_free(&ended->remains);
                    list_remove_ordered(endings, index);
                    continue;
                }
                index++;
            }
        }

        void _drag_stop(_context_t *state, uint32_t operation, uint64_t answered, bool released, bool cancel)
        {
            _group_drag_t *drag = _drag_record(state);
            if (!drag->session)
            {
                return;
            }
            bool carried = application::_drag_carried(drag->session); // the session's own answer, asked while it can still give one
            if (drag->member != state->member && application::_drag_session() == drag->session)
            {
                // Decided in a window that did not begin it: its source is told by the member that
                // did, at its next resolve - asked for below with every other.
                _context_t *began = _group_member(state->share, drag->member);
                if (began)
                {
                    began->interaction.outcome = {drag->session, drag->source, operation, released, released ? drag->button : 0, drag->start_pending};
                }
            }
            bool group = !drag->external; // one from another application was one window's: no other shows it
            // The ending's room before the session ends: refused, its bytes are freed at once and the
            // drop reads none, said.
            bool answering = answered && drag->session == answered;
            if (answering && !state->share->endings.allocator)
            {
                list_init(&state->share->endings, state->share->allocator);
            }
            bool kept = answering && list_reserve_more(&state->share->endings, 1);
            if (answering && !kept)
            {
                set_error("ui: the room for a drag's ending was refused: its bytes are freed, and the drop reads none");
            }
            if (kept)
            {
                // The drag this frame's results are about: its bytes are taken over rather than
                // freed, and kept until each member that showed it in flight has shown it ended. A
                // session that ended under the group - a stale serial - hands nothing over, and
                // nothing is kept.
                _drag_ended_t ended = {};
                if (cancel)
                {
                    application::_drag_cancel(drag->session, &ended.remains);
                }
                else
                {
                    application::_drag_end(drag->session, operation, &ended.remains);
                }
                if (ended.remains.block)
                {
                    ended.source = drag->source;
                    ended.member = drag->member;
                    ended.count = drag->image.count ? drag->image.count : 1;
                    ended.carried = carried;
                    ended.external = drag->external;
                    ended.released = released;
                    ended.readers = drag->external ? 1u << (state->context_id - 1) : _group_mask(state->share); // one from another application was one window's
                    list_push_reserved(&state->share->endings) = ended;
                }
            }
            else if (cancel)
            {
                application::_drag_cancel(drag->session); // freed at once; a no-op for a stale serial
            }
            else
            {
                application::_drag_end(drag->session, operation); // freed at once; a no-op for a stale serial
            }
            if (drag->image.label)
            {
                free(state->share->allocator, (void *)drag->image.label, drag->label_size);
            }
            *drag = {};
            _drag_t *view = &state->interaction.drag;
            if (view->pointer_lent)
            {
                state->interaction.pointer = view->own_pointer; // lent to a drag held in another window: its own back
                state->interaction.pointer_inside = view->own_inside;
            }
            uint64_t shown = view->shown;
            *view = {};
            view->shown = shown; // what `began` is asked of as the end is shown
            if (group)
            {
                _group_ask(state, "the group's drag: ended in another window"); // each other window shows it ended, and the one that began it tells its source
            }
        }

        // The target's patterns in its own order, and for each the drag's formats in the source's:
        // the first match is the format it is taken in, named as the drag names it.
        static const application::clipboard_flavor_t *_taken_in(const drop_target_t *target, const application::clipboard_flavor_t *flavors, uint32_t count)
        {
            for (uint32_t pattern = 0; pattern < target->format_count; pattern++)
            {
                for (uint32_t index = 0; index < count; index++)
                {
                    if (format_matches(target->formats[pattern], flavors[index].mime_type))
                    {
                        return &flavors[index];
                    }
                }
            }
            return nullptr;
        }

        // What one item's own target says to the drag: the format it would be taken in and the
        // operation, for an item that is not disabled, is not the drag's source and has a target
        // whose patterns and operations take it. False for an element that is no item.
        struct _drag_asked_t
        {
            const application::clipboard_flavor_t *flavors;
            uint32_t count;
            uint32_t allowed; // the source's operations
            uint32_t modifiers;
            uint64_t source;
        };
        static bool _item_takes(const _item_record_t *record, const _drag_asked_t &asked, const application::clipboard_flavor_t **flavor, uint32_t *operation)
        {
            const drop_target_t *target = record ? record->options.drop_target : nullptr;
            if (!target || !record->id || record->disabled || record->id == asked.source)
            {
                return false;
            }
            *operation = _drop_operation(asked.allowed, target->operations, asked.modifiers, _NATIVE_DROP_KEYS);
            *flavor = *operation ? _taken_in(target, asked.flavors, asked.count) : nullptr;
            return *flavor != nullptr;
        }

        // `_pinch_target`'s walk with "takes this drag" as its question. An item that takes other
        // formats, or performs nothing the source allows, does not stop it - the field around an
        // editing element takes what the element does not - and it does not leave the layer the
        // pointer is in, so a popup over a target is not a hole in it.
        //
        // **`drop_onto`** is the walk's one step that is not outward: what an item on the way
        // does not take itself it offers to the item it names, as if the pointer were over that
        // one - a field's frame handing a text drag to the value inside it, which the walk has
        // already passed or never met, since from the padding the value is not on the way out.
        // The named item's **own** target is what is asked and nothing it names in turn (one
        // hop: a chain has cycles and a row that wants its field's value can name the value),
        // and only an item of the layer the walk is in - a forward out of a modal would be the
        // hole in it the walk's own rule refuses. A name that is no item of the frame, or is one
        // of another layer, offers nothing and the walk goes on.
        //
        // **A source that says `put_back` gives the walk a third answer**: met on the
        // way out before anything that takes the drag, the item it came from ends the walk -
        // over its own source - where without it the walk skips the source and goes on, as it
        // always did. An item *inside* the source that takes the drag is met first and still
        // does; one that names the source (`drop_onto`) is over it as the source itself is.
        //
        // **Without `takers` no item is asked whether it takes the drag**, and the walk meets the
        // drag's own source alone: for a drag the frame's declarations do not answer yet, whose
        // targets declared in view of another payload, while its source and `put_back` are its
        // own from its begin.
        _drop_answer_t _drop_walk(const _frame_t *frame, uint32_t from, uint64_t session, uint64_t source, bool put_back, bool takers, uint32_t modifiers, _drop_match_t *match)
        {
            _drag_asked_t asked = {};
            asked.count = application::_drag_flavors(session, &asked.flavors);
            if (!asked.count)
            {
                return _drop_answer_t::nothing;
            }
            asked.allowed = application::_drag_operations(session);
            asked.modifiers = modifiers;
            asked.source = source;
            for (uint32_t node = from; node; node = frame->elements[node].parent)
            {
                const _item_record_t *record = _frame_item(frame, node);
                const application::clipboard_flavor_t *flavor = nullptr;
                uint32_t operation = 0;
                if (takers && _item_takes(record, asked, &flavor, &operation))
                {
                    *match = {node, record->id, flavor, operation};
                    return _drop_answer_t::takes;
                }
                if (put_back && record && record->id == source)
                {
                    return _drop_answer_t::own_source;
                }
                uint32_t onto = record && record->options.drop_onto && !record->disabled ? _id_set_find(&frame->ids, record->options.drop_onto) : 0;
                if (onto && frame->elements[onto].root == frame->elements[node].root)
                {
                    const _item_record_t *named = _frame_item(frame, onto);
                    if (takers && _item_takes(named, asked, &flavor, &operation))
                    {
                        *match = {onto, named->id, flavor, operation};
                        return _drop_answer_t::takes;
                    }
                    if (put_back && named && named->id == source)
                    {
                        return _drop_answer_t::own_source;
                    }
                }
                if (frame->elements[node].root == node)
                {
                    break;
                }
            }
            return _drop_answer_t::nothing;
        }

        // **A container in which no drop can land is passed over by a payload's edge scroll**.
        // The edge scroll arms a container on the walk out from the pointer, which
        // is right for a list of slots - scrolling brings the slot the drag is for into view - and
        // wrong for a container round which the drag is taken: a dock tab resting at a panel's
        // edge is the dockspace's to place, and a code view scrolled under it moves what the
        // person is aiming past. So a container is passed over where **both** hold, each asked of
        // the frame the walk reads and by the walk's own predicate: the drag at the pointer is
        // taken by an item strictly round the container, and no item inside the container takes
        // it. The second is what keeps a container scrolling inside a target that takes anything -
        // a sidebar that takes files round a tree whose folders take them - where the first alone
        // stops it over every row that does not take, its scroll coming and going row by row.
        bool _drop_lands_round(const _frame_t *frame, uint32_t container, uint32_t from, uint64_t session, uint64_t source, bool put_back, uint32_t modifiers)
        {
            _drop_match_t match = {};
            if (_drop_walk(frame, from, session, source, put_back, true, modifiers, &match) != _drop_answer_t::takes || match.element == container ||
                !_is_within(frame, container, match.element))
            {
                return false; // nothing takes it here, or what takes it is the container or inside it
            }
            _drag_asked_t asked = {};
            asked.count = application::_drag_flavors(session, &asked.flavors);
            asked.allowed = application::_drag_operations(session);
            asked.modifiers = modifiers;
            asked.source = source;
            for (uint32_t index = 1; index < frame->item_count; index++)
            {
                const _item_record_t *record = &frame->items[index];
                const application::clipboard_flavor_t *flavor = nullptr;
                uint32_t operation = 0;
                if (_is_within(frame, record->element, container) && _item_takes(record, asked, &flavor, &operation))
                {
                    return false; // something in it takes the drag, and scrolling may bring it into view
                }
            }
            return true;
        }

        // **A frame shows the drag its results are about.** That is the one the resolve ended, on
        // the frame that reports its end - from the bytes kept for exactly that - and otherwise the
        // one in flight. Remains exist only for the drag the declarations answered and only for
        // this frame, so "there are remains" *is* "the drag this frame reports has ended"; a newer
        // drag begun in the same events as that end is in flight and not shown until the next
        // frame, since `dropped` on a target and the drag the declaration can see must be the same
        // drag.
        //
        // **And it says which frame is the first to see a drag** (`began`), as `ended` says which
        // is the last: the first snapshot that shows it, in flight or - begun and ended inside
        // one resolve - ended, which is then its only frame and says both. So a drag begun behind
        // another's end in one frame's events `began` in the frame after, where it is first
        // shown, and one let go before that frame is shown by none and `began` nowhere. An
        // item's `drag_started` is another thing - the gesture's word, said in the frame of its
        // events whatever drag that frame shows - and the two are the same frame only where
        // nothing ended beside the begin.
        void _drag_snapshot(_context_t *state, allocator_t *frame)
        {
            _resolved_t *resolved = &state->resolved;
            resolved->drag = nullptr;
            resolved->drag_flavors = nullptr;
            resolved->drag_flavor_count = 0;
            const _group_drag_t *drag = _drag_record(state);
            _drag_t *view = &state->interaction.drag;
            // The oldest ended drag this member reads and has not shown: in one window the one its
            // resolve just ended, and in a group one another member's may have.
            const _drag_ended_t *ended = nullptr;
            for (uint32_t index = 0; index < state->share->endings.length && !ended; index++)
            {
                const _drag_ended_t *candidate = &state->share->endings.data[index];
                ended = (candidate->readers & (1u << (state->context_id - 1))) && candidate->remains.session > state->interaction.ended_shown ? candidate : nullptr;
            }
            const application::clipboard_flavor_t *flavors = nullptr;
            uint32_t count = 0;
            drag_payload_t shown = {};
            uint64_t session = 0;
            if (ended)
            {
                flavors = ended->remains.flavors;
                count = ended->remains.count;
                session = ended->remains.session;
                shown.operations = ended->remains.operations;
                shown.count = ended->count;
                shown.source = ended->member == state->member ? ended->source : 0;
                shown.ended = true;
                shown.operation = ended->remains.operation;
                shown.carried = ended->carried;
                shown.external = ended->external;
                shown.released = ended->released;
                shown.began = view->shown != ended->remains.session;
                state->interaction.ended_shown = session;
            }
            else if (_drag_flying(state)) // none for a session that ended under the group, and none for another window's drag from another application
            {
                count = application::_drag_flavors(drag->session, &flavors);
                session = drag->session;
                shown.operations = application::_drag_operations(drag->session);
                shown.count = drag->image.count ? drag->image.count : 1;
                shown.source = _drag_source_here(state);
                shown.carried = application::_drag_carried(drag->session);
                shown.external = drag->external;
                shown.began = view->shown != drag->session;
            }
            if (!count)
            {
                return;
            }
            if (!shown.ended)
            {
                view->shown = session; // from the next frame on it is a drag that has been seen
            }
            const char **formats = allocate_array<const char *>(frame, count);
            for (uint32_t index = 0; index < count; index++)
            {
                formats[index] = flavors[index].mime_type;
            }
            shown.serial = session;
            drag_payload_t *payload = allocate_array<drag_payload_t>(frame, 1);
            *payload = shown;
            payload->formats = formats;
            payload->format_count = count;
            resolved->drag = payload;
            resolved->drag_flavors = flavors;
            resolved->drag_flavor_count = count;
            // What this frame's declarations are made in view of: a target that reads the drag
            // and declares for it has said so about this session and no other - in flight or
            // ended - which is what the next resolve's walk asks (`_resolve_t::drag_answered`).
            _frame_now(state)->drag_seen = session;
        }

        // ---- the image ------------------------------------------------------------------------

        constexpr float32_t _DRAG_BADGE = 16.0f;       // points: the operation's badge, a disc on the sheet's corner
        constexpr float32_t _DRAG_BADGE_GLYPH = 12.0f; // ... and the glyph in it
        constexpr float32_t _DRAG_IMAGE_GAP = 8.0f;    // between the picture, the label and the count

        // What follows the pointer: the source's `drag_image_t`, drawn by the core so it is the
        // same everywhere and so the window under the pointer can draw it whoever began the drag.
        // An overlay root of the core's own, declared like the inspector's - no layer is opened,
        // so there is nothing to close and nothing for an app to dismiss - while there is one to
        // draw, and never hit: what is under it still takes the drop.
        //
        // **In flight**, never "to be seen": a frame can show declaration a drag that ended in its
        // resolve while a newer one is already carried under the pointer (a hitch batches the two
        // into one frame's events), and what follows the pointer is what the pointer is carrying.
        //
        // **At the place**: at the pointer, or - carried, with a key or the pad last
        // moving the cursor - the same root anchored to the focused element, which the solve
        // places this frame: beside it where a side has room, with the same clear room as the
        // root's padding, and **inside its far corner where neither side has** - a tree, a table
        // and a tile view are each one focus stop and fill their pane, so "beside" has nowhere to
        // be in exactly the tools a list is in. The badge is on the sheet's corner nearest the
        // element's middle either way. A focused element this frame did not declare is nothing
        // to stand at, and nothing is drawn.
        void _drag_declare_image(_builder_t *builder)
        {
            _context_t *state = builder->state;
            _drag_t *drag = &state->interaction.drag;
            bool was_drawn = drag->image_drawn;
            uint64_t was_on = drag->image_on;
            drag->image_drawn = false;
            drag->image_on = 0;
            if (!_drag_flying(state) || _drag_record(state)->external || !drag->inside)
            {
                return; // (a drag from another application has the OS's own image beside the pointer, and none of the core's)
            }
            bool window_pictures = false;
            if (handle_is_valid(application::_drag_window(_drag_record(state)->session, &window_pictures).handle) && window_pictures)
            {
                return; // the window the drag moves is its picture: one picture, never two
            }
            if (drag->on_focus && !_id_set_has(&builder->ids, drag->place))
            {
                return;
            }
            const drag_image_t *image = &_drag_record(state)->image;
            // **A picture is a paint alive on one backend and one graphics context**:
            // in a window that did not begin the drag it is drawn where it is alive
            // there, and left out where it is not - the rest of the image drawn, nothing said.
            vector2_t alive_size = {};
            bool pictured = image->picture.kind != paint_kind_t::unset &&
                            (_drag_owned(state) || image->picture.kind != paint_kind_t::image || image_size(context(builder->self), image->picture, &alive_size));
            bool glyphed = !pictured && image->figures && image->icon < image->figures->count;
            bool labelled = image->label && image->label[0];
            bool counted = image->count > 1;
            if (!pictured && !glyphed && !labelled && !counted)
            {
                return; // {} draws nothing at all
            }
            builder_t handle = builder->self;
            const theme_t &theme = state->theme;
            float32_t scale = state->scale > 0.0f ? state->scale : 1.0f;
            vector2_t pointer = {state->interaction.pointer.x / scale, state->interaction.pointer.y / scale};
            // the icon that stands in for a picture follows the label's paint, as a dock tab's does;
            // alpha 0 is the core's own, the theme's text
            color_t icon_color = image->label_color.a > 0.0f ? image->label_color : theme.text;

            // The root is the sheet with DRAG_IMAGE_OFFSET of clear room on every side of it,
            // **anchored at the pointer itself**. So whichever way the placement turns it - right
            // of the pointer or, where the window ends, left of it; below it or above - the
            // sheet's nearest corner is that far from the pointer on both axes: the two flips
            // mirror it about the pointer exactly, and it never covers what it is pointing at.
            // The room is also what the badge is drawn in, since a floating root clips to its own
            // rectangle and the badge straddles the sheet's corner. Where the sheet fits on
            // neither side the placement caps it to the roomier one and the label is cut further,
            // so it is still beside the pointer and not over it.
            static_assert(DRAG_IMAGE_OFFSET >= _DRAG_BADGE * 0.5f, "the badge straddles the sheet's corner inside the room DRAG_IMAGE_OFFSET leaves round the sheet");
            box_t frame = {};
            frame.id = "_drag_image";
            frame.direction = direction_t::row; // the sheet is along it, so a root the placement capped shrinks the sheet rather than clipping it
            frame.padding = edges(DRAG_IMAGE_OFFSET);
            frame.style.opacity = points(DRAG_IMAGE_OPACITY);
            if (drag->on_focus)
            {
                // Beside the cursor's element, wherever this frame's solve puts it - and where it
                // leaves no room on either side, as a list that fills its pane does not, inside
                // its far corner: the root's edge on the element's, so the sheet stands
                // DRAG_IMAGE_OFFSET inside its top and its side, whole, over what the cursor is on.
                _begin_floating(handle, frame, drag->place, {}, false, {side_t::right, alignment_t::start, 0.0f}, "drag image", {});
                list_last(&builder->floatings)->inside_when_crowded = true;
            }
            else
            {
                _begin_floating(handle, frame, 0, pointer, true, {side_t::right, alignment_t::start, 0.0f}, "drag image", {}); // at the pointer wherever it is: it is at the window's origin whenever a drag reaches the corner
            }
            _root_layer_t *layer = &builder->root_layers.data[builder->root_layers.length - 1];
            layer->kind = layer_kind_t::overlay;
            layer->drag_image = true;

            box_t sheet = {};
            sheet.id = "sheet";
            sheet.direction = direction_t::row;
            sheet.gap = points(_DRAG_IMAGE_GAP);
            sheet.align_y = alignment_t::center;
            sheet.padding = edges(theme.padding_x, theme.padding_x * 0.5f);
            sheet.style.fill = solid(theme.background_raised);
            sheet.style.border = solid(theme.border);
            sheet.style.border_width = pixels(1.0f);
            sheet.style.corner_radius = corners(theme.corner_radius);
            element_t sheet_element = begin_box(handle, sheet);
            if (pictured)
            {
                // The picture stands in its square **fitted** - its aspect kept, centred - by the
                // one definition every picture in a square goes through (`image_size`,
                // `rectangle_fit`): stretched to the square, as it first was, a thumbnail that is
                // not square was carried squashed. A paint with no picture's size to keep - a
                // gradient, a color - fills the square.
                box_t picture = {};
                picture.id = "picture";
                picture.width = fixed(DRAG_IMAGE_PICTURE);
                picture.height = fixed(DRAG_IMAGE_PICTURE);
                vector2_t pictured_size = {};
                image_size(context(handle), image->picture, &pictured_size);
                style_t drawn = {};
                drawn.fill = image->picture;
                add_rect(element_render(handle, box(handle, picture)), rectangle_fit(pictured_size, {0.0f, 0.0f, DRAG_IMAGE_PICTURE, DRAG_IMAGE_PICTURE}), drawn);
            }
            // **An icon beside a label is the label's size, in line before it, and as near it as a
            // tab's or a tree row's is**: a glyph is text's company. So the
            // two stand in a row of their own, `spacing_x / 2` apart as on a tab and a row - the image
            // is the tab or the row in hand, and reads as one - at the size the label inherits here,
            // centred on its line; the sheet's own gap stands between that and the count, as between
            // a picture and the label. An icon with no label is the whole of the image and keeps the
            // picture's square, as a picture does.
            bool in_line = glyphed && labelled;
            if (in_line)
            {
                box_t name = {};
                name.id = "name";
                name.direction = direction_t::row;
                name.gap = points(theme.spacing_x * 0.5f);
                name.align_y = alignment_t::center;
                begin_box(handle, name);
            }
            if (glyphed)
            {
                float32_t size = labelled ? font_size(handle) : DRAG_IMAGE_PICTURE;
                box_t glyph = {};
                glyph.id = "icon";
                glyph.width = fixed(size);
                glyph.height = fixed(size);
                add_icon(element_render(handle, box(handle, glyph)), *image->figures, image->icon, {0.0f, 0.0f}, size, solid(icon_color));
            }
            if (labelled)
            {
                text_options_t label = {};
                label.id = "label";
                label.truncate = pyco::text::truncate_t::end;
                label.width = fit(0.0f, DRAG_IMAGE_WIDTH);
                if (image->label_color.a > 0.0f)
                {
                    label.style.text = solid(image->label_color); // unset, the label inherits, as it always did
                }
                label.style.face = image->face; // {} is inherited: the core's own
                text(handle, image->label, label);
            }
            if (in_line)
            {
                end_box(handle);
            }
            if (counted)
            {
                box_t pill_box = {};
                pill_box.id = "count";
                pill_box.padding = edges(6.0f, 1.0f);
                pill_box.style.fill = solid(theme.accent);
                pill_box.style.corner_radius = pill();
                pill_box.style.text = solid(theme.text_on_accent);
                begin_box(handle, pill_box);
                text(handle, format(handle, "%u", image->count));
                end_box(handle);
            }
            end_box(handle);

            // The operation's badge, while the drag is over something that takes it: a plus for a
            // copy, a link for a link, and nothing for a move - what a drag does unless told
            // otherwise. On the sheet's corner **nearest the pointer**, which is its top left
            // until the window's edge puts the sheet on the pointer's other side. Which side that
            // is, is the placement's to decide and is known only once it is solved, so it is read
            // off the frame before: where the sheet stood **against the pointer it was placed
            // for** - not against the pointer now, which a fast drag has carried further in one
            // frame than the sheet is wide. A frame late on the one frame the sheet changes sides.
            uint32_t operation = drag->over_operation;
            if (operation == application::DROP_COPY || operation == application::DROP_LINK)
            {
                vector2_t corner = {0.0f, 0.0f};
                const _frame_t *previous = _last_ended(state);
                uint64_t sheet_id = builder->elements.data[sheet_element.index].id;
                // What the sheet was placed for: the pointer - or, on the focus, the element it
                // stood beside, whose middle is the point its nearest corner is read against. A
                // frame in which the place changed hands, or moved to another element, has no
                // frame before to read, and the badge is on the sheet's first corner for it.
                uint64_t now_on = drag->on_focus ? drag->place : 0;
                uint32_t solved = was_drawn && was_on == now_on && previous && sheet_id ? _id_set_find(&previous->ids, sheet_id) : 0;
                vector2_t placed_for = drag->image_at;
                if (solved && was_on)
                {
                    uint32_t beside = _id_set_find(&previous->ids, was_on);
                    rectangle_t stood = beside ? previous->elements[beside].rectangle : rectangle_t{};
                    placed_for = {stood.x + stood.width * 0.5f, stood.y + stood.height * 0.5f};
                    solved = beside ? solved : 0;
                }
                if (solved)
                {
                    rectangle_t was = previous->elements[solved].rectangle;
                    corner.x = placed_for.x > was.x + was.width * 0.5f ? was.width / scale : 0.0f;
                    corner.y = placed_for.y > was.y + was.height * 0.5f ? was.height / scale : 0.0f;
                }
                float32_t half = _DRAG_BADGE * 0.5f; // it straddles the corner: half of it on the sheet, half in the room round it
                box_t badge = {};
                badge.id = "badge";
                badge.width = fixed(_DRAG_BADGE);
                badge.height = fixed(_DRAG_BADGE);
                badge.position = position_t::absolute;
                badge.offset = {corner.x - half, corner.y - half};
                badge.style.fill = solid(theme.accent);
                badge.style.corner_radius = pill();
                // pyco base's own baked set, reached through its generated header and not through
                // `builtin_icons()`: that function is the component library's, and the core may
                // not use a component. The data is one inline array for the whole library and an
                // icon's atlas entry is keyed on it, so this is the plus a button draws and the
                // entry it is cached under; `add_icon` rasterises as it is called and keeps
                // nothing of the set, so a value on the stack is all it needs.
                const shapes::figure_set_t glyphs = pyco::_builtin_icons::set();
                uint32_t glyph = (uint32_t)(operation == application::DROP_COPY ? pyco::_builtin_icons::icon_t::plus : pyco::_builtin_icons::icon_t::link);
                float32_t inset = (_DRAG_BADGE - _DRAG_BADGE_GLYPH) * 0.5f;
                add_icon(element_render(handle, box(handle, badge)), glyphs, glyph, {inset, inset}, _DRAG_BADGE_GLYPH, solid(theme.text_on_accent));
            }
            end_box(handle);
            drag->image_drawn = true;
            drag->image_at = state->interaction.pointer;
            drag->image_on = drag->on_focus ? drag->place : 0;
        }

        // ---- what declaration reads -----------------------------------------------------------

        const drag_payload_t *drag_payload(builder_t handle)
        {
            _builder_t *builder = _builder(handle);
            return builder ? builder->state->resolved.drag : nullptr;
        }

        bool drag_data(builder_t handle, const char *format, const void **data, size_t *size)
        {
            _builder_t *builder = _builder(handle);
            const _resolved_t *resolved = builder ? &builder->state->resolved : nullptr;
            for (uint32_t index = 0; resolved && index < resolved->drag_flavor_count; index++)
            {
                const application::clipboard_flavor_t &flavor = resolved->drag_flavors[index];
                if (_mime_equal(flavor.mime_type, format))
                {
                    if (data)
                    {
                        *data = flavor.data;
                    }
                    if (size)
                    {
                        *size = flavor.size;
                    }
                    return true;
                }
            }
            return false;
        }

        // **The frame's**: one answer with drag_payload and drag_data. The snapshot shows the
        // drag the frame's results are about - the one that ended in its resolve while its remains
        // are kept, the one in flight otherwise - and this is that answer with "and it has not
        // ended": where one drag's end and the next one's begin share a frame's events, an app's
        // own image has only this frame's bytes to draw from, so the place it is given is that
        // drag's or nothing. The core's own image follows the drag in flight from its own record.
        drag_place_t drag_place(builder_t handle)
        {
            drag_place_t place = {};
            _builder_t *builder = _builder(handle);
            if (!builder)
            {
                return place;
            }
            const _context_t *state = builder->state;
            const drag_payload_t *shown = state->resolved.drag;
            if (!shown || shown->ended || !_drag_flying(state))
            {
                return place;
            }
            const _drag_t *drag = &state->interaction.drag;
            place.in_flight = true;
            place.inside = drag->inside;
            place.on_focus = drag->on_focus;
            place.point = _scope_points(builder, state->interaction.pointer); // the points of the scope it is asked in, as ui::pointer's
            if (drag->drop_pending)
            {
                place.point = _scope_points(builder, drag->drop_point); // published: where it was dropped, whatever the pointer has done since
            }
            if (drag->on_focus)
            {
                place.element = drag->place;
                place.point = {};
                const _frame_t *previous = _last_ended(state);
                uint32_t element = previous && drag->place ? _id_set_find(&previous->ids, drag->place) : 0;
                if (element)
                {
                    rectangle_t solved = previous->elements[element].rectangle;
                    place.point = _scope_points(builder, {solved.x + solved.width * 0.5f, solved.y + solved.height * 0.5f});
                }
            }
            place.over = drag->over;
            place.operation = drag->over_operation;
            float32_t desktop_x = 0.0f;
            float32_t desktop_y = 0.0f;
            place.located = application::_drag_where(_drag_record(state)->session, &place.window, &desktop_x, &desktop_y);
            place.desktop = {desktop_x, desktop_y};
            return place;
        }

        void set_drag_window(builder_t handle, application::window_t window, bool picture)
        {
            _builder_t *builder = _builder(handle);
            if (!builder || !_drag_flying(builder->state))
            {
                return; // no drag in flight to move a window with
            }
            application::_drag_set_window(_drag_record(builder->state)->session, window, picture);
        }

        void drag_pick_up(builder_t handle, uint64_t id)
        {
            _builder_t *builder = _live(handle, "drag_pick_up");
            if (!builder || !id || builder->pick_up_requested)
            {
                return; // two calls in a frame: the first stands
            }
            builder->pick_up_request = id;
            builder->pick_up_requested = true;
        }

        void drag_cancel(builder_t handle)
        {
            _builder_t *builder = _live(handle, "drag_cancel");
            if (builder)
            {
                builder->cancel_requested = true;
            }
        }

        // **The dwell is asked by its reader**. The core tells an item how long
        // a drag has been held over it and opens nothing: after how long is the component's, so
        // the core cannot know which frame the dwell is waiting for - and with nobody asking,
        // a drag resting over a shut folder in a tool that waits for a reason to draw opened it
        // whenever something else next drew. One function answers and asks: not yet, and the
        // dwell's clock running, is the frame at that time. **Whether it runs is the context's
        // to say and not the item's**: a carried drag asleep through lost input is told
        // `drag_hovered` with a time of nothing on every frame, which the item cannot tell
        // from "just arrived" - asked of the item alone it is a frame every delay for as long
        // as the drag sleeps over a tab.
        bool drag_sprung(builder_t handle, const item_t &item, float32_t seconds, source_t source)
        {
            if (!item.drag_hovered)
            {
                return false;
            }
            _builder_t *builder = _builder(handle);
            // **The dwell's end is a time, judged and asked as one**: the frame
            // time the hold began and the delay, compared with the frame's time and asked for
            // verbatim - so the frame at that time is the first that answers yes, and none before
            // it does. A float32 of seconds held against the delay was a hair either side of it.
            float64_t sprung_at = item.drag_hover_since + (float64_t)seconds;
            if (time(handle) >= sprung_at)
            {
                // Answered yes, it is acted on - a folder opened, a tab brought forward, written
                // into the caller's own struct and told to the app - in a frame no input may have
                // come in, and what it acts on is read by the frame after: asked here, once for
                // every caller, since the store sees none of it.
                if (builder)
                {
                    _frame_ask(builder, 0.0f, FRAME_ASKED_CLOCK, "a drag's dwell, answered", source);
                }
                return true;
            }
            if (builder && !_drag_record(builder->state)->asleep)
            {
                _frame_ask_at(builder, sprung_at, FRAME_ASKED_CLOCK, "a drag's dwell", source);
            }
            return false;
        }

        const char *drag_offers(builder_t handle, const char *pattern)
        {
            _builder_t *builder = _builder(handle);
            const _resolved_t *resolved = builder ? &builder->state->resolved : nullptr;
            for (uint32_t index = 0; resolved && index < resolved->drag_flavor_count; index++)
            {
                if (format_matches(pattern, resolved->drag_flavors[index].mime_type))
                {
                    return resolved->drag_flavors[index].mime_type;
                }
            }
            return nullptr;
        }
    } // namespace ui
} // namespace pyco
