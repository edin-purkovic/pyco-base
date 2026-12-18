// pyco_base/src/ui/components/numbers.cpp - a number in a field.
//
// One control with two halves. Idle it is a surface that scrubs: the pointer is grabbed for the
// gesture, hidden and free of the window's edges, and the value is a pure function of the total
// travel since the press - back off a clamp and it releases instead of winding up. A press that
// never moved is a click, and a click hands the field to the editing element with the value
// selected, so the same control is the one you feel and the one you type into.
//
// On the imgui engine the grab, the hide and putting the pointer back were this component's, and
// so was the travel (accumulated from application::mouse_delta, because the value it writes must
// never find its way back in). Here they are the core's: `drag` with `relative_pointer` says all
// of it, and `item_t::drag_total` is the travel since the press whether or not the threshold has
// been passed yet. What is left is the arithmetic - what a step is, how the value reads, where
// the clamps are - and that is what the four overloads share.

#include "internal.h"
#include <float.h> // FLT_MAX, DBL_MAX: a field's range
#include <math.h>
#include <string.h>

namespace pyco
{
    namespace ui
    {
        constexpr float32_t NUMBER_DRAG_THRESHOLD = 3.0f;  // points of travel before a press is a scrub rather than a click
        constexpr float32_t NUMBER_POINTS_PER_STEP = 4.0f; // travel one step costs at the default sensitivity
        constexpr float32_t NUMBER_FINE = 10.0f;           // shift: a step costs ten times the travel
        constexpr float32_t NUMBER_COARSE = 0.1f;          // control: a tenth of it
        constexpr uint32_t NUMBER_MAXIMUM_DECIMALS = 6;

        // ---- the arithmetic ----------------------------------------------------------------

        // The places `step` needs to be written exactly - 0.25 -> 2, 5 -> 0 - so one option
        // drives both the increment and how the value reads, and `step = 1` is how a floating
        // point field shows no decimals.
        static uint32_t _decimals_for_step(float64_t step)
        {
            float64_t scaled = fabs(step);
            for (uint32_t places = 0; places < NUMBER_MAXIMUM_DECIMALS; places++)
            {
                if (fabs(scaled - floor(scaled + 0.5)) < 1e-9)
                {
                    return places;
                }
                scaled *= 10.0;
            }
            return NUMBER_MAXIMUM_DECIMALS;
        }

        _number_shape_t _number_shape(const number_field_options_t &options, bool whole)
        {
            _number_shape_t shape = {};
            shape.whole = whole;
            shape.bounded = options.maximum != options.minimum;
            shape.minimum = shape.bounded ? minimum(options.minimum, options.maximum) : 0.0;
            shape.maximum = shape.bounded ? maximum(options.minimum, options.maximum) : 0.0;
            if (options.step > 0.0)
            {
                shape.step = options.step;
                shape.decimals = options.decimals > 0 ? options.decimals : _decimals_for_step(options.step);
            }
            else
            {
                shape.decimals = options.decimals > 0 ? options.decimals : (whole ? 0u : 3u);
                shape.step = whole ? 1.0 : pow(10.0, -(float64_t)shape.decimals);
            }
            if (whole)
            {
                shape.step = maximum(1.0, floor(shape.step + 0.5)); // a whole-number field cannot step by a fraction
                shape.decimals = 0;
            }
            return shape;
        }

        float64_t _number_settle(const _number_shape_t &shape, float64_t value)
        {
            if (shape.whole)
            {
                value = floor(value + 0.5);
            }
            if (shape.bounded)
            {
                value = clamp(value, shape.minimum, shape.maximum);
            }
            return value;
        }

        // Never snprintf: a German locale would write "1,5" and the parse back would read 1.
        void _number_text(const _number_shape_t &shape, float64_t value, char *text, size_t capacity)
        {
            if (shape.whole)
            {
                float64_to_string(text, capacity, floor(value + 0.5), 0);
                return;
            }
            float64_to_string(text, capacity, value, shape.decimals);
        }

