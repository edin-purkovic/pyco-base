// pyco_base/src/ui/components/sliders.cpp - a value on a track.
//
// Unlike a number field there is nowhere to scrub to: the handle is wherever the pointer is, so
// the value is a function of the pointer's position rather than of its travel. Pressing the track
// jumps the handle there and drags it; pressing the handle picks it up at the offset it was
// grabbed, so it does not snap under the pointer. A range slider is the same track with two
// handles that stop against each other - the one grabbed stays the one held.
//
// The arithmetic is the number field's (`_number_shape_t`): one `step` the handle lands on, the
// same decimals, the same clamp. What is new here is the geometry, and it is all local drawing
// into one item - a track, a fill, a handle - so a slider costs one element and no wrappers.

#include "internal.h"
#include <math.h>

namespace pyco
{
    namespace ui
    {
        constexpr float32_t SLIDER_HANDLE_FACTOR = 0.55f;    // of the control height
        constexpr float32_t SLIDER_THICKNESS_FACTOR = 0.16f; //
        constexpr float32_t SLIDER_VALUE_WIDTH = 72.0f;      // points the show_value field takes when the caller does not say
        constexpr uint32_t SLIDER_CHORDS = 6;

        // Where the handle's centre may travel, in the item's own points. The ends are half a
        // handle in from the edges so the handle stays inside the control.
        struct _track_t
        {
            float32_t left, right;
            float32_t middle;
            float32_t handle;
            float32_t thickness;
            float32_t width;
        };

        // `solved` is last frame's pixels and `factor` the scale they were solved at:
        // the item's or the element's, never this frame's, which is another number while a
        // zoom moves.
        static _track_t _slider_track(builder_t builder, rectangle_t solved, float32_t factor)
        {
            _metrics_t metrics = _metrics(builder);
            _track_t track = {};
            track.width = solved.width / factor;
            track.handle = (float32_t)(int32_t)(metrics.control_height * SLIDER_HANDLE_FACTOR);
            track.thickness = maximum(2.0f, (float32_t)(int32_t)(metrics.control_height * SLIDER_THICKNESS_FACTOR));
            track.left = track.handle * 0.5f;
            track.right = maximum(track.left, track.width - track.handle * 0.5f);
            track.middle = solved.height / factor * 0.5f;
            return track;
        }

        static float32_t _slider_position(const _track_t &track, const _number_shape_t &shape, float64_t value)
        {
            float64_t span = shape.maximum - shape.minimum;
            float64_t fraction = span > 0.0 ? clamp((value - shape.minimum) / span, 0.0, 1.0) : 0.0;
            return track.left + (float32_t)fraction * (track.right - track.left);
        }

        static float64_t _slider_value(const _track_t &track, const _number_shape_t &shape, float32_t x)
        {
            float32_t reach = track.right - track.left;
            float64_t fraction = reach > 0.0f ? clamp((float64_t)((x - track.left) / reach), 0.0, 1.0) : 0.0;
            float64_t value = shape.minimum + fraction * (shape.maximum - shape.minimum);
            if (shape.step > 0.0)
            {
                value = shape.minimum + floor((value - shape.minimum) / shape.step + 0.5) * shape.step; // the handle lands on multiples, counted from the low end
            }
            return _number_settle(shape, value);
        }

        // A track with no range is nothing to point at, so a slider that was given none takes
        // 0..1 - which is what a fraction is.
        static _number_shape_t _slider_shape(const slider_options_t &options, bool whole)
        {
            number_field_options_t numbers = {};
            numbers.minimum = options.minimum;
            numbers.maximum = options.maximum;
            numbers.step = options.step;
            numbers.decimals = options.decimals;
            _number_shape_t shape = _number_shape(numbers, whole);
            if (!shape.bounded)
            {
                shape.bounded = true;
                shape.minimum = 0.0;
                shape.maximum = 1.0;
            }
            return shape;
        }

        // Where a press grabbed the handle, so dragging moves it by the same offset instead of
        // snapping its centre under the pointer.
        struct _slider_state_t
        {
            float32_t grab; // points from the pointer to the handle's centre
        };

