// levels.cpp - five handles under the pixels.
//
// Input black, gamma and white; output black and white. The value type is the mapping and nothing
// else - **this module never touches an image**. It reports what to apply and the app applies it,
// which is what lets the same five numbers drive a CPU adjustment, a shader's lookup table and a
// thumbnail at three different sizes without the control knowing any of them exist.
//
// The rule that decides the shape of the control: **the handles and the fields are two doors on
// one number.** A field shows 0..255 because that is what an image tool shows and what a person
// types; the value underneath is 0..1 of the channel's range, because that is what an adjustment
// multiplies by and what survives a 16-bit image. Neither door owns the number, and the gap the
// two handles stop at is one step of the *field's* scale, so they cannot disagree about whether
// black and white have met.

#include "internal.h"
#include <math.h>

namespace pyco
{
    namespace ui
    {
        // ---- the value -------------------------------------------------------------------------
        // `= {}` has to be the identity, so a white of 0 reads as 1 and a gamma of 0 reads as 1.
        // One rule each, stated here and nowhere else.

        static float32_t _levels_white(float32_t white) { return white == 0.0f ? 1.0f : white; }
        static float32_t _levels_gamma(float32_t gamma) { return gamma > 0.0f ? gamma : 1.0f; }

        float32_t levels_apply(const levels_t &levels, float32_t value)
        {
            float32_t black = levels.input_black;
            float32_t white = _levels_white(levels.input_white);
            float32_t span = white - black;
            // A white at or below black is a degenerate mapping rather than an error: everything
            // at or above the point becomes white and everything below it black, which is what a
            // threshold is and what the control's own clamp keeps anyone from reaching by hand.
            float32_t normalised = span > 0.0f ? clamp((value - black) / span, 0.0f, 1.0f) : (value >= white ? 1.0f : 0.0f);
            float32_t gamma = _levels_gamma(levels.input_gamma);
            float32_t shaped = gamma == 1.0f ? normalised : powf(normalised, 1.0f / gamma);
            float32_t output_black = levels.output_black;
            float32_t output_white = _levels_white(levels.output_white);
            return output_black + shaped * (output_white - output_black);
        }

        void levels_bake(const levels_value_t &value, uint32_t channel, uint8_t out[256])
        {
            if (!out)
            {
                return;
            }
            bool has_channel = channel < 3;
            for (uint32_t entry = 0; entry < 256; entry++)
            {
                // **Master then the channel's own**, which is how the two compose in every image
                // tool: the master is the composite curve a person reaches for first and a channel
                // is a correction on top of what it already did.
                float32_t mapped = levels_apply(value.master, (float32_t)entry / 255.0f);
                if (has_channel)
                {
                    mapped = levels_apply(value.channel[channel], mapped);
                }
                float32_t settled = clamp(mapped, 0.0f, 1.0f) * 255.0f + 0.5f;
                out[entry] = (uint8_t)(settled > 255.0f ? 255.0f : settled);
            }
        }

        void levels_auto(levels_t *levels, const histogram_t &histogram, uint32_t histogram_channel, float64_t clip)
        {
            if (!levels || !histogram.counts || histogram_channel >= histogram.channels || histogram.bins < 2)
            {
                return;
            }
            float64_t fraction = clamp(clip, 0.0, 0.49);
            uint32_t low = histogram_percentile(histogram, histogram_channel, fraction);
            uint32_t high = histogram_percentile(histogram, histogram_channel, 1.0 - fraction);
            float32_t divisor = (float32_t)(histogram.bins - 1);
            float32_t black = (float32_t)low / divisor;
            float32_t white = (float32_t)high / divisor;
            if (!(white > black))
            {
                return; // a channel with nothing in it, or everything in one bin: nothing to stretch
            }
            // Gamma and the output pair are left alone: Auto is about where the data *is*, and a
            // person who has set a midtone or a print range did not ask for either to be undone.
            levels->input_black = black;
            levels->input_white = white;
        }

        // ---- the control -------------------------------------------------------------------------

        enum class _levels_handle_t : uint32_t
        {
            none = 0,
            input_black,
            input_gamma,
            input_white,
            output_black,
            output_white,
        };

        struct _levels_state_t
        {
            uint32_t channel; // levels_channel_t shown
            // A drag is two handles, which are usually one: `drag` is the number that moves and
            // `holder` is the handle the pointer went down on - the item the core reports held and
            // released for, and the one Escape is declared on. They differ when two handles
            // overlap and the one under the pointer could not move (see _levels_press_target).
            _levels_handle_t drag;
            _levels_handle_t holder;
            uint32_t drag_channel;    // the channel the drag began on, and the only one it writes
            levels_t snapshot;        // that channel's five numbers at the press; Escape puts them back
            float32_t press_value;    // what the dragged number was, so the travel is absolute from the press
            uint64_t applied_channel; // the channel request's serial this control has already taken
        };