        // What may be typed into a number: the characters, not the grammar - what is not a
        // number at all simply does not parse, and until it does the value stands. A paste
        // keeps the characters it can and refuses only when nothing is left.
        static bool _number_accepts(char character, bool whole)
        {
            if (character >= '0' && character <= '9')
            {
                return true;
            }
            if (character == '-' || character == '+')
            {
                return true;
            }
            return !whole && (character == '.' || character == 'e' || character == 'E');
        }

        static pyco::text::filter_answer_t _number_filtered(string_t inserted, string_t *replacement, allocator_t *scratch, bool whole)
        {
            uint32_t kept = 0;
            for (uint32_t index = 0; index < inserted.length; index++)
            {
                kept += _number_accepts(inserted.data[index], whole) ? 1 : 0;
            }
            if (kept == inserted.length)
            {
                return pyco::text::filter_answer_t::accepted;
            }
            if (!kept)
            {
                return pyco::text::filter_answer_t::declined;
            }
            // the kept characters' room, asked: what was typed or pasted, any length
            char *filtered = (char *)allocate(scratch, (size_t)kept + 1);
            if (!filtered)
            {
                set_error("ui: a number field's filter: the room for %u character(s) was refused", kept);
                return pyco::text::filter_answer_t::refused;
            }
            uint32_t written = 0;
            for (uint32_t index = 0; index < inserted.length; index++)
            {
                if (_number_accepts(inserted.data[index], whole))
                {
                    filtered[written++] = inserted.data[index];
                }
            }
            filtered[written] = 0;
            *replacement = {filtered, written};
            return pyco::text::filter_answer_t::accepted;
        }

        static pyco::text::filter_answer_t _number_filter_any(void *user_data, string_t inserted, string_t *replacement, allocator_t *scratch)
        {
            PYCO_UNUSED(user_data);
            return _number_filtered(inserted, replacement, scratch, false);
        }

        static pyco::text::filter_answer_t _number_filter_whole(void *user_data, string_t inserted, string_t *replacement, allocator_t *scratch)
        {
            PYCO_UNUSED(user_data);
            return _number_filtered(inserted, replacement, scratch, true);
        }

        pyco::text::filter_t _number_filter(bool whole) { return {whole ? _number_filter_whole : _number_filter_any, nullptr}; }

        // ---- the field ---------------------------------------------------------------------

        // What survives a frame and is not the caller's value: which half the field is in, and
        // the value the scrub began at. The text the editor half types into is not here: a
        // number is a value that is not text, typed as text, and that rule's own function keeps
        // it (`_typed_value`, fields.cpp) - the text, the value the field last left, and the one
        // Escape goes back to.
        struct _number_state_t
        {
            float64_t start_value;
            bool editing;
        };

        static state_kind_t _number_kind(context_t owner)
        {
            return register_state(owner, "ui.number", sizeof(_number_state_t), alignof(_number_state_t), state_lifetime_t::while_declared);
        }

        // The sensitivity a scrub is running at: shift is fine, control is coarse. It is the
        // travel a step costs that changes, never the step itself, so a whole-number field
        // stays whole however slowly it is dragged.
        static float32_t _sensitivity(builder_t builder)
        {
            uint32_t held = modifiers(builder);
            if (held & application::MODIFIER_SHIFT)
            {
                return NUMBER_FINE;
            }
            return (held & application::MODIFIER_CONTROL) ? NUMBER_COARSE : 1.0f;
        }

        static _field_decorations_t _number_decorations(const number_field_options_t &options)
        {
            _field_decorations_t decorations = {};
            decorations.leading_set = options.leading_set;
            decorations.leading_icon = options.leading_icon;
            decorations.leading_text = options.leading_text;
            decorations.trailing_text = options.unit;
            decorations.steppers = options.steppers && !options.read_only;
            // A number field is a scrub, and it is one control from its border in: the frame
            // says what the value inside it says, rather than promising a caret over the few
            // points of padding around it. A text_only field has no scrub and is a text field.
            decorations.gesture = options.text_only ? _field_gesture_t::types : _field_gesture_t::scrubs;
            decorations.invalid = options.invalid;
            decorations.read_only = options.read_only;
            decorations.disabled = options.disabled;
            decorations.accent_line = options.accent_line;
            return decorations;
        }