        static state_kind_t _slider_kind(context_t owner)
        {
            return register_state(owner, "ui.slider", sizeof(_slider_state_t), alignof(_slider_state_t), state_lifetime_t::while_declared);
        }

        static void _draw_bar(render_buffer_t buffer, const _track_t &track, const theme_t &tokens, float32_t from, float32_t to, float32_t alpha, bool invalid)
        {
            float32_t radius = track.thickness * 0.5f;
            style_t bar = {};
            bar.fill = solid(_fade(tokens.surface_active, alpha));
            bar.corner_radius = corners(radius);
            add_rect(buffer, {0.0f, track.middle - radius, track.width, track.thickness}, bar);
            if (to > from)
            {
                style_t filled = {};
                filled.fill = solid(_fade(invalid ? tokens.error : tokens.accent, alpha));
                filled.corner_radius = corners(radius);
                add_rect(buffer, {from, track.middle - radius, to - from, track.thickness}, filled);
            }
        }

        // `id` is the handle's own item, so a handle picked up ramps into its pressed color and a
        // range slider's two handles animate apart; 0 asks for no motion (a handle drawn for
        // something that is not an item of its own).
        static void _draw_handle(builder_t builder, uint64_t id, render_buffer_t buffer, const _track_t &track, const theme_t &tokens, float32_t x, control_state_t state, float32_t border_width, float32_t alpha, bool invalid)
        {
            color_t fill = invalid ? tokens.error
                                   : _state_fill(builder, id, state, tokens.accent, tokens.accent_hovered, tokens.accent_active, tokens.accent);
            style_t knob = {};
            knob.fill = solid(_fade(fill, alpha));
            knob.corner_radius = corners(track.handle * 0.5f);
            if (border_width > 0.0f)
            {
                knob.border = solid(_fade(tokens.border, alpha));
                knob.border_width = points(border_width);
            }
            add_rect(buffer, {x - track.handle * 0.5f, track.middle - track.handle * 0.5f, track.handle, track.handle}, knob);
        }

        // The ring follows the bar rather than the item's whole row: a slider is a line with a
        // handle on it, and a rectangle around the row is not what has the keyboard.
        static void _draw_focus_ring(render_buffer_t buffer, const _track_t &track, const theme_t &tokens)
        {
            float32_t width = maximum(tokens.focus_ring_width, 1.0f);
            float32_t radius = track.thickness * 0.5f + width;
            style_t ring = {};
            ring.border = solid(tokens.focus_ring);
            ring.border_width = points(width);
            ring.corner_radius = corners(radius);
            add_rect(buffer, {-width, track.middle - radius, track.width + width * 2.0f, radius * 2.0f}, ring);
        }

        // The keys a focused track takes. A slider without them is a control a keyboard user
        // can reach and not use, which is why every real one has had them since Motif.
        static uint32_t _slider_chords(chord_t *chords)
        {
            uint32_t count = 0;
            chords[count++] = {application::key_t::left, 0};
            chords[count++] = {application::key_t::right, 0};
            chords[count++] = {application::key_t::down, 0};
            chords[count++] = {application::key_t::up, 0};
            chords[count++] = {application::key_t::home, 0};
            chords[count++] = {application::key_t::end, 0};
            return count;
        }

        static bool _slider_keys(const item_t &item, const _number_shape_t &shape, float64_t *value)
        {
            float64_t moved = *value;
            for (uint32_t index = 0; index < item.key_count; index++)
            {
                switch (item.keys[index].key)
                {
                case application::key_t::left:
                case application::key_t::down:
                    moved -= shape.step;
                    break;
                case application::key_t::right:
                case application::key_t::up:
                    moved += shape.step;
                    break;
                case application::key_t::home:
                    moved = shape.minimum;
                    break;
                case application::key_t::end:
                    moved = shape.maximum;
                    break;
                default:
                    break;
                }
            }
            moved = _number_settle(shape, moved);
            bool changed = moved != *value;
            *value = moved;
            return changed;
        }