        // The channel an app asks for from outside. Its own kind under the control's id, for
        // curve_editor_select's reason: the store applies **one writer per entry** and the last one
        // applied wins, so a door that wrote the control's own entry would throw away whatever the
        // control put in its copy that frame - a drag in flight included.
        struct _levels_channel_request_t
        {
            uint64_t serial; // bumped per call; the control remembers the one it last applied
            uint32_t channel;
        };

        static state_kind_t _levels_state_kind(context_t owner)
        {
            return register_state(owner, "ui.levels", sizeof(_levels_state_t), alignof(_levels_state_t), state_lifetime_t::while_declared);
        }

        static state_kind_t _levels_channel_kind(context_t owner)
        {
            return register_state(owner, "ui.levels.channel", sizeof(_levels_channel_request_t), alignof(_levels_channel_request_t),
                                  state_lifetime_t::while_declared);
        }

        // Field by field and never a memcmp, which would compare padding as well - none here
        // today, and nothing that says there never will be.
        static bool _levels_differs(const levels_t &a, const levels_t &b)
        {
            return a.input_black != b.input_black || a.input_gamma != b.input_gamma || a.input_white != b.input_white || a.output_black != b.output_black ||
                   a.output_white != b.output_white;
        }

        static levels_t *_levels_selected(levels_value_t *value, uint32_t channel)
        {
            return channel == (uint32_t)levels_channel_t::master ? &value->master : &value->channel[channel - 1];
        }

        // Which histogram row a channel's Auto and backdrop read. The master is the luminance,
        // which is what an image tool's composite histogram shows.
        static uint32_t _levels_histogram_channel(uint32_t channel)
        {
            switch ((levels_channel_t)channel)
            {
            case levels_channel_t::red:
            {
                return (uint32_t)histogram_channel_t::red;
            }
            case levels_channel_t::green:
            {
                return (uint32_t)histogram_channel_t::green;
            }
            case levels_channel_t::blue:
            {
                return (uint32_t)histogram_channel_t::blue;
            }
            case levels_channel_t::master:
            {
                break;
            }
            }
            return (uint32_t)histogram_channel_t::luminance;
        }

        static uint32_t _levels_histogram_bit(uint32_t channel)
        {
            switch ((levels_channel_t)channel)
            {
            case levels_channel_t::red:
            {
                return HISTOGRAM_RED;
            }
            case levels_channel_t::green:
            {
                return HISTOGRAM_GREEN;
            }
            case levels_channel_t::blue:
            {
                return HISTOGRAM_BLUE;
            }
            case levels_channel_t::master:
            {
                break;
            }
            }
            return HISTOGRAM_LUMINANCE;
        }

        // **Photoshop's rule**: gamma sits at the geometric mean's place between black and white,
        // so the handle slides with them and a gamma of 1 is always exactly halfway whatever the
        // two ends are. The pair below is one mapping and its inverse, which is what makes the
        // handle and the number two doors on one value rather than two values that drift.
        static float32_t _levels_gamma_position(const levels_t &levels)
        {
            float32_t black = levels.input_black;
            float32_t white = _levels_white(levels.input_white);
            float32_t span = white - black;
            if (!(span > 0.0f))
            {
                return black;
            }
            float32_t gamma = _levels_gamma(levels.input_gamma);
            // the midpoint whose normalised value is 0.5 under this gamma
            return black + span * powf(0.5f, gamma);
        }

        static float32_t _levels_gamma_from_position(const levels_t &levels, float32_t position)
        {
            float32_t black = levels.input_black;
            float32_t white = _levels_white(levels.input_white);
            float32_t span = white - black;
            if (!(span > 0.0f))
            {
                return _levels_gamma(levels.input_gamma);
            }
            float32_t normalised = clamp((position - black) / span, 0.001f, 0.999f);
            float32_t gamma = logf(normalised) / logf(0.5f);
            return clamp(gamma, LEVELS_GAMMA_MINIMUM, LEVELS_GAMMA_MAXIMUM);
        }

