// focus.cpp - the ui core's keyboard focus: focus scopes, the tab order
// inside them, spatial navigation for arrow keys and gamepads, and the OS text input session
// the core opens on the focused item. Focus is the keyboard's owner and is separate from the
// pointer's active item - a text field keeps focus whatever the pointer does anywhere, which is
// the whole of what the imgui engine's frozen-window defects came from.

#include "internal.h"
#include <math.h> // fabsf

namespace pyco
{
    namespace ui
    {
        const _item_record_t *_frame_item(const _frame_t *frame, uint32_t element)
        {
            if (!element || element >= frame->element_count)
            {
                return nullptr;
            }
            uint32_t record = frame->elements[element].item;
            return record && record < frame->item_count ? &frame->items[record] : nullptr;
        }

        bool _item_is_focusable(const _item_record_t *record)
        {
            return record && record->id && !record->disabled && (record->options.focusable || record->options.tab_stop);
        }

        // Every root is a focus scope - the frame's, and each layer's, so a modal traps Tab
        // inside itself - and so is any box that asked to be one.
        uint32_t _focus_scope_of(const _frame_t *frame, uint32_t element)
        {
            uint32_t node = element;
            while (node)
            {
                const _element_t *record = &frame->elements[node];
                if (record->root == node)
                {
                    return node;
                }
                if (record->box && frame->boxes && frame->boxes[record->box].focus_scope)
                {
                    return node;
                }
                node = record->parent;
            }
            return frame->root_layer_count ? frame->root_layers[0].element : 0;
        }

        // Where Tab starts when nothing is focused: the innermost layer that owns the keyboard,
        // else the frame's own tree - which is where an app declares its global accelerators.
        uint32_t _focus_default_scope(_context_t *state, const _frame_t *frame)
        {
            uint32_t best = frame->root_layer_count ? frame->root_layers[0].element : 0;
            uint32_t best_number = 0;
            for (uint32_t root_index = 1; root_index < frame->root_layer_count; root_index++)
            {
                const _root_layer_t *root = &frame->root_layers[root_index];
                const _layer_state_t *layer = _layer(state, root->layer);
                if (!layer || !_layer_takes_focus(layer))
                {
                    continue;
                }
                if (root->layer_number >= best_number)
                {
                    best_number = root->layer_number;
                    best = root->element;
                }
            }
            return best;
        }

        // The tab stops of a scope's subtree in declaration order. A nested scope's items are
        // included: a scope traps the keyboard for what is *inside* it, and the trapping is done
        // by starting the walk at the focused item's innermost scope. `of` names an element to
        // locate on the way: `before` comes back as the number of stops ahead of it in the walk,
        // UINT32_MAX when it was never reached, which is how Tab moves on from an item that is
        // focusable without being a tab stop itself. **Whole or none**: a stop is an
        // item, so the room for every item is had first, and a refused one answers false, said,
        // with no stops - never a walk that skips some.
        static bool _collect_tab_stops_in(const _element_t *elements, const _item_record_t *items, uint32_t item_count, uint32_t scope, list_t<uint32_t> *stops, uint32_t of, uint32_t *before)
        {
            if (before)
            {
                *before = UINT32_MAX;
            }
            if (!scope)
            {
                return true;
            }
            if (!list_reserve_more(stops, item_count))
            {
                set_error("ui: the room for the tab stops was refused: the focus stays where it is");
                return false;
            }
            uint32_t node = scope;
            for (;;)
            {
                const _element_t *element = &elements[node];
                if (before && node == of)
                {
                    *before = stops->length;
                }
                if (node != scope && !element->hidden && element->item && element->item < item_count)
                {
                    const _item_record_t *record = &items[element->item];
                    if (record->id && record->options.tab_stop && !record->disabled)
                    {
                        list_push_reserved(stops) = node;
                    }
                }
                if (!element->hidden && element->first_child)
                {
                    node = element->first_child;
                    continue;
                }
                while (node != scope && !elements[node].next_sibling)
                {
                    node = elements[node].parent;
                }
                if (node == scope)
                {
                    break;
                }
                node = elements[node].next_sibling;
            }
            return true;
        }