        // One handle's gesture: the value the pointer is asking for. The press decides whether
        // it landed on the handle - which is then picked up where it was grabbed - or on the
        // track, which puts the handle under the pointer and drags from there.
        static bool _slider_gesture(builder_t builder, const item_t &item, const _track_t &track, const _number_shape_t &shape, float32_t handle_x, float32_t origin, float64_t *value)
        {
            if (!item.pressed && !item.held)
            {
                return false;
            }
            state_kind_t kind = _slider_kind(context(builder));
            _slider_state_t *slider = (_slider_state_t *)write_state(builder, item.id, kind);
            if (!slider)
            {
                return false; // its room was refused and the frame abandoned: the value as it was
            }
            float32_t pointer = item.pointer.x / item.scale + origin; // last frame's pixels, by the scale they were solved at
            if (item.pressed)
            {
                slider->grab = fabsf(pointer - handle_x) <= track.handle * 0.5f ? handle_x - pointer : 0.0f;
            }
            float64_t asked = _slider_value(track, shape, pointer + slider->grab);
            bool changed = asked != *value;
            *value = asked;
            return changed;
        }

        static number_field_options_t _slider_value_options(const slider_options_t &options, const _number_shape_t &shape, float32_t width, float64_t low, float64_t high)
        {
            number_field_options_t field = {};
            field.minimum = low;
            field.maximum = high;
            field.step = shape.step;
            field.decimals = shape.decimals;
            field.unit = options.unit;
            field.width = width;
            field.read_only = options.read_only;
            field.invalid = options.invalid;
            field.disabled = options.disabled;
            return field; // the read-out is an ordinary number field: it scrubs and it takes typing, which is what makes it worth the room
        }

        // The row a slider occupies: the track, the number field on the end when asked for,
        // and the label after both.
        struct _slider_row_t
        {
            float32_t track_width; // points, 0 = the track grows into what is left
            float32_t value_width;
            const char *label;
        };

        static _slider_row_t _begin_slider_row(builder_t builder, const char *label, uint64_t key, const slider_options_t &options, bool pair, source_t source)
        {
            _metrics_t metrics = _metrics(builder);
            _slider_row_t row = {};
            row.value_width = options.show_value ? (options.value_width > 0.0f ? options.value_width : SLIDER_VALUE_WIDTH * (pair ? 2.0f : 1.0f)) : 0.0f;
            _label_t named = _label(builder, label, options.id, key);
            const char *visible = named.visible;
            row.label = visible && visible[0] ? visible : nullptr;

            box_t outer = {};
            outer.id = named.id;
            outer.key = named.key;
            outer.direction = direction_t::row;
            outer.width = options.width > 0.0f ? fixed(options.width) : grow();
            outer.height = fixed(metrics.control_height);
            outer.gap = points(metrics.spacing_x);
            outer.align_y = alignment_t::center;
            outer.disabled = options.disabled;
            outer.source = source;
            begin_box(builder, outer, source);
            return row;
        }

        static void _end_slider_row(builder_t builder, const _slider_row_t &row, source_t source)
        {
            if (row.label)
            {
                text(builder, row.label, {.source = source}, source);
            }
            end_box(builder);
        }