        // The five numbers a handle drags, as one table: which field it is, what it is called and
        // what it may move between. Written once so the drag, the drawing and the clamp cannot
        // disagree about which handle is which.
        static float32_t _levels_handle_value(const levels_t &levels, _levels_handle_t handle)
        {
            switch (handle)
            {
            case _levels_handle_t::input_black:
            {
                return levels.input_black;
            }
            case _levels_handle_t::input_gamma:
            {
                return _levels_gamma_position(levels);
            }
            case _levels_handle_t::input_white:
            {
                return _levels_white(levels.input_white);
            }
            case _levels_handle_t::output_black:
            {
                return levels.output_black;
            }
            case _levels_handle_t::output_white:
            {
                return _levels_white(levels.output_white);
            }
            case _levels_handle_t::none:
            {
                break;
            }
            }
            return 0.0f;
        }

        // Writing one back, with the clamps that make the pair a pair. Black and white stop
        // LEVELS_MINIMUM_GAP short of each other - one step of the 0..255 the fields show, so the
        // two doors on one number cannot disagree about whether they have met - and gamma is
        // written through the geometric-mean inverse, so dragging it says a gamma rather than a
        // position that has to be remembered separately.
        static bool _levels_set_handle(levels_t *levels, _levels_handle_t handle, float32_t wanted)
        {
            float32_t before_black = levels->input_black;
            float32_t before_gamma = levels->input_gamma;
            float32_t before_white = levels->input_white;
            float32_t before_output_black = levels->output_black;
            float32_t before_output_white = levels->output_white;
            switch (handle)
            {
            case _levels_handle_t::input_black:
            {
                levels->input_black = clamp(wanted, 0.0f, _levels_white(levels->input_white) - LEVELS_MINIMUM_GAP);
                break;
            }
            case _levels_handle_t::input_white:
            {
                levels->input_white = clamp(wanted, levels->input_black + LEVELS_MINIMUM_GAP, 1.0f);
                break;
            }
            case _levels_handle_t::input_gamma:
            {
                levels->input_gamma = _levels_gamma_from_position(*levels, wanted);
                break;
            }
            case _levels_handle_t::output_black:
            {
                levels->output_black = clamp(wanted, 0.0f, _levels_white(levels->output_white) - LEVELS_MINIMUM_GAP);
                break;
            }
            case _levels_handle_t::output_white:
            {
                levels->output_white = clamp(wanted, levels->output_black + LEVELS_MINIMUM_GAP, 1.0f);
                break;
            }
            case _levels_handle_t::none:
            {
                break;
            }
            }
            return levels->input_black != before_black || levels->input_gamma != before_gamma || levels->input_white != before_white ||
                   levels->output_black != before_output_black || levels->output_white != before_output_white;
        }

        // A field's report folded into the control's, as a vector field folds its components': the
        // field says when its edit is committed or put back and when the keyboard came and went,
        // and only the control can say whether the number it wrote back moved the value. A field
        // commits at Enter, at leaving after an edit and at the end of a scrub - never per step,
        // which is what would give an app an undo entry for every frame of a drag.
        static void _levels_merge(levels_event_t *event, const field_event_t &field)
        {
            event->committed = event->committed || field.committed;
            event->cancelled = event->cancelled || field.cancelled;
            event->activated = event->activated || field.activated;
            event->deactivated = event->deactivated || field.deactivated;
        }

        // Where each handle lives: the strip it is declared in and its name there. One table, so
        // the track that declares a handle and the control that asks about the one holding a drag
        // compute the same id - they are declared inside the strip, so their ids fold under the
        // strip's and not under the control's.
        static const char *_levels_handle_track(_levels_handle_t handle)
        {
            return handle == _levels_handle_t::output_black || handle == _levels_handle_t::output_white ? "output_track" : "input_track";
        }

        static const char *_levels_handle_name(_levels_handle_t handle)
        {
            switch (handle)
            {
            case _levels_handle_t::input_black:
            {
                return "black";
            }
            case _levels_handle_t::input_gamma:
            {
                return "gamma";
            }
            case _levels_handle_t::input_white:
            {
                return "white";
            }
            case _levels_handle_t::output_black:
            {
                return "output_black";
            }
            case _levels_handle_t::output_white:
            {
                return "output_white";
            }
            case _levels_handle_t::none:
            {
                break;
            }
            }
            return "";
        }

        static uint64_t _levels_handle_id(uint64_t control, _levels_handle_t handle)
        {
            return child_id(child_id(control, _levels_handle_track(handle)), _levels_handle_name(handle));
        }

        // A drag ends with the numbers where it left them, and says `committed` once - when it
        // moved them. A press and a release on a handle that went nowhere focused it and edited
        // nothing, and an undo step for nothing is one a person has to press Undo through to
        // reach the one they wanted: the Auto button's rule, for a drag.
        static void _levels_end_drag(_levels_state_t *state, levels_value_t *value, levels_event_t *event)
        {
            if (_levels_differs(*_levels_selected(value, state->drag_channel), state->snapshot))
            {
                event->committed = true;
            }
            state->drag = _levels_handle_t::none;
            state->holder = _levels_handle_t::none;
        }