        // What the editor half hands `_typed_value`: the number as its field prints it, and a
        // text as the number it means - read **and settled**, so the value the field writes is
        // always one it would accept (whole where it is whole, inside its bounds), on every key
        // that changed the text. What is being typed is the person's and is shown as typed either
        // way: "300" stays "300" over a value held at 255 until the keyboard leaves.
        static void _number_print(const void *value, char *text, size_t capacity, void *user_data)
        {
            _number_text(*(const _number_shape_t *)user_data, *(const float64_t *)value, text, capacity);
        }

        static bool _number_parse(const char *text, void *value, void *user_data)
        {
            float64_t parsed = 0.0;
            // "-", "1e": not a number yet, and until it is one the value stands. **The parse answers what strtod reads**:
            // a NaN is refused as not a number - no keyboard reaches one, the field's filter letting no
            // letter through, but the door is asked - and a decimal past a double's range, an infinity to strtod, is a
            // number too large: held to the end of the range by its sign, as the field's bound and its type then hold it,
            // so a person who types a number too large gets the largest, whatever its digits.
            if (!string_to_float64(text, &parsed) || isnan(parsed))
            {
                return false;
            }
            if (isinf(parsed))
            {
                parsed = parsed > 0.0 ? DBL_MAX : -DBL_MAX;
            }
            *(float64_t *)value = _number_settle(*(const _number_shape_t *)user_data, parsed);
            return true;
        }