        static field_event_t _slider(builder_t builder, const char *label, float64_t *value, const slider_options_t &options, bool whole, source_t source)
        {
            field_event_t event = {};
            if (!value)
            {
                set_error("ui: slider: a value is required");
                return event;
            }
            const theme_t &tokens = theme(builder);
            _metrics_t metrics = _metrics(builder);
            _number_shape_t shape = _slider_shape(options, whole);
            *value = _number_settle(shape, *value);

            _slider_row_t row = _begin_slider_row(builder, label, options.key, options, false, source);
            box_t bar = {};
            bar.id = "track";
            bar.width = grow();
            bar.height = grow();
            bar.source = source;
            chord_t chords[SLIDER_CHORDS];
            uint32_t chord_count = _slider_chords(chords);
            item_options_t gesture = {};
            gesture.focusable = !options.disabled;
            gesture.tab_stop = !options.disabled;
            gesture.no_focus_ring = true; // the ring follows the bar, drawn below
            gesture.no_activation_keys = true;
            // The hand, as on any control a press acts on - and not the scrub's resize_ew,
            // which says "drag sideways for as far as you like" about a control that has no
            // track to drag along. A press on a slider's track jumps the handle to it; a
            // read-only one answers nothing, so it points at nothing.
            gesture.cursor = options.read_only ? application::cursor_t::arrow : application::cursor_t::pointer;
            gesture.role = role_t::slider;
            gesture.label = row.label;
            if (!options.read_only && !options.disabled)
            {
                gesture.buttons = POINTER_BUTTON_LEFT;
                gesture.focus_keys = chords; // every frame: the frame the keyboard arrives in is routed by this one's
                gesture.focus_key_count = chord_count;
            }
            item_t track_item = item(builder, bar, gesture, source);
            bool disabled = track_item.state == control_state_t::disabled;
            _track_t track = _slider_track(builder, track_item.rectangle, track_item.scale);
            float32_t handle_x = _slider_position(track, shape, *value);
            if (!options.read_only && !disabled)
            {
                if (_slider_gesture(builder, track_item, track, shape, handle_x, 0.0f, value))
                {
                    event.changed = true;
                    handle_x = _slider_position(track, shape, *value);
                }
                if (_slider_keys(track_item, shape, value))
                {
                    event.changed = true;
                    event.committed = true; // a key is a whole edit, unlike a drag's step
                    handle_x = _slider_position(track, shape, *value);
                }
                if (track_item.released)
                {
                    event.committed = true; // the gesture is the edit, as a scrub is
                }
            }
            event.activated = track_item.focus_gained;
            event.deactivated = track_item.focus_lost;

            float32_t alpha = disabled ? _disabled_alpha() : 1.0f;
            render_buffer_t buffer = element_render(builder, track_item.element);
            _draw_bar(buffer, track, tokens, 0.0f, handle_x, alpha, options.invalid);
            if (track_item.show_focus || track_item.state == control_state_t::focused)
            {
                _draw_focus_ring(buffer, track, tokens);
            }
            _draw_handle(builder, track_item.id, buffer, track, tokens, handle_x, track_item.state, metrics.border_width, alpha, options.invalid);

            if (options.show_value)
            {
                field_event_t typed = number_field(builder, "##value", value, _slider_value_options(options, shape, row.value_width, shape.minimum, shape.maximum), source);
                event.changed = event.changed || typed.changed;
                event.committed = event.committed || typed.committed;
                event.cancelled = event.cancelled || typed.cancelled;
            }
            _end_slider_row(builder, row, source);
            return event;
        }

        field_event_t slider(builder_t builder, const char *label, float64_t *value, const slider_options_t &options, source_t source)
        {
            return _slider(builder, label, value, options, false, options.source.file ? options.source : source);
        }

        field_event_t slider(builder_t builder, const char *label, float32_t *value, const slider_options_t &options, source_t source)
        {
            if (!value)
            {
                set_error("ui: slider: a value is required");
                return {};
            }
            float64_t wide = (float64_t)*value;
            field_event_t event = _slider(builder, label, &wide, options, false, options.source.file ? options.source : source);
            *value = (float32_t)wide;
            return event;
        }

        field_event_t slider(builder_t builder, const char *label, int32_t *value, const slider_options_t &options, source_t source)
        {
            if (!value)
            {
                set_error("ui: slider: a value is required");
                return {};
            }
            float64_t wide = (float64_t)*value;
            field_event_t event = _slider(builder, label, &wide, options, true, options.source.file ? options.source : source);
            *value = (int32_t)clamp(wide, (float64_t)INT32_MIN, (float64_t)INT32_MAX);
            return event;
        }

