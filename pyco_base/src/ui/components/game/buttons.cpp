// pyco_base/src/ui/components/game/buttons.cpp - the button, the toggle and the
// tabs.
//
// **The label moves with the lip and the face does not.** That one sentence is what makes a game
// button a different component rather than a tool button with a texture on it, and it is two
// paddings rather than an offset: `box_t::motion` is "ease into the place the solve gives you"
// and cannot carry one, so the content box takes `top = lip * weight[active]` and
// `bottom = lip * (1 - weight[active])`, which sum to a constant. The face's own box therefore
// keeps its size in every state and the hit box cannot move with the label - measured at three
// scales: two points of travel at every scale, the face the same size held
// and at rest.
//
// Everything else is the family's one rule: ask a name, fall through to a flat default, blend
// through the core's weights, and ask for `no_focus_ring` - the skin's focused face is the
// cursor, and the theme's ring over the top of it would fence every control in.

#include "internal.h"
#include <string.h>

namespace pyco
{
    namespace ui
    {
        namespace game
        {
            static float32_t _lip(float32_t asked)
            {
                if (asked < 0.0f)
                {
                    return 0.0f; // a button that does not move: a flat skin says so with a negative
                }
                return asked > 0.0f ? asked : GAME_PRESSED_OFFSET;
            }

            static event_t _item_event(const item_t &item)
            {
                event_t event = {};
                event.pressed = item.pressed;
                event.released = item.released;
                event.clicked = item.activated; // a click, Enter or Space, or south on a pad - the core routes all three the same way
                event.focus_gained = item.focus_gained;
                event.focus_lost = item.focus_lost;
                return event;
            }

            event_t button(builder_t builder, const char *label, const button_options_t &options, source_t source)
            {
                const theme_t &tokens = theme(builder);
                _metrics_t metrics = _metrics(builder);
                const char *name = options.style ? options.style : GAME_BUTTON;
                // with an id, the label is text, shown whole
                const char *visible = _label(builder, label, options.id).visible;
                style_t flat[CONTROL_STATE_COUNT];
                _flat_button(tokens, metrics, _primary_button(name), flat);

                box_t frame = {};
                frame.id = options.id ? options.id : label;
                frame.width = options.width;
                frame.height = _extent_unset(options.height) ? fixed(_game_height(builder)) : options.height;
                frame.direction = direction_t::row;
                frame.align_x = alignment_t::center;
                frame.align_y = alignment_t::center;
                frame.disabled = options.disabled;
                frame.overflow = overflow_t::clip; // a sliced face is the shape; a label longer than it is cut by it
                frame.source = source;
                item_t resolved = interaction(builder, frame);
                control_state_t state = _game_state(builder, frame, resolved);
                _game_face_t face = _game_face(builder, resolved.id, name, state, flat);
                frame.style = face.style;

                item_options_t gesture = {};
                gesture.tab_stop = _control_tab_stop(builder, options.disabled);
                gesture.no_focus_ring = true;
                gesture.cursor = application::cursor_t::pointer;
                gesture.role = role_t::button;
                gesture.label = *visible ? nullptr : options.tooltip;
                item_t pressed = begin_item(builder, frame, gesture, source);

                _begin_content(builder, face, _lip(options.pressed_offset), metrics.padding_x * GAME_PADDING_FACTOR, source);
                _content_mark(builder, options.sprite, options.figures, options.figure, source);
                _content_label(builder, visible, source);
                if (options.detail && *options.detail)
                {
                    // Pushed to the far edge by a growing spacer, exactly as a list row's is - the
                    // solver packs what follows against the end, so nothing measures anything.
                    spacer(builder);
                    ui::text(builder, options.detail, {.truncate = pyco::text::truncate_t::end, .id = "detail"}, source);
                }
                end_box(builder); // the content
                end_box(builder); // the face
                game::tooltip(builder, options.tooltip, {}, source);
                return _item_event(pressed);
            }