        // A handle's hit box and the box its mark is drawn in: one function, the family's rule,
        // because a target the eye can see and the pointer cannot hit is worse than no target.
        static rectangle_t _levels_handle_box(const levels_t &levels, _levels_handle_t handle, float32_t width)
        {
            return _authoring_handle_box({_levels_handle_value(levels, handle) * width, LEVELS_TRACK_HEIGHT * 0.5f}, LEVELS_HANDLE_SIZE);
        }

        // Whether a handle has any room to move, either way, by more than half a gap - so a pair
        // pushed together is two handles one of which cannot move, however the float arithmetic
        // of `white - gap + gap` happens to round.
        static bool _levels_handle_movable(const levels_t &levels, _levels_handle_t handle)
        {
            float32_t room = LEVELS_MINIMUM_GAP * 0.5f;
            float32_t input_black = levels.input_black;
            float32_t input_white = _levels_white(levels.input_white);
            float32_t output_black = levels.output_black;
            float32_t output_white = _levels_white(levels.output_white);
            switch (handle)
            {
            case _levels_handle_t::input_black:
            {
                return input_black > room || input_white - LEVELS_MINIMUM_GAP - input_black > room;
            }
            case _levels_handle_t::input_white:
            {
                return 1.0f - input_white > room || input_white - LEVELS_MINIMUM_GAP - input_black > room;
            }
            case _levels_handle_t::output_black:
            {
                return output_black > room || output_white - LEVELS_MINIMUM_GAP - output_black > room;
            }
            case _levels_handle_t::output_white:
            {
                return 1.0f - output_white > room || output_white - LEVELS_MINIMUM_GAP - output_black > room;
            }
            case _levels_handle_t::input_gamma:
            {
                return input_white - input_black > LEVELS_MINIMUM_GAP;
            }
            case _levels_handle_t::none:
            {
                break;
            }
            }
            return false;
        }

        // A strip of handles under something: three under the histogram, two under the output ramp.
        // Each is an absolute child item at its own projected place.
        struct _levels_track_t
        {
            _levels_handle_t handles[3];
            uint32_t count;
        };

        // Which number a press on `pressed` moves. The handles are separate items and the last
        // declared is topmost, so where two overlap the press lands on whichever came later - and
        // once the two ends have been pushed together at one end of the track, that is exactly the
        // one that cannot move: white at 1 with black a gap below it can go neither way, and black
        // is left reachable through a sliver a point wide. So the range slider's rule: a press on
        // overlapping handles goes to one that **can move**, and of those to the one **nearest the
        // pointer**, which is the one a person aimed at - a steep gamma sits a few points from its
        // end, and a rule that always preferred the end made it a handle nobody could pick up. Only
        // a **tie** - handles within a gap's worth of track of the nearest, which is where they
        // stand on one another - goes to an end before gamma, whose place is derived from the two
        // ends and which the field beside it sets whatever the span. Nothing movable under the
        // pointer leaves the press where it landed.
        static _levels_handle_t _levels_press_target(const levels_t &levels, const _levels_track_t &track, _levels_handle_t pressed,
                                                     float32_t pointer_x, float32_t width)
        {
            rectangle_t pressed_box = _levels_handle_box(levels, pressed, width);
            bool candidates[3] = {};
            float32_t distances[3] = {};
            float32_t nearest = -1.0f;
            for (uint32_t entry = 0; entry < track.count; entry++)
            {
                _levels_handle_t candidate = track.handles[entry];
                rectangle_t box = _levels_handle_box(levels, candidate, width);
                bool overlaps = box.x < pressed_box.x + pressed_box.width && pressed_box.x < box.x + box.width;
                if (!overlaps || !_levels_handle_movable(levels, candidate))
                {
                    continue;
                }
                candidates[entry] = true;
                distances[entry] = fabsf(_levels_handle_value(levels, candidate) * width - pointer_x);
                nearest = nearest < 0.0f || distances[entry] < nearest ? distances[entry] : nearest;
            }
            // Two passes, so the answer is the nearest's and the tie is measured from it - never
            // from whichever candidate the walk happened to meet first.
            float32_t tie = LEVELS_MINIMUM_GAP * width;
            _levels_handle_t best = _levels_handle_t::none;
            float32_t best_distance = 0.0f;
            bool best_is_end = false;
            for (uint32_t entry = 0; entry < track.count; entry++)
            {
                if (!candidates[entry] || distances[entry] > nearest + tie)
                {
                    continue;
                }
                bool is_end = track.handles[entry] != _levels_handle_t::input_gamma;
                bool better = best == _levels_handle_t::none || (is_end && !best_is_end) || (is_end == best_is_end && distances[entry] < best_distance);
                if (better)
                {
                    best = track.handles[entry];
                    best_distance = distances[entry];
                    best_is_end = is_end;
                }
            }
            return best == _levels_handle_t::none ? pressed : best;
        }

