// pyco_base/src/ui/components/game/lists.cpp - the pad's control.
//
// A list row is the core's item with `tab_stop`, and nothing more: spatial navigation walks the
// rows, south is Enter and activates one, and the component never learns a pad exists. What the
// family adds is the **cursor**, which is the picture a skin owns (`game.list.cursor`) - drawn in
// the focused row's own leading gutter as an absolute child of that row rather than as a sibling
// placed from its rectangle, because a sibling would be a frame late every time a row's height
// changed and would need the list to measure what the solver already knows.
//
// **The list keeps nothing.** `end_list` reports which row the cursor is on and which was chosen
// this frame; the selection is the caller's, as every value here is. `list_t` is the frame record
// the three calls hand each other - born at `begin_list`, dead at `end_list`, owning nothing -
// because the state store hands a writer a *copy* applied at `end` and therefore cannot carry
// anything within one frame, which is the same reason `properties_t` is the caller's struct.
//
// Two rules are subtler than they look.
//
// **Wrap-around is two chords and not a navigation of its own.** Spatial navigation already
// walks the rows; all that is missing at the ends is somewhere to go. So the first row declares
// Up and the last declares Down - and only when `wrap` asks - which leaves every row in between
// to the core. The count is last frame's, from the store, which is exactly the one-frame rule
// every item option already follows.
//
// **Cancel is off by default.** East and Escape are the core's path to the innermost layer, and a
// chord declared is a chord taken - so a list inside a dialog must leave them alone or the dialog
// can never be dismissed from a pad. A pause menu that wants "back" asks for it.

#include "internal.h"

namespace pyco
{
    namespace ui
    {
        namespace game
        {
            static const chord_t LIST_UP = {application::key_t::up, 0};
            static const chord_t LIST_DOWN = {application::key_t::down, 0};
            static const chord_t LIST_ESCAPE = {application::key_t::escape, 0};

            struct _list_state_t
            {
                uint32_t count; // last frame's, which is what says who the last row is
            };

            static state_kind_t _list_kind(builder_t builder)
            {
                return register_state(context(builder), "ui.game.list", sizeof(_list_state_t), alignof(_list_state_t), state_lifetime_t::while_declared);
            }

            list_t begin_list(builder_t builder, const list_options_t &options, source_t source)
            {
                const theme_t &tokens = theme(builder);
                _metrics_t metrics = _metrics(builder);
                list_t list = {};
                list._focused = NO_ROW;
                list._chosen = NO_ROW;
                list._cursor_width = options.cursor_width > 0.0f ? options.cursor_width : GAME_CURSOR_WIDTH;
                list._cursor_style = options.cursor_style ? options.cursor_style : GAME_LIST_CURSOR;
                list._no_cursor = options.no_cursor;
                list._wrap = options.wrap;
                list._cancel = options.cancel;
                list._scroll = options.scroll;

                box_t well = {};
                well.id = options.id ? options.id : "list";
                well.width = options.width;
                well.height = options.height;
                well.direction = direction_t::column;
                well.gap = options.gap.set ? options.gap : points(0.0f);
                well.padding = _edges_set(options.padding) ? options.padding : edges(metrics.spacing_y * 0.5f);
                well.overflow = options.scroll ? overflow_t::scroll_y : overflow_t::visible;
                well.scrollbars = options.scroll;
                // **No focus scope unless the caller asks.** A list is the pad's control, and a
                // list that trapped the pad would be exactly the one thing it must never be: a
                // menu screen with a Back button under the list could not be reached from the
                // last row, because Down would do nothing at all. Spatial navigation walks out
                // of a list the same way it walks into it, and `trap_focus` is for the list that
                // owns the whole screen.
                well.focus_scope = options.trap_focus;
                well.style = _game_style(builder, options.style ? options.style : GAME_PANEL_INSET, _flat_inset(tokens, metrics));
                well.source = source;
                item_t resolved = interaction(builder, well);
                list._id = resolved.id;

                const _list_state_t *stored = (const _list_state_t *)state(builder, resolved.id, _list_kind(builder));
                list._previous_count = stored ? stored->count : 0;

                item_options_t gesture = {};
                gesture.no_focus_ring = true;
                // Declared only while nothing is open on top of the layer this list sits in: a
                // chord on an item is routed before the core dismisses a layer, so a list that
                // took Escape unconditionally would answer the dismissal of a menu opened over
                // it. The same question `begin_modal`'s own chords ask.
                // At the frame (layer 0) the routing walk is itself the guard: a chord is routed
                // from the focused element outward through its ancestors, and a layer that holds
                // the keyboard is never walked out of - so a list in the frame cannot take
                // Escape from a dialog over it. Inside a layer the question is the ordinary one.
                uint64_t layer = current_layer(builder);
                if (options.cancel && (!layer || is_innermost_layer(builder, layer)))
                {
                    gesture.keys = &LIST_ESCAPE;
                    gesture.key_count = 1;
                }
                item_t item = begin_item(builder, well, gesture, source);
                list._cancelled = key(item, LIST_ESCAPE);
                return list;
            }