        // The whole field, over a float64. The overloads below are the only thing that knows
        // what the caller's number actually is.
        static field_event_t _number_field(builder_t builder, const char *label, float64_t *value, const number_field_options_t &options, bool whole, source_t source)
        {
            field_event_t event = {};
            if (!value)
            {
                set_error("ui: number_field: a value is required");
                return event;
            }
            context_t owner = context(builder);
            state_kind_t kind = _number_kind(owner);
            _number_shape_t shape = _number_shape(options, whole);
            _label_t named = _label(builder, label, options.id, options.key);
            uint64_t value_id = child_id(id(builder, named.id, named.key), "value");
            const _number_state_t *before = (const _number_state_t *)state(builder, value_id, kind);
            bool editing = options.text_only || (before && before->editing);
            // A property row's label drives the number in its cell. The row marks the cell it
            // opens and this answers with the element a scrub lands on; the core does the rest
            // (`item_options_t::drag_target`), so the scrub below cannot tell a label-driven
            // drag from its own - which is right: the value is what is being dragged, whoever
            // grabbed it. Asked here, before this control opens a box of its own, because the
            // cell is the container it is being declared in; 0 anywhere else.
            uint64_t property_cell = _property_cell(builder);

            _field_decorations_t decorations = _number_decorations(options);
            _field_t field = _field_begin(builder, named, options.width, 0.0f, decorations, source);
            bool disabled = field.state == control_state_t::disabled;

            _number_state_t *number = nullptr;
            if (editing && !disabled)
            {
                number = (_number_state_t *)write_state(builder, field.value_id, kind);
                if (number)
                {
                    number->editing = true; // null: its room was refused and the frame abandoned, the typing declared all the same
                }
                _editing_options_t typing = {};
                typing.width = grow();
                typing.read_only = options.read_only;
                typing.idle_text = options.mixed ? FIELD_MIXED_TEXT : nullptr;
                typing.select_all_on_focus = true; // the click arrives with the value selected, so typing replaces it
                typing.no_text_drop = true;        // a number dragged from somewhere is the person's to type: dropped text is not a value
                typing.filter = _number_filter(whole);
                typing.label = field.label;
                typing.source = source;
                // The text, and everything about whose it is, is the typed value's: printed from
                // the number where nobody has the keyboard or somebody else moved it - a Reset
                // button, a preset, a color picker's square dragging under a focused channel, a
                // step - and the person's otherwise; read back only on a frame it changed, so a
                // field that merely takes the keyboard leaves the number it shows as it was, to
                // the bit and not to the places it is printed with; and Escape puts that number
                // back, not its printing. It was all written out here once, and read the text back
                // on every frame the field had the keyboard: a click on a field showing 1.23456789
                // to three places wrote 1.235 into the app's value and said `changed`.
                _typed_result_t typed = _typed_value(builder, field.value_id, {value, sizeof(*value), _number_print, _number_parse, &shape}, typing);
                event.activated = typed.typed.activated;
                event.deactivated = typed.typed.deactivated;
                event.cancelled = typed.typed.cancelled;
                event.committed = typed.typed.committed;
                event.changed = typed.changed;
                if (number && typed.typed.deactivated && !options.text_only)
                {
                    number->editing = false; // typing is over: the scrub surface comes back
                }
            }
            else
            {
                // The scrub half. One item over the value's room - it never covers the trailing
                // controls, because they are its siblings in the row and not something it has
                // to stop short of.
                box_t surface = {};
                surface.id = "value";
                surface.width = grow();
                surface.height = grow();
                surface.align_y = alignment_t::center; // the number sits where the editor's line will, not at the top of the room
                surface.source = source;
                item_options_t gesture = {};
                gesture.focusable = !disabled;
                gesture.tab_stop = !disabled;
                gesture.no_focus_ring = true; // the frame draws the focused look, as it does for the editor
                gesture.drag = !options.read_only && !disabled;
                gesture.drag_threshold = NUMBER_DRAG_THRESHOLD;
                gesture.relative_pointer = true; // hidden and free of the window's edges: the core grabs it and puts it back
                gesture.cursor = options.read_only ? application::cursor_t::arrow : application::cursor_t::resize_ew;
                gesture.role = role_t::text_field;
                gesture.label = field.label;
                item_t scrub = begin_item(builder, surface, gesture, source);
                // The keyboard arriving is the field's news whichever half is holding it: a
                // click focuses the surface and the editor takes over on the frame after, with
                // the same id, so the editor never sees the focus arrive.
                event.activated = scrub.focus_gained;
                event.deactivated = scrub.focus_lost;

                const theme_t &tokens = theme(builder);
                char printed[64]; // never named `text`: that is the element function, and a local would shadow it
                _number_text(shape, *value, printed, sizeof(printed));
                text_options_t drawn = {};
                drawn.style.text = disabled ? solid(tokens.text_disabled) : (options.mixed ? solid(tokens.text_muted) : paint_t{});
                drawn.id = "number";
                drawn.source = source;
                text(builder, options.mixed ? FIELD_MIXED_TEXT : printed, drawn, source);
                end_box(builder);

                if (scrub.drag_started)
                {
                    number = (_number_state_t *)write_state(builder, field.value_id, kind);
                    if (number)
                    {
                        number->start_value = *value;
                    }
                }
                else if (scrub.dragging || scrub.drag_ended || scrub.clicked || field.surface.clicked || (scrub.focus_gained && scrub.show_focus))
                {
                    number = (_number_state_t *)write_state(builder, field.value_id, kind); // the frame's own press is one of the ways in, below
                }
                if (number && (scrub.dragging || scrub.drag_started))
                {
                    // A pure function of the whole travel, never of accumulated deltas: backing
                    // off a clamp releases it instead of winding up, which is the rule the pane
                    // divider and the table's columns follow too.
                    float32_t travel = scrub.drag_total.x / maximum(scale(builder), 0.001f);
                    float64_t notches = floor((float64_t)(travel / (NUMBER_POINTS_PER_STEP * _sensitivity(builder))) + 0.5);
                    float64_t scrubbed = _number_settle(shape, number->start_value + notches * shape.step);
                    event.changed = scrubbed != *value;
                    *value = scrubbed;
                }
                if (number && scrub.drag_ended)
                {
                    event.committed = true; // the gesture is the edit: one undo step per scrub
                }
                // A press that never moved, or Tab arriving: either way the field is being
                // asked to take a number rather than to feel one. A press on the frame's own
                // padding counts - the frame is the field, and every other field puts the
                // caret in when its padding is pressed. It cannot double up with the scrub's
                // own click: the hit is the innermost item, so a press is one or the other.
                if (number && !options.read_only && !disabled && (scrub.clicked || field.surface.clicked || (scrub.focus_gained && scrub.show_focus)))
                {
                    number->editing = true;
                    // The editor takes over on the next frame, under this very element's id, and
                    // prints the number as it then stands: whatever an earlier visit left of its
                    // text is given back here, where a visit begins - the one place that knows.
                    _typed_value_forget(builder, field.value_id);
                    focus(builder, field.value_id, scrub.focus_gained ? focus_reason_t::keyboard : focus_reason_t::pointer);
                }
            }

            // While the editor holds the value there is nothing for a label to drag - the
            // element there takes text, not deltas - so the row is told so and its label stops
            // being a drag source until the editor gives it back.
            _offer_scrub(builder, property_cell, editing || options.read_only || disabled ? 0 : value_id);

            _field_result_t trailing = _field_end(builder, field, decorations, source);
            if (trailing.stepped != 0)
            {
                float64_t stepped = _number_settle(shape, *value + (float64_t)trailing.stepped * shape.step);
                event.changed = event.changed || stepped != *value;
                event.committed = event.committed || stepped != *value;
                if (editing && !disabled && stepped != *value)
                {
                    // Under the editor the step is this field setting the value its own typed
                    // text is over, so it says so: the next frame prints the stepped number. Left
                    // unsaid, a step in the very frame a key was typed would be read back as that
                    // key's write, and the text would go on saying what was typed.
                    _typed_value_forget(builder, field.value_id);
                }
                *value = stepped;
            }
            return event;
        }