        static bool _levels_track(builder_t builder, uint64_t control, const char *id_text, const _levels_track_t &track, levels_value_t *value,
                                  const levels_t &shown, _levels_state_t *state, bool editable, float32_t width, source_t source, levels_event_t *event)
        {
            const theme_t &tokens = theme(builder);
            float32_t points_scale = scale(builder);
            bool changed = false;
            box_t strip = {};
            strip.id = id_text;
            strip.width = grow();
            strip.height = fixed(LEVELS_TRACK_HEIGHT);
            strip.source = source;
            element_t element = begin_box(builder, strip, source);
            item_t marks[3] = {};
            for (uint32_t entry = 0; entry < track.count; entry++)
            {
                _levels_handle_t handle = track.handles[entry];
                // Asked of the id the strip's own child will carry - the handles fold under the
                // strip, and asking under the control finds nothing, silently: `interaction`
                // answers an empty item for an id no element carries.
                item_t mark = interaction(builder, _levels_handle_id(control, handle));
                marks[entry] = mark;
                if (editable && mark.pressed)
                {
                    // The pointer is in the handle's own space; the track measures from the strip.
                    rectangle_t pressed_box = _levels_handle_box(shown, handle, width);
                    float32_t pointer_x = pressed_box.x + mark.pointer.x / mark.scale; // last frame's pixels, by the scale they were solved at
                    state->holder = handle;
                    state->drag = _levels_press_target(shown, track, handle, pointer_x, width);
                    state->drag_channel = state->channel;
                    state->snapshot = shown;
                    state->press_value = _levels_handle_value(shown, state->drag);
                }
                if (state->holder != handle || state->drag == _levels_handle_t::none)
                {
                    continue;
                }
                // The drag writes the channel it began on and no other: the control ends a drag
                // before it changes channel, and this is the guard that says why it must.
                levels_t *dragged = _levels_selected(value, state->drag_channel);
                if (editable && !mark.released && (mark.held || mark.dragging) && state->drag_channel == state->channel)
                {
                    // Absolute travel from the press against the value the press began at - the
                    // property grid's divider rule, and what makes the same travel driven twice
                    // move the same distance.
                    float32_t travel = mark.drag_total.x / points_scale;
                    if (width > 1.0f && _levels_set_handle(dragged, state->drag, state->press_value + travel / width))
                    {
                        changed = true;
                    }
                }
                // Escape during the drag puts the five numbers back - the family's snapshot, said
                // for a value small enough to hold by copy, which is why this one allocates
                // nothing. Answered on the handle holding the drag: that is the focused item the
                // chord was routed to.
                if (key(mark, {application::key_t::escape, 0}))
                {
                    changed = changed || _levels_differs(*dragged, state->snapshot);
                    *dragged = state->snapshot;
                    state->drag = _levels_handle_t::none;
                    state->holder = _levels_handle_t::none;
                    event->cancelled = true;
                }
                else if (mark.released)
                {
                    _levels_end_drag(state, value, event);
                }
            }
            for (uint32_t entry = 0; entry < track.count; entry++)
            {
                _levels_handle_t handle = track.handles[entry];
                const item_t &mark = marks[entry];
                // A press focuses a handle, so the keyboard has arrived at the control - the
                // same report a field gives when it is clicked into.
                event->activated = event->activated || mark.focus_gained;
                event->deactivated = event->deactivated || mark.focus_lost;
                rectangle_t box = _levels_handle_box(shown, handle, width);
                item_options_t gesture = {};
                chord_t escape = {application::key_t::escape, 0};
                if (editable)
                {
                    gesture.buttons = POINTER_BUTTON_LEFT;
                    gesture.drag = true;
                    // A press focuses it, so Escape has somewhere to arrive - a chord routes to a
                    // *focused item* and the strip around these is a box, which is no item at all.
                    // Not a tab stop: the three fields below are the keyboard's route into this
                    // control, and five more stops between them would be five places Tab lands
                    // with nothing to type. Declared only while this handle holds a drag, like a
                    // field's, so a dialog around the control still takes Escape.
                    gesture.focusable = true;
                    gesture.no_activation_keys = true;
                    if (state->holder == handle && state->drag != _levels_handle_t::none)
                    {
                        gesture.keys = &escape;
                        gesture.key_count = 1;
                    }
                }
                gesture.no_focus_ring = true;
                // The axis a handle moves on where it moves, and the arrow where it answers nothing:
                // a read-only or disabled control promising a drag it will not take is the range
                // slider's rule said again.
                gesture.cursor = editable ? application::cursor_t::resize_ew : application::cursor_t::arrow;
                gesture.label = _levels_handle_name(handle);
                item(builder, {.id = _levels_handle_name(handle), .width = fixed(box.width), .height = fixed(box.height), .position = position_t::absolute, .offset = {box.x, box.y}},
                     gesture, source);
            }
            end_box(builder);

            // Every mark into the strip's own buffer, in one pass and in one order, each inside the
            // box its hit box is, so what the eye sees and what the pointer hits cannot drift. An
            // image tool's three marks: triangles pointing up at the value, filled in **the tones
            // they stand for** - black, a mid grey and white - which is what tells the three apart
            // on every preset. A hollow gamma is a triangle of the ground's
            // own color, and on a dark preset a black one is too: the two read as the same mark.
            // Their outline is `text`, which reads against the ground whatever the fills do. A
            // handle under the pointer, focused or held stands on a **wash of `text`** over its
            // hit box - the leading zone's highlight, and for its reason: it reads on every ground,
            // where the accent on the Default preset is a grey darker than the resting outline and
            // lit a handle *less* - so the one being dragged is not a picture of one at rest, and
            // the wash is exactly the target the pointer has. A disabled control dims all of it,
            // as the curve editor dims its marks.
            render_buffer_t buffer = element_render(builder, element);
            for (uint32_t entry = 0; entry < track.count; entry++)
            {
                _levels_handle_t handle = track.handles[entry];
                const item_t &mark = marks[entry];
                rectangle_t box = _levels_handle_box(shown, handle, width);
                bool disabled = mark.state == control_state_t::disabled;
                float32_t alpha = disabled ? _disabled_alpha() : 1.0f;
                bool held = state->drag == handle || mark.state == control_state_t::active;
                bool lit = !disabled && (held || mark.state == control_state_t::hovered || mark.state == control_state_t::focused);
                if (lit)
                {
                    add_rect(buffer, box, {.fill = solid(_fade(tokens.text, held ? LEADING_ZONE_ACTIVE : LEADING_ZONE_HOVER)), .corner_radius = corners(2.0f)});
                }
                vector2_t triangle[3] = {{box.x + box.width * 0.5f, box.y}, {box.x + box.width, box.y + box.height}, {box.x, box.y + box.height}};
                bool black_end = handle == _levels_handle_t::input_black || handle == _levels_handle_t::output_black;
                float32_t level = handle == _levels_handle_t::input_gamma ? 0.5f : (black_end ? 0.0f : 1.0f);
                add_convex(buffer, triangle, 3, solid(_fade({level, level, level, 1.0f}, alpha)));
                stroke_t outline = {};
                outline.width = pixels(1);
                outline.join = shapes::join_t::miter;
                outline.paint = solid(_fade(tokens.text, alpha));
                outline.closed = true;
                add_stroke(buffer, triangle, 3, outline);
            }
            return changed;
        }