        static bool _collect_tab_stops(const _frame_t *frame, uint32_t scope, list_t<uint32_t> *stops, uint32_t of = 0, uint32_t *before = nullptr)
        {
            return _collect_tab_stops_in(frame->elements, frame->items, frame->item_count, scope, stops, of, before);
        }

        // The same over the frame being ended, whose record is not written yet: what a modal
        // opened this frame hands the keyboard to before the frame is drawn.
        uint64_t _focus_first_declared(_builder_t *builder, uint32_t scope)
        {
            list_t<uint32_t> stops = {};
            list_init(&stops, &builder->allocator, 16);
            if (!_collect_tab_stops_in(builder->elements.data, builder->items.data, builder->items.length, scope, &stops, 0, nullptr))
            {
                return 0;
            }
            return stops.length ? builder->elements.data[stops.data[0]].id : 0;
        }

        // The outermost items of a scope's subtree: those with no item above them inside it.
        // What the chords are offered to when nothing is focused. Whole or none, as the tab stops.
        bool _collect_top_items(const _frame_t *frame, uint32_t scope, list_t<uint32_t> *items)
        {
            if (!scope)
            {
                return true;
            }
            if (!list_reserve_more(items, frame->item_count))
            {
                set_error("ui: the room for the outermost items was refused: the chord goes to none");
                return false;
            }
            uint32_t node = scope;
            for (;;)
            {
                const _element_t *element = &frame->elements[node];
                bool top = node != scope && !element->hidden && element->item != 0;
                if (top)
                {
                    list_push_reserved(items) = node;
                }
                if (!top && !element->hidden && element->first_child)
                {
                    node = element->first_child;
                    continue;
                }
                while (node != scope && !frame->elements[node].next_sibling)
                {
                    node = frame->elements[node].parent;
                }
                if (node == scope)
                {
                    break;
                }
                node = frame->elements[node].next_sibling;
            }
            return true;
        }

        uint64_t _focus_first(const _frame_t *frame, uint32_t scope, allocator_t *allocator)
        {
            list_t<uint32_t> stops = {};
            list_init(&stops, allocator, 16);
            if (!_collect_tab_stops(frame, scope, &stops))
            {
                return 0;
            }
            return stops.length ? frame->elements[stops.data[0]].id : 0;
        }

        // Tab and Shift+Tab: the next tab stop of the focused item's innermost scope, wrapping.
        void _focus_move(_context_t *state, const _frame_t *frame, bool forward, allocator_t *allocator)
        {
            uint64_t focused = state->interaction.focused;
            uint32_t element = focused ? _id_set_find(&frame->ids, focused) : 0;
            uint32_t scope = element ? _focus_scope_of(frame, element) : _focus_default_scope(state, frame);
            list_t<uint32_t> stops = {};
            list_init(&stops, allocator, 16);
            uint32_t before = UINT32_MAX;
            if (!_collect_tab_stops(frame, scope, &stops, element, &before) || !stops.length)
            {
                return;
            }
            uint32_t next = 0;
            if (before < stops.length && stops.data[before] == element) // the focused item is itself a tab stop: the one after it, wrapping
            {
                next = forward ? (before + 1 < stops.length ? before + 1 : 0) : (before > 0 ? before - 1 : stops.length - 1);
            }
            else if (before != UINT32_MAX) // focusable but no tab stop (clicked into): Tab carries on from where it sits
            {
                next = forward ? (before < stops.length ? before : 0) : (before > 0 ? before - 1 : stops.length - 1);
            }
            else // nothing focused, or focus is outside this scope: the first stop, or the last going back
            {
                next = forward ? 0 : stops.length - 1;
            }
            state->interaction.focused = frame->elements[stops.data[next]].id;
            state->interaction.show_focus = true;
        }