        // ---- the vector field --------------------------------------------------------------

        static const char *VECTOR_NAMES[4] = {"X", "Y", "Z", "W"};
        // What every component of a run is declared as, its key its place in the run and one: a
        // number field of this label inside the run's own box.
        static const char *const VECTOR_COMPONENT = "##component";

        uint64_t _vector_field_value_id(builder_t builder, const char *label, uint64_t key, uint32_t index)
        {
            // the run, the component in it, and the element a number field keeps its value in
            return child_id(child_id(id(builder, label, key), VECTOR_COMPONENT, index + 1), "value");
        }
        // X red, Y green, Z blue - the axis colors every 3D tool uses, at a saturation that
        // reads on a light ground as well as a dark one. W has no axis, so it takes a grey.
        static const color_t VECTOR_COLORS[4] = {{0.816f, 0.314f, 0.310f, 1.0f}, {0.435f, 0.686f, 0.290f, 1.0f}, {0.298f, 0.545f, 0.851f, 1.0f}, {0.604f, 0.604f, 0.604f, 1.0f}};

        field_event_t vector_field(builder_t builder, const char *label, float32_t *values, uint32_t count, const vector_field_options_t &options, source_t source)
        {
            field_event_t event = {};
            if (!values || count == 0 || count > 4)
            {
                set_error("ui: vector_field: two to four components are required");
                return event;
            }
            source_t where = options.source.file ? options.source : source;
            const theme_t &tokens = theme(builder);
            _metrics_t metrics = _metrics(builder);
            bool strips = false;
            for (uint32_t index = 0; index < count; index++)
            {
                strips = strips || (options.colors ? options.colors[index].a : VECTOR_COLORS[index].a) > 0.0f;
            }

            // The components are one shape rather than a row of frames: the run carries the
            // outline and the rounding and clips the whole of it to that shape, so a segment
            // needs to know nothing about where it sits in the run. The seam is the row's own
            // gap showing through - unless every component already carries a colored strip
            // down its leading edge, which separates them by itself.
            box_t run = {};
            _label_t named = _label(builder, label, options.id, options.key);
            run.id = named.id;
            run.key = named.key;
            run.direction = direction_t::row;
            run.width = options.width > 0.0f ? fixed(options.width) : grow();
            run.height = fixed(metrics.control_height);
            run.gap = strips ? points(0.0f) : pixels(1.0f);
            run.joined = true;
            run.overflow = overflow_t::clip; // the run's rounding is what cuts the outer corners of its first and last members
            run.style.fill = solid(tokens.border);
            run.style.border = metrics.border_width > 0.0f ? solid(tokens.border) : paint_t{};
            run.style.border_width = points(metrics.border_width);
            run.style.corner_radius = corners(metrics.corner_radius);
            run.disabled = options.disabled;
            run.source = where;

            const char *visible = named.visible;
            bool labelled = visible && visible[0];
            if (labelled)
            {
                box_t row = {};
                row.width = options.width > 0.0f ? fit() : grow();
                row.direction = direction_t::row;
                row.gap = points(metrics.spacing_x);
                row.align_y = alignment_t::center;
                row.source = where;
                begin_box(builder, row, where);
            }
            begin_box(builder, run, where);
            for (uint32_t index = 0; index < count; index++)
            {
                const char *name = options.names ? options.names[index] : VECTOR_NAMES[index];
                number_field_options_t component = {};
                component.minimum = options.minimum;
                component.maximum = options.maximum;
                component.step = options.step;
                component.decimals = options.decimals;
                component.text_only = options.text_only;
                component.read_only = options.read_only;
                component.mixed = options.mixed;
                component.invalid = options.invalid;
                component.disabled = options.disabled;
                component.leading_text = name && name[0] ? name : nullptr;
                component.accent_line = options.colors ? options.colors[index] : VECTOR_COLORS[index];
                component.key = index + 1;
                component.source = where;
                float32_t before = values[index];
                field_event_t moved = number_field(builder, VECTOR_COMPONENT, &values[index], component, where);
                event.changed = event.changed || moved.changed;
                event.committed = event.committed || moved.committed;
                event.cancelled = event.cancelled || moved.cancelled;
                event.activated = event.activated || moved.activated;
                event.deactivated = event.deactivated || moved.deactivated;
                if (options.uniform && moved.changed && count > 1)
                {
                    // The lock carries the others along: by ratio, which is what makes a scale
                    // stay a scale, and by the same amount instead when the component being
                    // edited started at zero, where a ratio says nothing. Applied per frame off
                    // the step just taken, so it composes exactly as the gesture goes on.
                    float64_t ratio = before != 0.0f ? (float64_t)values[index] / (float64_t)before : 0.0;
                    float64_t offset = (float64_t)values[index] - (float64_t)before;
                    for (uint32_t other = 0; other < count; other++)
                    {
                        if (other == index)
                        {
                            continue;
                        }
                        float64_t carried = before != 0.0f ? (float64_t)values[other] * ratio : (float64_t)values[other] + offset;
                        if (options.maximum != options.minimum)
                        {
                            carried = clamp(carried, minimum(options.minimum, options.maximum), maximum(options.minimum, options.maximum));
                        }
                        values[other] = (float32_t)carried;
                    }
                }
            }
            end_box(builder); // the run
            if (labelled)
            {
                text(builder, visible, {.source = where}, where);
                end_box(builder);
            }
            return event;
        }