            event_t toggle(builder_t builder, const char *label, bool *value, const toggle_options_t &options, source_t source)
            {
                event_t event = {};
                if (!value)
                {
                    set_error("ui: game::toggle: a value is required");
                    return event;
                }
                const theme_t &tokens = theme(builder);
                _metrics_t metrics = _metrics(builder);
                const char *base = options.style ? options.style : GAME_TOGGLE;
                const char *name = *value ? _variant(builder, base, SUFFIX_CHECKED) : base;
                // with an id, the label is text, shown whole
                const char *visible = _label(builder, label, options.id).visible;
                style_t flat[CONTROL_STATE_COUNT];
                _flat_toggle(tokens, metrics, *value, flat);
                float32_t height = _game_height(builder);
                float32_t size = options.size > 0.0f ? options.size : height;

                // The row is the item - a press on the label toggles, as a check does everywhere
                // - and the square inside it carries the face. Only the label color is folded
                // into the row, so the square's fill does not paint the whole row.
                box_t row = {};
                row.id = options.id ? options.id : label;
                row.height = fixed(maximum(height, size));
                row.direction = direction_t::row;
                row.gap = points(metrics.spacing_x);
                row.align_y = alignment_t::center;
                row.disabled = options.disabled;
                row.source = source;
                item_t resolved = interaction(builder, row);
                control_state_t state = _game_state(builder, row, resolved);
                _game_face_t face = _game_face(builder, resolved.id, name, state, flat);
                row.style.text = face.style.text;

                item_options_t gesture = {};
                gesture.tab_stop = _control_tab_stop(builder, options.disabled);
                gesture.no_focus_ring = true;
                gesture.cursor = application::cursor_t::pointer;
                gesture.role = role_t::checkbox;
                gesture.label = *visible ? nullptr : options.tooltip;
                item_t item = begin_item(builder, row, gesture, source);

                style_t mark = face.style;
                mark.text = paint_t{}; // the square paints itself; the label's color is the row's
                box(builder, {.id = "box", .width = fixed(size), .height = fixed(size), .style = mark}, source);
                _content_label(builder, visible, source);
                end_box(builder);
                game::tooltip(builder, options.tooltip, {}, source);

                event = _item_event(item);
                if (item.activated)
                {
                    *value = !*value;
                    event.changed = true;
                }
                return event;
            }

            event_t tabs(builder_t builder, const char *const *labels, uint32_t count, uint32_t *selected, const tabs_options_t &options, source_t source)
            {
                event_t event = {};
                if (!labels || !selected)
                {
                    set_error("ui: game::tabs: labels and a selected index are required");
                    return event;
                }
                const theme_t &tokens = theme(builder);
                _metrics_t metrics = _metrics(builder);
                const char *base = options.style ? options.style : GAME_TAB;
                const char *chosen_name = _variant(builder, base, SUFFIX_SELECTED);
                style_t flat[CONTROL_STATE_COUNT];
                style_t flat_selected[CONTROL_STATE_COUNT];
                _flat_tab(tokens, metrics, false, flat);
                _flat_tab(tokens, metrics, true, flat_selected);

                box_t run = {};
                run.id = options.id ? options.id : "tabs";
                run.width = options.width;
                run.height = fixed(_game_height(builder));
                run.direction = direction_t::row;
                run.gap = options.gap.set ? options.gap : points(0.0f);
                run.disabled = options.disabled;
                run.source = source;
                begin_box(builder, run, source);
                for (uint32_t index = 0; index < count; index++)
                {
                    bool is_selected = index == *selected;
                    const char *label = labels[index] ? labels[index] : "";
                    box_t tab = {};
                    tab.id = label;
                    tab.key = index + 1; // two tabs may carry one label; the position is what tells them apart
                    tab.width = options.stretch ? grow() : fit();
                    tab.height = grow();
                    tab.direction = direction_t::row;
                    tab.align_x = alignment_t::center;
                    tab.align_y = alignment_t::center;
                    tab.disabled = options.disabled;
                    tab.overflow = overflow_t::clip;
                    tab.source = source;
                    item_t resolved = interaction(builder, tab);
                    control_state_t state = _game_state(builder, tab, resolved);
                    _game_face_t face = _game_face(builder, resolved.id, is_selected ? chosen_name : base, state, is_selected ? flat_selected : flat);
                    tab.style = face.style;

                    item_options_t gesture = {};
                    gesture.tab_stop = _control_tab_stop(builder, options.disabled);
                    gesture.no_focus_ring = true;
                    gesture.cursor = application::cursor_t::pointer;
                    gesture.role = role_t::tab;
                    // **A tab that is not in front comes forward under a drag**: a payload held
                    // over it, or carried onto it by the cursor, for DRAG_SPRING_DELAY - how a
                    // thing reaches a slot on another page of a bag. Any payload: the tab cannot
                    // know what the page behind it takes, as a dock's tab cannot.
                    gesture.drag_hover = !is_selected;
                    item_t item = begin_item(builder, tab, gesture, source);
                    _begin_content(builder, face, 0.0f, metrics.padding_x * GAME_PADDING_FACTOR, source);
                    _content_label(builder, _visible_label(builder, label), source);
                    end_box(builder);
                    end_box(builder);
                    // (Asked only of a tab that is not in front, here as well as where the tab asks
                    // for the dwell above: the frame after it comes forward it is still told the
                    // dwell, by the frame before's record, and would be chosen a second time.)
                    bool sprung = !is_selected && drag_sprung(builder, item);
                    if (item.activated || sprung)
                    {
                        event.chosen = true;
                        event.clicked = event.clicked || item.activated; // a spring is no click
                        if (*selected != index)
                        {
                            *selected = index;
                            event.changed = true;
                        }
                    }
                    if (item.focus_gained)
                    {
                        event.focus_gained = true;
                    }
                    if (item.focus_lost)
                    {
                        event.focus_lost = true;
                    }
                    if (item.pressed)
                    {
                        event.pressed = true;
                    }
                    if (item.released)
                    {
                        event.released = true;
                    }
                }
                end_box(builder);
                return event;
            }
        } // namespace game
    } // namespace ui
} // namespace pyco