            event_t row(builder_t builder, list_t *list, const char *label, const row_options_t &options, source_t source)
            {
                event_t event = {};
                if (!list)
                {
                    set_error("ui: game::row: a list is required");
                    return event;
                }
                const theme_t &tokens = theme(builder);
                _metrics_t metrics = _metrics(builder);
                // with an id, the label is text, shown whole
                const char *visible = _label(builder, label, options.id).visible;
                uint32_t index = list->_count++;
                float32_t height = _game_height(builder);
                float32_t gutter = list->_no_cursor ? 0.0f : list->_cursor_width + metrics.spacing_x;
                style_t flat[CONTROL_STATE_COUNT];
                _flat_row(tokens, metrics, flat);

                box_t row = {};
                row.id = options.id ? options.id : label;
                row.width = grow();
                row.height = fixed(height);
                row.direction = direction_t::row;
                row.gap = points(metrics.spacing_x);
                row.align_y = alignment_t::center;
                row.padding = {points(metrics.padding_x + gutter), {}, points(metrics.padding_x), {}};
                row.disabled = options.disabled;
                row.source = source;
                item_t resolved = interaction(builder, row);
                control_state_t state_kind = _game_state(builder, row, resolved);
                _game_face_t face = _game_face(builder, resolved.id, options.style ? options.style : GAME_LIST_ROW, state_kind, flat);
                row.style = face.style;

                // The two ends of a wrapping list are the only rows that take a direction: every
                // row between them is walked by the core's spatial navigation, which is the whole
                // point of a row being an ordinary tab stop.
                const chord_t *wrap_chord = nullptr;
                if (list->_wrap && !options.disabled)
                {
                    if (index == 0)
                    {
                        wrap_chord = &LIST_UP;
                    }
                    else if (list->_previous_count && index + 1 == list->_previous_count)
                    {
                        wrap_chord = &LIST_DOWN;
                    }
                }
                item_options_t gesture = {};
                gesture.tab_stop = _control_tab_stop(builder, options.disabled);
                gesture.no_focus_ring = true;
                gesture.cursor = application::cursor_t::pointer;
                gesture.role = role_t::list_item;
                gesture.keys = wrap_chord;
                gesture.key_count = wrap_chord ? 1 : 0;
                item_t item = begin_item(builder, row, gesture, source);

                if (index == 0)
                {
                    list->_first_id = item.id;
                    if (wrap_chord && key(item, LIST_UP))
                    {
                        list->_wrap_to_last = true;
                    }
                }
                list->_last_id = item.id;
                if (wrap_chord == &LIST_DOWN && key(item, LIST_DOWN))
                {
                    list->_wrap_to_first = true;
                }

                // The mark belongs to the focus and not to a face: a row that has the keyboard
                // keeps it while the pointer hovers it, and a scope that forces `focused` draws
                // it too, since that is the only way a gallery or a golden pictures the mark at
                // all (the flat half of `game_page` has no keyboard to focus with).
                if (!list->_no_cursor && (item.focused || state_kind == control_state_t::focused))
                {
                    // In the row's own leading gutter, which the row gave up its padding for -
                    // a negative offset from the content origin, so the mark is beside the row's
                    // content rather than inside it.
                    float32_t mark = list->_cursor_width;
                    box(builder, {.id = "cursor", .width = fixed(mark), .height = fixed(mark), .position = position_t::absolute, .offset = {-gutter, (height - mark) * 0.5f}, .style = _game_style(builder, list->_cursor_style, _flat_cursor(tokens, metrics))}, source);
                }
                _content_mark(builder, options.sprite, options.figures, options.figure, source);
                _content_label(builder, visible, source);
                if (options.detail && *options.detail)
                {
                    spacer(builder);
                    ui::text(builder, options.detail, {.truncate = pyco::text::truncate_t::end}, source);
                }
                end_box(builder);

                event.pressed = item.pressed;
                event.released = item.released;
                event.clicked = item.activated;
                event.focus_gained = item.focus_gained;
                event.focus_lost = item.focus_lost;
                if (item.focused)
                {
                    list->_focused = index;
                }
                if (item.focus_gained)
                {
                    list->_focus_changed = true;
                }
                if (item.activated)
                {
                    event.chosen = true;
                    list->_chosen = index;
                    list->_chosen_this_frame = true;
                }
                return event;
            }

            list_event_t end_list(builder_t builder, list_t *list)
            {
                list_event_t event = {};
                if (!list)
                {
                    set_error("ui: game::end_list: a list is required");
                    return event;
                }
                // The wrap is answered here because only here are both ends known: a focus
                // request lands at `end`, so it is the same frame either way.
                if (list->_wrap_to_last && list->_last_id)
                {
                    focus(builder, list->_last_id, focus_reason_t::keyboard);
                }
                else if (list->_wrap_to_first && list->_first_id)
                {
                    focus(builder, list->_first_id, focus_reason_t::keyboard);
                }
                end_box(builder); // the well

                state_kind_t kind = _list_kind(builder);
                const _list_state_t *stored = (const _list_state_t *)state(builder, list->_id, kind);
                if (!stored || stored->count != list->_count)
                {
                    _list_state_t *write = (_list_state_t *)write_state(builder, list->_id, kind);
                    if (write)
                    {
                        write->count = list->_count;
                    }
                }

                event.focused = list->_focused;
                event.chosen = list->_chosen;
                event.focus_changed = list->_focus_changed;
                event.chosen_this_frame = list->_chosen_this_frame;
                event.cancelled = list->_cancelled;
                return event;
            }
        } // namespace game
    } // namespace ui
} // namespace pyco