        field_event_t vector_field(builder_t builder, const char *label, vector2_t *value, const vector_field_options_t &options, source_t source)
        {
            return value ? vector_field(builder, label, &value->x, 2, options, source) : field_event_t{};
        }

        field_event_t vector_field(builder_t builder, const char *label, vector3_t *value, const vector_field_options_t &options, source_t source)
        {
            return value ? vector_field(builder, label, &value->x, 3, options, source) : field_event_t{};
        }

        field_event_t vector_field(builder_t builder, const char *label, vector4_t *value, const vector_field_options_t &options, source_t source)
        {
            return value ? vector_field(builder, label, &value->x, 4, options, source) : field_event_t{};
        }

        // ---- a run of controls drawn as one shape --------------------------------------------

        void begin_input_group(builder_t builder, const input_group_options_t &options, source_t source)
        {
            const theme_t &tokens = theme(builder);
            _metrics_t metrics = _metrics(builder);
            box_t run = {};
            run.id = options.id ? options.id : "input group";
            run.key = options.key;
            run.direction = direction_t::row;
            // grow(), not fit(), when no width is given - a vector field's run does the same.
            // Every field in the set defaults to grow(), and a grow child measures as nothing
            // in a fit parent, so a group written without widths would come out empty.
            run.width = options.width > 0.0f ? fixed(options.width) : grow();
            run.height = fixed(metrics.control_height);
            run.gap = pixels(1.0f); // the seam: the run's own fill showing between its members
            run.joined = true;
            run.overflow = overflow_t::clip;
            run.style.fill = solid(tokens.border);
            run.style.border = metrics.border_width > 0.0f ? solid(tokens.border) : paint_t{};
            run.style.border_width = points(metrics.border_width);
            run.style.corner_radius = corners(metrics.corner_radius);
            run.disabled = options.disabled;
            run.source = options.source.file ? options.source : source;
            begin_box(builder, run, run.source);
        }