        // Spatial navigation: the nearest tab stop in the direction whose rectangle overlaps the
        // band projected from the focused one, scored by the distance along the axis and then by
        // how much of the band it covers. Nothing in the band leaves focus where it is.
        bool _focus_spatial(_context_t *state, const _frame_t *frame, application::key_t key, allocator_t *allocator)
        {
            uint64_t focused = state->interaction.focused;
            uint32_t element = focused ? _id_set_find(&frame->ids, focused) : 0;
            if (!element)
            {
                return false;
            }
            uint32_t axis = (key == application::key_t::left || key == application::key_t::right) ? 0 : 1;
            bool forward = key == application::key_t::right || key == application::key_t::down;
            rectangle_t from = frame->elements[element].rectangle;
            float32_t from_minimum[2] = {from.x, from.y};
            float32_t from_maximum[2] = {from.x + from.width, from.y + from.height};
            uint32_t scope = _focus_scope_of(frame, element);
            list_t<uint32_t> stops = {};
            list_init(&stops, allocator, 16);
            if (!_collect_tab_stops(frame, scope, &stops))
            {
                return false;
            }
            uint32_t best = 0;
            float32_t best_distance = 0.0f;
            float32_t best_overlap = 0.0f;
            for (uint32_t stop_index = 0; stop_index < stops.length; stop_index++)
            {
                uint32_t candidate = stops.data[stop_index];
                if (candidate == element)
                {
                    continue;
                }
                rectangle_t rectangle = frame->elements[candidate].rectangle;
                float32_t minimum_edge[2] = {rectangle.x, rectangle.y};
                float32_t maximum_edge[2] = {rectangle.x + rectangle.width, rectangle.y + rectangle.height};
                float32_t distance = forward ? minimum_edge[axis] - from_maximum[axis] : from_minimum[axis] - maximum_edge[axis];
                if (distance < 0.0f)
                {
                    continue; // behind, or overlapping along the axis
                }
                uint32_t across = 1 - axis;
                float32_t overlap = minimum(from_maximum[across], maximum_edge[across]) - maximum(from_minimum[across], minimum_edge[across]);
                if (overlap <= 0.0f)
                {
                    continue; // outside the band the focused rectangle projects
                }
                if (!best || distance < best_distance || (distance == best_distance && overlap > best_overlap))
                {
                    best = candidate;
                    best_distance = distance;
                    best_overlap = overlap;
                }
            }
            if (!best)
            {
                return false;
            }
            state->interaction.focused = frame->elements[best].id;
            state->interaction.show_focus = true;
            return true;
        }

        // The OS text input session: open on the focused item while it takes typing, moved as it
        // moves, closed when focus leaves it. Without a session SDL delivers no characters at
        // all and no IME can compose, which is the whole of the imgui engine's "the arrows
        // worked and typing did nothing".
        void _text_session(_builder_t *builder)
        {
            _context_t *state = builder->state;
            _interaction_t *interaction = &state->interaction;
            if (!handle_is_valid(state->window.handle))
            {
                interaction->text_input_id = 0;
                return;
            }
            uint64_t wanted = 0;
            rectangle_t area = {};
            if (interaction->focused)
            {
                for (uint32_t item_index = 1; item_index < builder->items.length; item_index++)
                {
                    const _item_record_t *record = &builder->items.data[item_index];
                    // ... which an item that only finds does not, while a payload is carried:
                    // it gives what is typed to the drag, as an item that
                    // takes no text does - so no session, no text made and nothing for an input
                    // method to compose over a list something is being carried across.
                    if (record->id == interaction->focused && record->options.text_input && !(record->options.type_ahead && _drag_carried(state)))
                    {
                        wanted = record->id;
                        area = builder->elements.data[record->element].rectangle;
                        break;
                    }
                }
            }
            // The OS's text input area is the window's points, a zoom's included:
            // the element's pixels over the context's scale, whatever scale it was solved at.
            float32_t scale = state->scale > 0.0f ? state->scale : 1.0f;
            rectangle_t points_area = {area.x / scale, area.y / scale, area.width / scale, area.height / scale};
            if (wanted != interaction->text_input_id)
            {
                if (interaction->text_input_id)
                {
                    application::stop_text_input(state->window);
                }
                if (wanted)
                {
                    application::start_text_input(state->window, points_area);
                }
                interaction->text_input_id = wanted;
                interaction->text_input_area = area;
                return;
            }
            if (!wanted)
            {
                return;
            }
            bool moved = fabsf(area.x - interaction->text_input_area.x) > 0.5f || fabsf(area.y - interaction->text_input_area.y) > 0.5f ||
                         fabsf(area.width - interaction->text_input_area.width) > 0.5f || fabsf(area.height - interaction->text_input_area.height) > 0.5f;
            if (moved)
            {
                application::set_text_input_area(state->window, points_area);
                interaction->text_input_area = area;
            }
        }
    } // namespace ui
} // namespace pyco