        field_event_t range_slider(builder_t builder, const char *label, float32_t *low, float32_t *high, const slider_options_t &options, source_t source)
        {
            field_event_t event = {};
            if (!low || !high)
            {
                set_error("ui: range_slider: both ends are required");
                return event;
            }
            source_t where = options.source.file ? options.source : source;
            const theme_t &tokens = theme(builder);
            _metrics_t metrics = _metrics(builder);
            _number_shape_t shape = _slider_shape(options, false);
            float64_t low_value = _number_settle(shape, (float64_t)*low);
            float64_t high_value = _number_settle(shape, (float64_t)*high);

            _slider_row_t row = _begin_slider_row(builder, label, options.key, options, true, where); // two read-outs share the room, so the default is twice one field's
            // The two hit targets are the track, split where the handles are: whichever handle
            // is nearer takes the press. Neither can be dragged past the other - it stops
            // against it, so the one grabbed stays the one held.
            box_t pair = {};
            pair.id = "track";
            pair.width = grow();
            pair.height = grow();
            pair.direction = direction_t::row;
            pair.source = where;
            // Asked before the box is opened: inside it, id(builder, "track") is seeded by the
            // container itself and would answer about a child that does not exist.
            element_result_t track_was = element_result(builder, id(builder, "track"));
            _track_t track = _slider_track(builder, track_was.rectangle, track_was.scale);
            element_t container = begin_box(builder, pair, where);
            float32_t low_x = _slider_position(track, shape, low_value);
            float32_t high_x = _slider_position(track, shape, high_value);
            float32_t split = clamp((low_x + high_x) * 0.5f, 0.0f, track.width);

            item_options_t gesture = {};
            gesture.focusable = !options.disabled;
            gesture.no_focus_ring = true;
            gesture.no_activation_keys = true;
            gesture.cursor = options.read_only ? application::cursor_t::arrow : application::cursor_t::pointer;
            gesture.role = role_t::slider;
            gesture.buttons = options.read_only || options.disabled ? 0 : POINTER_BUTTON_LEFT;
            item_t low_item = item(builder, {.id = "low", .width = fixed(split), .height = grow(), .source = where}, gesture, where);
            item_t high_item = item(builder, {.id = "high", .width = grow(), .height = grow(), .source = where}, gesture, where);
            bool disabled = low_item.state == control_state_t::disabled;
            if (!options.read_only && !disabled)
            {
                if (_slider_gesture(builder, low_item, track, shape, low_x, 0.0f, &low_value))
                {
                    low_value = minimum(low_value, high_value);
                    event.changed = true;
                }
                if (_slider_gesture(builder, high_item, track, shape, high_x, split, &high_value))
                {
                    high_value = maximum(high_value, low_value);
                    event.changed = true;
                }
                event.committed = low_item.released || high_item.released;
            }
            low_x = _slider_position(track, shape, low_value);
            high_x = _slider_position(track, shape, high_value);
            *low = (float32_t)low_value;
            *high = (float32_t)high_value;

            float32_t alpha = disabled ? _disabled_alpha() : 1.0f;
            render_buffer_t buffer = element_render(builder, container);
            _draw_bar(buffer, track, tokens, low_x, high_x, alpha, options.invalid);
            _draw_handle(builder, low_item.id, buffer, track, tokens, low_x, low_item.state, metrics.border_width, alpha, options.invalid);
            _draw_handle(builder, high_item.id, buffer, track, tokens, high_x, high_item.state, metrics.border_width, alpha, options.invalid);
            end_box(builder);

            if (options.show_value)
            {
                // Both ends, each its own field: the promise is that show_value takes typing,
                // and a read-out that only showed the span would not keep it. Each holds the
                // other's end as its limit, so a typed value cannot cross over any more than a
                // dragged one can.
                float32_t each = maximum((row.value_width - metrics.spacing_x) * 0.5f, metrics.control_height);
                field_event_t low_typed = number_field(builder, "##low", &low_value, _slider_value_options(options, shape, each, shape.minimum, high_value), where);
                field_event_t high_typed = number_field(builder, "##high", &high_value, _slider_value_options(options, shape, each, low_value, shape.maximum), where);
                event.changed = event.changed || low_typed.changed || high_typed.changed;
                event.committed = event.committed || low_typed.committed || high_typed.committed;
                event.cancelled = event.cancelled || low_typed.cancelled || high_typed.cancelled;
                *low = (float32_t)low_value;
                *high = (float32_t)high_value;
            }
            _end_slider_row(builder, row, where);
            return event;
        }
    } // namespace ui
} // namespace pyco