        levels_event_t levels(builder_t builder, const char *label, levels_value_t *value, const levels_options_t &options, source_t source)
        {
            levels_event_t event = {};
            if (!value)
            {
                set_error("ui::levels: a value is required");
                return event;
            }
            // The option, where set, wins - `box_t::source`'s rule: a component passes its caller's
            // place through it, and the call's own is what stands where it passed none. It stood the
            // other way round here, where the option was read by nothing: a call's own place is
            // always there in a debug build.
            source = options.source.file ? options.source : source;
            context_t owner = context(builder);
            const theme_t &tokens = theme(builder);
            _label_t named = _label(builder, label, options.id, options.key);
            uint64_t control = id(builder, named.id, named.key);
            _levels_state_t *state = (_levels_state_t *)write_state(builder, control, _levels_state_kind(owner));
            if (!state)
            {
                return event;
            }
            bool editable = !options.disabled && !options.read_only;
            state->channel = state->channel > (uint32_t)levels_channel_t::blue ? 0 : state->channel;
            // **A drag lives while the handle holding it is held.** On a frame where that item is
            // neither held nor released, the gesture ended some other way - the core released it
            // because the window lost focus or the input queue overflowed, or the strip it was on
            // is no longer declared - and it ends here, with the numbers where the drag left them
            // and `committed` said once if it moved them. Left running, Escape stayed declared on the handle and a
            // later press of it put the press-time numbers back over an edit long since finished.
            if (state->drag != _levels_handle_t::none)
            {
                item_t holding = interaction(builder, _levels_handle_id(control, state->holder));
                if (!holding.held && !holding.released)
                {
                    _levels_end_drag(state, value, &event);
                }
            }
            // A channel an app asked for - before this declaration in the frame, or in a frame before - from its own
            // kind: one writer per entry. A
            // drag in flight is ended on the channel it began on **before** the switch - the
            // travel and the snapshot are that channel's numbers, and carried across they would
            // write the master's drag into red and put the master's press-time numbers back there.
            const _levels_channel_request_t *request = (const _levels_channel_request_t *)pyco::ui::state(builder, control, _levels_channel_kind(owner));
            if (request && request->serial != state->applied_channel)
            {
                state->applied_channel = request->serial;
                if (request->channel <= (uint32_t)levels_channel_t::blue && request->channel != state->channel)
                {
                    if (state->drag != _levels_handle_t::none)
                    {
                        _levels_end_drag(state, value, &event);
                    }
                    state->channel = request->channel;
                    event.channel_changed = true;
                }
            }
            levels_t *levels = _levels_selected(value, state->channel);

            box_t column = {};
            column.id = named.id;
            column.key = named.key;
            column.width = options.width > 0.0f ? fixed(options.width) : grow();
            column.gap = points(6.0f);
            column.disabled = options.disabled;
            column.source = source;
            begin_box(builder, column, source);

            // 1. the channel and Auto
            if (!options.no_channel || !options.no_auto)
            {
                begin_box(builder, {.id = "head", .width = grow(), .direction = direction_t::row, .gap = points(8.0f), .align_y = alignment_t::center}, source);
                if (!options.no_channel)
                {
                    static const char *const CHANNELS[] = {"Master", "Red", "Green", "Blue"};
                    uint32_t chosen = state->channel;
                    if (dropdown(builder, "##channel", CHANNELS, PYCO_COUNT_OF(CHANNELS), &chosen, 110.0f, source) && chosen != state->channel)
                    {
                        // A channel change reports `channel_changed` and nothing else: the value
                        // did not move, only which of its four the control is showing. A drag is
                        // ended first, on its own channel, for the request's reason above.
                        if (state->drag != _levels_handle_t::none)
                        {
                            _levels_end_drag(state, value, &event);
                        }
                        state->channel = chosen;
                        levels = _levels_selected(value, state->channel);
                        event.channel_changed = true;
                    }
                }
                spacer(builder);
                if (!options.no_auto && button(builder, "Auto", {.disabled = !editable || !options.histogram}, source))
                {
                    levels_t before = *levels;
                    levels_auto(levels, *options.histogram, _levels_histogram_channel(state->channel));
                    event.auto_pressed = true;
                    // A button is a whole edit, as a key is - when it made one. Auto pressed on
                    // levels it already set moves nothing, and an undo step for nothing is a
                    // step a person has to press Undo through to reach the one they wanted.
                    if (_levels_differs(before, *levels))
                    {
                        event.changed = true;
                        event.committed = true;
                    }
                }
                end_box(builder);
            }

            // 2. the histogram and the three input handles under it
            uint32_t channels = options.channels ? options.channels : _levels_histogram_bit(state->channel);
            histogram_view(builder, options.histogram,
                           {.height = HISTOGRAM_HEIGHT, .channels = channels, .logarithmic = options.logarithmic, .clipping = true, .source = source}, source);
            element_result_t histogram_was = element_result(builder, child_id(control, "histogram"));
            float32_t width = histogram_was.rectangle.width / histogram_was.scale; // by the scale it was solved at
            if (!(width > 1.0f))
            {
                width = options.width > 0.0f ? options.width : 1.0f; // the frame before the solve has placed it
            }
            _levels_track_t input = {{_levels_handle_t::input_black, _levels_handle_t::input_gamma, _levels_handle_t::input_white}, 3};
            if (_levels_track(builder, control, "input_track", input, value, *levels, state, editable, width, source, &event))
            {
                event.changed = true;
            }

            // 3. the three fields, which are the other door on the same three numbers
            begin_box(builder, {.id = "fields", .width = grow(), .direction = direction_t::row, .gap = points(8.0f)}, source);
            int32_t black = (int32_t)(levels->input_black * 255.0f + 0.5f);
            float64_t gamma = (float64_t)_levels_gamma(levels->input_gamma);
            int32_t white = (int32_t)(_levels_white(levels->input_white) * 255.0f + 0.5f);
            number_field_options_t number = {};
            number.minimum = 0.0;
            number.maximum = 255.0;
            number.read_only = options.read_only;
            number.width = 0.0f;
            field_event_t black_event = number_field(builder, "##black", &black, number, source);
            if (black_event.changed)
            {
                event.changed |= _levels_set_handle(levels, _levels_handle_t::input_black, (float32_t)black / 255.0f);
            }
            _levels_merge(&event, black_event);
            number_field_options_t gamma_options = {};
            gamma_options.minimum = (float64_t)LEVELS_GAMMA_MINIMUM;
            gamma_options.maximum = (float64_t)LEVELS_GAMMA_MAXIMUM;
            gamma_options.decimals = 2;
            gamma_options.step = 0.01;
            gamma_options.read_only = options.read_only;
            field_event_t gamma_event = number_field(builder, "##gamma", &gamma, gamma_options, source);
            if (gamma_event.changed)
            {
                // Against the gamma the value *means*, so a 1.00 typed over a zeroed value - which
                // reads as 1 - is no change, though it does write the 1 down.
                float32_t settled = clamp((float32_t)gamma, LEVELS_GAMMA_MINIMUM, LEVELS_GAMMA_MAXIMUM);
                event.changed |= settled != _levels_gamma(levels->input_gamma);
                levels->input_gamma = settled;
            }
            _levels_merge(&event, gamma_event);
            field_event_t white_event = number_field(builder, "##white", &white, number, source);
            if (white_event.changed)
            {
                event.changed |= _levels_set_handle(levels, _levels_handle_t::input_white, (float32_t)white / 255.0f);
            }
            _levels_merge(&event, white_event);
            end_box(builder);

            // 4. the output ramp: black to white through the two-color paint, a two-stop run
            //    underneath
            if (!options.no_output)
            {
                spacer(builder, 2.0f);
                box(builder, {.id = "ramp", .width = grow(), .height = fixed(LEVELS_RAMP_HEIGHT), .style = {.fill = gradient({0.0f, 0.0f, 0.0f, 1.0f}, {1.0f, 1.0f, 1.0f, 1.0f}, {0.0f, 0.5f}, {1.0f, 0.5f}), .border = solid(tokens.border), .border_width = pixels(1)}},
                    source);
                _levels_track_t output = {{_levels_handle_t::output_black, _levels_handle_t::output_white, _levels_handle_t::none}, 2};
                if (_levels_track(builder, control, "output_track", output, value, *levels, state, editable, width, source, &event))
                {
                    event.changed = true;
                }
                begin_box(builder, {.id = "output_fields", .width = grow(), .direction = direction_t::row, .gap = points(8.0f)}, source);
                int32_t output_black = (int32_t)(levels->output_black * 255.0f + 0.5f);
                int32_t output_white = (int32_t)(_levels_white(levels->output_white) * 255.0f + 0.5f);
                field_event_t output_black_event = number_field(builder, "##output_black", &output_black, number, source);
                if (output_black_event.changed)
                {
                    event.changed |= _levels_set_handle(levels, _levels_handle_t::output_black, (float32_t)output_black / 255.0f);
                }
                _levels_merge(&event, output_black_event);
                field_event_t output_white_event = number_field(builder, "##output_white", &output_white, number, source);
                if (output_white_event.changed)
                {
                    event.changed |= _levels_set_handle(levels, _levels_handle_t::output_white, (float32_t)output_white / 255.0f);
                }
                _levels_merge(&event, output_white_event);
                end_box(builder);
            }
            end_box(builder);

            event.channel = (levels_channel_t)state->channel;
            if (!editable)
            {
                event.changed = false; // a read-only or disabled control reports no edit it did not make
                event.committed = false;
                event.cancelled = false;
            }
            return event;
        }

        void levels_set_channel(builder_t builder, const char *label, levels_channel_t channel, uint64_t key)
        {
            uint64_t control = id(builder, label, key);
            _levels_channel_request_t *request = (_levels_channel_request_t *)write_state(builder, control, _levels_channel_kind(context(builder)));
            if (!request)
            {
                return;
            }
            // A **serial** and not a flag: the control reads this kind and never writes it, so
            // there is exactly one writer however the two calls are ordered in a frame. A flag
            // would need the control to clear it, which is the second writer this exists to avoid.
            request->serial++;
            request->channel = (uint32_t)channel;
        }

    } // namespace ui
} // namespace pyco