        void end_input_group(builder_t builder) { end_box(builder); }

        // **What a narrowing overload says of `changed`**, the three of them by this one sentence:
        // its own number is other than it was - the float64 the field works on can move where the
        // caller's does not ("0.10" typed after "0.1" in a float32, a digit past an int's range),
        // and that is no change - or the field said so over a stand-in, where an edit is a change
        // whatever it leaves and the answer is the field's to give, not the bytes'.
        static bool _number_changed(const field_event_t &field, bool moved, const number_field_options_t &options)
        {
            return moved || (options.mixed && field.changed);
        }

        field_event_t number_field(builder_t builder, const char *label, float64_t *value, const number_field_options_t &options, source_t source)
        {
            return _number_field(builder, label, value, options, false, options.source.file ? options.source : source);
        }

        field_event_t number_field(builder_t builder, const char *label, float32_t *value, const number_field_options_t &options, source_t source)
        {
            if (!value)
            {
                set_error("ui: number_field: a value is required");
                return {};
            }
            // **`changed` is said of the number the caller holds**, here and in the two integer
            // overloads below: each knows its own narrowing, and the float64 the field works on
            // can be another where the caller's value is not. "0.1" and then "0.10" typed into a
            // float32 field writes 0.1 over the 0.100000001 that came back from the caller - other
            // bytes in the float64, the same float32 - and that is no change. As bytes, like the
            // field's own: a -0 typed over a 0 is another number.
            float32_t held = *value;
            float64_t given = (float64_t)held;
            float64_t wide = given;
            field_event_t event = _number_field(builder, label, &wide, options, false, options.source.file ? options.source : source);
            // **A field writes only what it changed**: drawn over an app's NaN or infinity, with nobody
            // typing, scrubbing or stepping, the value is left as given, to the bit - as the float64 overload leaves it.
            // What the field did change is held to the float's range like the integers' to theirs: a typed 1e39 is a
            // finite double and an infinity as a float.
            if (memcmp(&wide, &given, sizeof(wide)) != 0)
            {
                *value = (float32_t)clamp(wide, -(float64_t)FLT_MAX, (float64_t)FLT_MAX);
            }
            event.changed = _number_changed(event, memcmp(&held, value, sizeof(held)) != 0, options);
            return event;
        }

        field_event_t number_field(builder_t builder, const char *label, int32_t *value, const number_field_options_t &options, source_t source)
        {
            if (!value)
            {
                set_error("ui: number_field: a value is required");
                return {};
            }
            int32_t held = *value;
            float64_t wide = (float64_t)held;
            field_event_t event = _number_field(builder, label, &wide, options, true, options.source.file ? options.source : source);
            *value = (int32_t)clamp(wide, (float64_t)INT32_MIN, (float64_t)INT32_MAX);
            event.changed = _number_changed(event, *value != held, options); // a second digit typed past the type's range moves the float64 and not the int
            return event;
        }

        field_event_t number_field(builder_t builder, const char *label, int64_t *value, const number_field_options_t &options, source_t source)
        {
            if (!value)
            {
                set_error("ui: number_field: a value is required");
                return {};
            }
            int64_t held = *value;
            float64_t wide = (float64_t)held;
            field_event_t event = _number_field(builder, label, &wide, options, true, options.source.file ? options.source : source);
            // Clamped like the 32-bit one: a double past 2^63 converted to an int64_t is
            // undefined, and a scrub reaches any number the field will accept. The bounds are
            // the exactly representable doubles either side, so nothing is lost inside them.
            *value = (int64_t)clamp(wide, -9223372036854774784.0, 9223372036854774784.0);
            event.changed = _number_changed(event, *value != held, options);
            return event;
        }
    } // namespace ui
} // namespace pyco
