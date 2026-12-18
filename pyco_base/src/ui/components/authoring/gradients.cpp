// gradients.cpp - the editor over a run of stops, and the field that opens it.
//
// The value is core's `gradient_t` - a fixed array of stops kept sorted - and it is the app's: the
// editor writes it in place and keeps a copy only to tell its own edits from everybody else's.
// The ramp is a rect filled with the run through the paint every box takes, so what the editor
// shows is what a style gets on whichever backend, and nothing here samples a color on the CPU to
// draw one.
//
// The rule that shapes the file: **a stop is a thing, not an index.** The run is kept sorted, so a
// stop dragged past its neighbour changes index under the pointer - and the selection, the mark
// the pointer is holding and the stop the color picker is open for all have to follow the stop.
// So every stop carries an identity in the editor's state, dealt when the editor first sees the run
// and again whenever the run changes behind it, and carried through every insert, remove and
// re-sort the editor makes itself. Everything here that names a stop names it by that.

#include "internal.h"
#include <math.h>

namespace pyco
{
    namespace ui
    {
        // ---- the state -------------------------------------------------------------------------

        enum class _gradient_drag_t : uint32_t
        {
            none = 0,
            stop,     // a stop, along the track and off it
            midpoint, // a diamond, between its segment's two stops
        };

        // What the snapshot keeps per stop: the stop and its identity, so Escape puts the names
        // back with the stops and the selection is still on the stop it was on.
        struct _gradient_snapshot_entry_t
        {
            gradient_stop_t stop;
            uint32_t identity;
        };

        struct _gradient_state_t
        {
            gradient_t known;                            // the run as this editor last left it: any other run is an edit from outside, and the identities are dealt afresh
            uint32_t identities[GRADIENT_MAXIMUM_STOPS]; // per index; never 0
            uint32_t next_identity;                      // the next one to deal; 0 until the editor has seen a run
            uint32_t selected;                           // an identity; 0 = no stop is selected
            _gradient_drag_t drag;                       //
            uint32_t drag_identity;                      // the stop dragged, or the stop whose outgoing segment's midpoint is
            bool drag_added;                             // the press added the stop, so the track holds the gesture and not a mark
            bool drag_out;                               // the stop is off the track - written while the drag runs, because the release has no pointer
            float32_t press_position;                    // the dragged thing's place along the run at the press
            _authoring_snapshot_t snapshot;              // _gradient_snapshot_entry_t, one per stop, at the press
            uint32_t picker_identity;                    // the stop the color picker's layer was opened for
            color_t picker_before;                       // its color then: the picker's "before" swatch
        };

        static void _gradient_state_release(void *value, void *user_data)
        {
            PYCO_UNUSED(user_data);
            _gradient_state_t *state = (_gradient_state_t *)value;
            if (state)
            {
                _authoring_snapshot_free(&state->snapshot);
            }
        }

        static state_kind_t _gradient_state_kind(context_t owner)
        {
            return register_state(owner, "ui.gradient_editor", sizeof(_gradient_state_t), alignof(_gradient_state_t), state_lifetime_t::while_declared,
                                  _gradient_state_release, nullptr);
        }

        static uint32_t _gradient_count(const gradient_t &value) { return minimum(value.stop_count, GRADIENT_MAXIMUM_STOPS); }

        // Field by field and never a memcmp, which would compare the padding as well.
        static bool _gradient_same(const gradient_t &first, const gradient_t &second)
        {
            if (first.space != second.space || first.spread != second.spread || _gradient_count(first) != _gradient_count(second))
            {
                return false;
            }
            for (uint32_t stop = 0; stop < _gradient_count(first); stop++)
            {
                const gradient_stop_t &one = first.stops[stop];
                const gradient_stop_t &other = second.stops[stop];
                if (one.position != other.position || one.midpoint != other.midpoint || one.color != other.color)
                {
                    return false;
                }
            }
            return true;
        }

        // Where a stop is now, by its identity; `count` when it is gone.
        static uint32_t _gradient_index(const _gradient_state_t &state, uint32_t count, uint32_t identity)
        {
            for (uint32_t index = 0; identity && index < count; index++)
            {
                if (state.identities[index] == identity)
                {
                    return index;
                }
            }
            return count;
        }

        static uint32_t _gradient_deal(_gradient_state_t *state)
        {
            if (state->next_identity == 0)
            {
                state->next_identity = 1;
            }
            return state->next_identity++;
        }

        // **A run changed behind the editor gets new identities.** An app reversing it from a menu,
        // a second editor over the same value, a file loaded into it: none of those says which stop
        // became which, so the only honest answer is fresh names - and the selection stays on the
        // index it had, which for every edit an app makes through gradient_* is the stop the person
        // was looking at or its mirror. A drag in flight over a run that changed under it is over.
        static void _gradient_sync(_gradient_state_t *state, const gradient_t &value)
        {
            if (state->next_identity != 0 && _gradient_same(state->known, value))
            {
                return;
            }
            uint32_t count = _gradient_count(value);
            uint32_t selected = state->selected ? _gradient_index(*state, _gradient_count(state->known), state->selected) : GRADIENT_MAXIMUM_STOPS;
            for (uint32_t index = 0; index < GRADIENT_MAXIMUM_STOPS; index++)
            {
                state->identities[index] = index < count ? _gradient_deal(state) : 0;
            }
            state->selected = selected < count ? state->identities[selected] : 0;
            state->drag = _gradient_drag_t::none;
            state->drag_added = false;
            state->drag_out = false;
            state->picker_identity = 0;
            _authoring_snapshot_free(&state->snapshot);
            state->known = value;
        }

        // A stop moved to `position` and the run kept sorted around it, the identities travelling
        // with the stops - which is the whole of "the selection follows the stop". A stop placed on
        // another's position stays on the side it came from. Returns where it is now.
        static uint32_t _gradient_place(gradient_t *value, _gradient_state_t *state, uint32_t index, float32_t position)
        {
            uint32_t count = _gradient_count(*value);
            if (index >= count)
            {
                return index;
            }
            gradient_stop_t *stops = value->stops;
            stops[index].position = clamp(position, 0.0f, 1.0f);
            while (index > 0 && stops[index - 1].position > stops[index].position)
            {
                gradient_stop_t stop = stops[index - 1];
                stops[index - 1] = stops[index];
                stops[index] = stop;
                uint32_t identity = state->identities[index - 1];
                state->identities[index - 1] = state->identities[index];
                state->identities[index] = identity;
                index--;
            }
            while (index + 1 < count && stops[index + 1].position < stops[index].position)
            {
                gradient_stop_t stop = stops[index + 1];
                stops[index + 1] = stops[index];
                stops[index] = stop;
                uint32_t identity = state->identities[index + 1];
                state->identities[index + 1] = state->identities[index];
                state->identities[index] = identity;
                index++;
            }
            return index;
        }

        // A stop of the run's own color at `position` (gradient_insert_stop), with a new identity;
        // GRADIENT_MAXIMUM_STOPS when the run is full.
        static uint32_t _gradient_add(gradient_t *value, _gradient_state_t *state, float32_t position)
        {
            uint32_t index = gradient_insert_stop(value, clamp(position, 0.0f, 1.0f));
            if (index >= GRADIENT_MAXIMUM_STOPS)
            {
                return GRADIENT_MAXIMUM_STOPS;
            }
            for (uint32_t moved = _gradient_count(*value) - 1; moved > index; moved--)
            {
                state->identities[moved] = state->identities[moved - 1];
            }
            state->identities[index] = _gradient_deal(state);
            return index;
        }

        static void _gradient_remove(gradient_t *value, _gradient_state_t *state, uint32_t index)
        {
            uint32_t count = _gradient_count(*value);
            if (index >= count)
            {
                return;
            }
            gradient_remove_stop(value, index);
            for (uint32_t moved = index; moved + 1 < count; moved++)
            {
                state->identities[moved] = state->identities[moved + 1];
            }
            state->identities[count - 1] = 0;
        }

        // **The error tint and the removal are one answer.** A stop is out when the drag holding it
        // has pulled it off the track and there are more than two - the release takes such a stop
        // away and the mark wears the error tint while it is out, and both ask this, so the preview
        // cannot promise one thing and the release do another.
        static bool _gradient_stop_out(const _gradient_state_t &state, uint32_t count, uint32_t identity)
        {
            return state.drag == _gradient_drag_t::stop && state.drag_out && state.drag_identity == identity && count > 2;
        }

        static float32_t _gradient_hint(const gradient_stop_t &stop) { return stop.midpoint > 0.0f ? stop.midpoint : 0.5f; }

        // ---- the geometry --------------------------------------------------------------------------
        // The ramp and the track share one horizontal scale: position 0 is half a mark in from the
        // left and position 1 half a mark in from the right, so the two end stops' marks are whole
        // and whole-hit rather than half outside the control - the curve editor's margin, said for
        // one axis.

        struct _gradient_scale_t
        {
            float32_t inset; // points either side of the run
            float32_t span;  // points from position 0 to position 1
        };

        static _gradient_scale_t _gradient_scale(float32_t width)
        {
            float32_t inset = GRADIENT_STOP_SIZE * 0.5f;
            return {inset, maximum(width - inset * 2.0f, 1.0f)};
        }

        static float32_t _gradient_x(const _gradient_scale_t &scale, float32_t position) { return scale.inset + position * scale.span; }

        // A stop's mark and its hit box, and a diamond's: one function each, the family's rule - a
        // target the eye can see and the pointer cannot hit is worse than no target. Both **hang
        // from the top of the track**, which sits flush under the ramp: a stop's house has its
        // roof's tip on the ramp's bottom edge at the stop's place, which is what the roof is for -
        // a tip that points at empty space says nothing about where on the run the stop is - and a
        // diamond hangs at roof height between its two stops' houses, in the same strip.
        static rectangle_t _gradient_stop_box(const _gradient_scale_t &scale, float32_t position)
        {
            return _authoring_handle_box({_gradient_x(scale, position), GRADIENT_STOP_SIZE * 0.5f}, GRADIENT_STOP_SIZE);
        }

        static rectangle_t _gradient_diamond_box(const _gradient_scale_t &scale, float32_t place)
        {
            return _authoring_handle_box({_gradient_x(scale, place), GRADIENT_DIAMOND_SIZE * 0.5f}, GRADIENT_DIAMOND_SIZE);
        }

        // A midpoint's place along the run: between its segment's two stops, at the hint.
        static float32_t _gradient_midpoint_place(const gradient_t &value, uint32_t segment)
        {
            const gradient_stop_t &near = value.stops[segment];
            const gradient_stop_t &far = value.stops[segment + 1];
            return near.position + _gradient_hint(near) * (far.position - near.position);
        }

        // The segments whose diamonds are offered: the selected stop's two, which is Photoshop's
        // rule - with every diamond shown the track is unreadable.
        static bool _gradient_diamond_offered(const gradient_t &value, uint32_t selected, uint32_t segment)
        {
            return selected < _gradient_count(value) && segment + 1 < _gradient_count(value) && (segment == selected || segment + 1 == selected) &&
                   value.stops[segment + 1].position > value.stops[segment].position;
        }

        // ---- the drawing ---------------------------------------------------------------------------

        // The editor's colors off the theme alone, so a headless case measures them per preset:
        // the selected mark against the track and against the checkerboard is a number and not a
        // look, the lesson table_stripe taught.
        _gradient_tokens_t _gradient_theme(const theme_t &tokens)
        {
            _gradient_tokens_t out = {};
            out.ground = tokens.background;
            out.outline = tokens.text_muted;
            out.selected = tokens.selection.a > 0.0f ? tokens.selection : tokens.accent;
            // The selected mark's roof is the selection color and its ring is the text color, and
            // the reason is the **track**, which is what the ring stands on: measured per preset
            // (test_ui_gradient_theme), `text` is at least 0.47 from the ground on every one, where
            // the selection color comes as close as 0.08 (tiniri_light) and 0.09 (one_dark). The
            // roof carries "selected"; the ring is the outline that has to read whatever the roof
            // is. Against the checkerboard's light square the order reverses - `text` is only 0.036
            // from it on default and one_dark - but the checkerboard sits inside the ring, behind a
            // translucent stop's body, and never where the ring is read against.
            out.ring = tokens.text;
            out.error = tokens.error.a > 0.0f ? tokens.error : color_t{0.9f, 0.25f, 0.2f, 1.0f};
            out.border = tokens.border;
            return out;
        }

        // A stop's mark: a house hanging from the ramp with its roof's tip on the stop's place, the
        // stop's color in its body over the checkerboard. Selected, its roof is filled and the
        // whole of it ringed; out of the track, it wears the error tint.
        static void _gradient_draw_stop(builder_t builder, render_buffer_t buffer, rectangle_t box, color_t color, const _gradient_tokens_t &tokens, bool selected, bool out,
                                        bool lit, bool held, float32_t alpha, color_t wash)
        {
            if (lit)
            {
                add_rect(buffer, box, {.fill = solid(_fade(wash, held ? LEADING_ZONE_ACTIVE : LEADING_ZONE_HOVER)), .corner_radius = corners(2.0f)});
            }
            float32_t eaves = box.y + box.height * 0.42f;
            vector2_t house[5] = {{box.x + box.width * 0.5f, box.y}, {box.x + box.width, eaves}, {box.x + box.width, box.y + box.height}, {box.x, box.y + box.height}, {box.x, eaves}};
            vector2_t roof[3] = {house[0], house[1], house[4]};
            color_t line = out ? tokens.error : (selected ? tokens.ring : tokens.outline);
            add_convex(buffer, house, 5, solid(_fade(tokens.ground, alpha)));
            if (selected || out)
            {
                add_convex(buffer, roof, 3, solid(_fade(out ? tokens.error : tokens.selected, alpha)));
            }
            rectangle_t body = {box.x + 1.5f, eaves + 0.5f, box.width - 3.0f, box.y + box.height - eaves - 2.0f};
            if (color.a < 1.0f)
            {
                _checkerboard(builder, buffer, body, 2.5f, {}, alpha);
            }
            add_rect(buffer, body, {.fill = solid(_fade(color, alpha))});
            stroke_t outline = {};
            outline.width = selected || out ? points(1.5f) : pixels(1);
            outline.join = shapes::join_t::miter;
            outline.paint = solid(_fade(line, alpha));
            outline.closed = true;
            add_stroke(buffer, house, 5, outline);
        }

        static void _gradient_draw_diamond(render_buffer_t buffer, rectangle_t box, const _gradient_tokens_t &tokens, bool lit, bool held, float32_t alpha,
                                           color_t wash)
        {
            if (lit)
            {
                add_rect(buffer, box, {.fill = solid(_fade(wash, held ? LEADING_ZONE_ACTIVE : LEADING_ZONE_HOVER)), .corner_radius = corners(2.0f)});
            }
            float32_t middle_x = box.x + box.width * 0.5f;
            float32_t middle_y = box.y + box.height * 0.5f;
            float32_t reach = box.width * 0.42f;
            vector2_t diamond[4] = {{middle_x, middle_y - reach}, {middle_x + reach, middle_y}, {middle_x, middle_y + reach}, {middle_x - reach, middle_y}};
            add_convex(buffer, diamond, 4, solid(_fade(held ? tokens.selected : tokens.ground, alpha)));
            stroke_t outline = {};
            outline.width = pixels(1);
            outline.join = shapes::join_t::miter;
            outline.paint = solid(_fade(tokens.outline, alpha));
            outline.closed = true;
            add_stroke(buffer, diamond, 4, outline);
        }

        // A run laid over a box, the checkerboard under it: the ramp, the field's swatch and the
        // geometry preview all read a run the same way. **Dimmed is a wash of the ground over the
        // run, never the run's own alphas scaled**: a run whose stops were all made translucent
        // shows the checkerboard straight through, which says the run *has* transparency - on a
        // light preset a disabled opaque ramp read as a see-through one. The wash fades whatever is
        // there toward what it sits on, so an opaque run stays opaque and a transparent stop still
        // shows its checkerboard, only fainter.
        static void _gradient_draw_run(builder_t builder, render_buffer_t buffer, rectangle_t box, const gradient_t *run, const gradient_geometry_t &geometry, corners_t radius,
                                       color_t border, color_t ground, float32_t alpha)
        {
            _checkerboard(builder, buffer, box, maximum(3.0f, minimum(box.height * 0.25f, 6.0f)), radius);
            add_rect(buffer, box, {.fill = gradient(run, geometry), .corner_radius = radius});
            if (alpha < 1.0f)
            {
                add_rect(buffer, box, {.fill = solid({ground.r, ground.g, ground.b, 1.0f - alpha}), .corner_radius = radius});
            }
            add_rect(buffer, box, {.border = solid(_fade(border, alpha)), .border_width = pixels(1), .corner_radius = radius});
        }

        // ---- the keys ------------------------------------------------------------------------------
        // Left and Right walk the stops even read-only, since selecting is not editing; the nudges
        // and the removal only where the run may change; Escape only while it has something to do,
        // so an editor in a dialog lets Escape through to the dialog when it has nothing to say.
        constexpr uint32_t GRADIENT_CHORDS = 11;

        static uint32_t _gradient_chords(chord_t *chords, bool editable, bool escape)
        {
            uint32_t count = 0;
            chords[count++] = {application::key_t::left, 0};
            chords[count++] = {application::key_t::right, 0};
            if (editable)
            {
                chords[count++] = {application::key_t::left, application::MODIFIER_SHIFT};
                chords[count++] = {application::key_t::right, application::MODIFIER_SHIFT};
                chords[count++] = {application::key_t::left, application::MODIFIER_SHIFT | application::MODIFIER_CONTROL};
                chords[count++] = {application::key_t::right, application::MODIFIER_SHIFT | application::MODIFIER_CONTROL};
                chords[count++] = {application::key_t::left, application::MODIFIER_SHIFT | application::MODIFIER_SUPER};
                chords[count++] = {application::key_t::right, application::MODIFIER_SHIFT | application::MODIFIER_SUPER};
                chords[count++] = {application::key_t::delete_key, 0};
                chords[count++] = {application::key_t::backspace, 0};
            }
            if (escape)
            {
                chords[count++] = {application::key_t::escape, 0};
            }
            return count;
        }

        // A field's report folded into the editor's, as the levels control folds its fields': the
        // field says when its edit is committed or put back and when the keyboard came and went, and
        // only the editor can say whether the number it wrote back moved the run.
        static void _gradient_merge(gradient_event_t *event, const field_event_t &field)
        {
            event->committed = event->committed || field.committed;
            event->cancelled = event->cancelled || field.cancelled;
            event->activated = event->activated || field.activated;
            event->deactivated = event->deactivated || field.deactivated;
        }

        static void _gradient_end_drag(_gradient_state_t *state)
        {
            state->drag = _gradient_drag_t::none;
            state->drag_added = false;
            state->drag_out = false;
            _authoring_snapshot_free(&state->snapshot);
        }

        // The stops and their identities as they are: what Escape puts back.
        static bool _gradient_snapshot(_gradient_state_t *state, allocator_t *allocator, const gradient_t &value)
        {
            _gradient_snapshot_entry_t entries[GRADIENT_MAXIMUM_STOPS];
            uint32_t count = _gradient_count(value);
            for (uint32_t index = 0; index < count; index++)
            {
                entries[index] = {value.stops[index], state->identities[index]};
            }
            return _authoring_snapshot_take(&state->snapshot, allocator, entries, count, sizeof(_gradient_snapshot_entry_t));
        }

        // Whether the run is no longer what the snapshot holds - the stops and their count, which
        // is all a gesture moves - and so whether the gesture was an edit. A press and a release
        // that moved nothing selected a stop and edited nothing, and an undo step for nothing is
        // one a person has to press Undo through to reach the one they wanted. The identities are
        // the editor's and not the value's, so they are not compared: a stop added and pulled
        // straight back off the track leaves the run it found, and reports stop_added and
        // stop_removed with no `committed`. Field by field, never a memcmp over the padding.
        static bool _gradient_differs(const _gradient_state_t &state, const gradient_t &value)
        {
            uint32_t count = _gradient_count(value);
            if (state.snapshot.length != count)
            {
                return true;
            }
            const _gradient_snapshot_entry_t *entries = (const _gradient_snapshot_entry_t *)state.snapshot.bytes;
            for (uint32_t index = 0; index < count; index++)
            {
                const gradient_stop_t &was = entries[index].stop;
                const gradient_stop_t &now = value.stops[index];
                if (was.position != now.position || was.midpoint != now.midpoint || was.color != now.color)
                {
                    return true;
                }
            }
            return false;
        }

        // The run put back as the snapshot holds it, identities and all - an empty run back to empty.
        // True when there was a snapshot to put back; `moved` says whether that changed the run,
        // which are two answers and not one: a cancel that restored an unmoved run is a cancel that
        // changed nothing.
        static bool _gradient_restore(_gradient_state_t *state, gradient_t *value, bool *moved)
        {
            _gradient_snapshot_entry_t entries[GRADIENT_MAXIMUM_STOPS];
            uint32_t count = 0;
            if (!_authoring_snapshot_restore(state->snapshot, entries, &count, GRADIENT_MAXIMUM_STOPS))
            {
                return false;
            }
            bool differs = count != _gradient_count(*value);
            for (uint32_t index = 0; index < GRADIENT_MAXIMUM_STOPS; index++)
            {
                gradient_stop_t stop = index < count ? entries[index].stop : gradient_stop_t{};
                const gradient_stop_t &was = value->stops[index];
                differs = differs || stop.position != was.position || stop.midpoint != was.midpoint || stop.color != was.color;
                value->stops[index] = stop;
                state->identities[index] = index < count ? entries[index].identity : 0;
            }
            value->stop_count = count;
            *moved = differs;
            return true;
        }

        // ---- the editor ----------------------------------------------------------------------------

        constexpr float32_t _GRADIENT_GAP = 6.0f; // points between the editor's parts, down the column and across its rows

        static const char *const _SPACE_NAMES[] = {"sRGB", "Linear", "OKLab"};
        static const char *const _SPREAD_NAMES[] = {"Pad", "Repeat", "Reflect"};
        static const char *const _KIND_NAMES[] = {"Linear", "Radial", "Angular"};

        gradient_event_t gradient_editor(builder_t builder, const char *label, gradient_t *value, const gradient_editor_options_t &options, source_t source)
        {
            gradient_event_t event = {};
            if (!value)
            {
                set_error("ui::gradient_editor: a value is required");
                return event;
            }
            // The option, where set, wins - `box_t::source`'s rule: a component passes its caller's
            // place through it, and the call's own is what stands where it passed none. It stood the
            // other way round here, where the option was read by nothing: a call's own place is
            // always there in a debug build.
            source = options.source.file ? options.source : source;
            context_t owner = context(builder);
            const theme_t &theme_tokens = theme(builder);
            _gradient_tokens_t tokens = _gradient_theme(theme_tokens);
            float32_t points_scale = scale(builder);
            _label_t named = _label(builder, label, options.id, options.key);
            uint64_t control = id(builder, named.id, named.key);
            uint64_t track_id = child_id(control, "track");
            uint64_t picker_layer = child_id(control, "picker");
            _gradient_state_t *state = (_gradient_state_t *)write_state(builder, control, _gradient_state_kind(owner));
            if (!state)
            {
                return event;
            }
            value->stop_count = _gradient_count(*value);
            _gradient_sync(state, *value);
            bool interactive = !options.disabled;
            bool editable = interactive && !options.read_only;
            uint32_t selected_before = state->selected;

            item_t track = interaction(builder, track_id);
            // The remove button beside the strip: the small control, so the one of each preset that
            // is nearest the ramp's own height, and what it takes from the strip's width.
            float32_t remove_size = control_height(builder, control_size_t::small);
            float32_t width = track.rectangle.width / track.scale; // last frame's pixels, by the scale they were solved at
            if (!(width > 1.0f))
            {
                width = options.width > 0.0f ? maximum(options.width - _GRADIENT_GAP - remove_size, 1.0f) : 1.0f; // the frame before the solve has placed it
            }
            _gradient_scale_t run_scale = _gradient_scale(width);

            // ---- the presses ------------------------------------------------------------------
            // Read before anything is declared: where a mark is drawn this frame depends on what its
            // own drag did to it.
            bool press_on_child = false;
            uint32_t count = _gradient_count(*value);
            for (uint32_t index = 0; interactive && index < count; index++)
            {
                uint32_t identity = state->identities[index];
                item_t mark = interaction(builder, child_id(track_id, "stop", identity));
                if (mark.pressed)
                {
                    press_on_child = true;
                    if (state->selected != identity)
                    {
                        state->selected = identity;
                    }
                    // A right press selects and begins nothing: its menu is the app's, reported
                    // at the click below.
                    if (mark.button == POINTER_BUTTON_LEFT && editable && _gradient_snapshot(state, allocator(owner), *value))
                    {
                        state->drag = _gradient_drag_t::stop;
                        state->drag_identity = identity;
                        state->drag_added = false;
                        state->drag_out = false;
                        state->press_position = value->stops[index].position;
                    }
                }
                if (mark.right_clicked)
                {
                    state->selected = identity;
                    event.context_menu = true;
                    event.stop = index;
                }
                // A double click opens the picker for that stop, in a layer anchored to its mark -
                // the color field's layer, which a press inside never closes, since it holds fields.
                if (mark.double_clicked)
                {
                    state->picker_identity = identity;
                    state->picker_before = value->stops[index].color;
                    open(builder, picker_layer, {.kind = layer_kind_t::popup, .anchor_id = child_id(track_id, "stop", identity), .placement = {.gap = POPUP_GAP}});
                }
                if (!options.no_midpoints && index + 1 < count)
                {
                    item_t diamond = interaction(builder, child_id(track_id, "midpoint", identity));
                    if (diamond.pressed)
                    {
                        press_on_child = true;
                        if (editable && diamond.button == POINTER_BUTTON_LEFT && _gradient_snapshot(state, allocator(owner), *value))
                        {
                            state->drag = _gradient_drag_t::midpoint;
                            state->drag_identity = identity;
                            state->drag_added = false;
                            state->drag_out = false;
                            state->press_position = _gradient_midpoint_place(*value, index);
                        }
                    }
                }
            }

            // A press on the track's empty space adds a stop there with the color the run has
            // there, selects it, and **the same press drags it**: one gesture places a stop and puts
            // it where it belongs. The snapshot is taken before the add, which is what makes Escape
            // take the new stop away again. Refused when the run is full and under read_only.
            if (interactive && track.pressed && !press_on_child && track.button == POINTER_BUTTON_LEFT && editable && count < GRADIENT_MAXIMUM_STOPS &&
                _gradient_snapshot(state, allocator(owner), *value))
            {
                float32_t position = clamp((track.pointer.x / track.scale - run_scale.inset) / run_scale.span, 0.0f, 1.0f);
                uint32_t added = _gradient_add(value, state, position);
                if (added < GRADIENT_MAXIMUM_STOPS)
                {
                    state->selected = state->identities[added];
                    state->drag = _gradient_drag_t::stop;
                    state->drag_identity = state->identities[added];
                    state->drag_added = true;
                    state->drag_out = false;
                    state->press_position = value->stops[added].position;
                    event.stop_added = true;
                    event.stop = added;
                    event.changed = true;
                }
                else
                {
                    _authoring_snapshot_free(&state->snapshot);
                }
            }

            // ---- has the gesture ended? -----------------------------------------------------------
            // Asked before the drag is applied, because the frame that reports a release has no
            // travel in it at all: applied there, the drag would put the stop back where the press
            // began. Anything the release acts on - whether the stop is off the track - has been
            // written down while the drag ran.
            count = _gradient_count(*value);
            uint64_t holder_id = track_id;
            if (state->drag == _gradient_drag_t::stop && !state->drag_added)
            {
                holder_id = child_id(track_id, "stop", state->drag_identity);
            }
            else if (state->drag == _gradient_drag_t::midpoint)
            {
                holder_id = child_id(track_id, "midpoint", state->drag_identity);
            }
            item_t holder = interaction(builder, holder_id);
            bool released = state->drag != _gradient_drag_t::none && holder.released;
            // **A drag lives while the item holding it is held.** The core lets go of a gesture with
            // no release when the window loses focus or the input queue overflows; a frame where the
            // holder is neither held nor released is a gesture that ended some other way, and it
            // ends here with the stops where the drag left them and `committed` said once if they
            // moved - and an off-track stop is **kept**, since nobody let go of it off the track.
            if (state->drag != _gradient_drag_t::none && !released && !holder.held)
            {
                if (editable && _gradient_differs(*state, *value))
                {
                    event.committed = true;
                }
                _gradient_end_drag(state);
            }

            // ---- the drag, while it runs ----------------------------------------------------------
            // Absolute travel from the press, never accumulated deltas: the same travel driven twice
            // moves the same distance.
            if (editable && state->drag != _gradient_drag_t::none && !released && holder.held)
            {
                vector2_t travel = {holder.drag_total.x / points_scale, holder.drag_total.y / points_scale};
                uint32_t index = _gradient_index(*state, count, state->drag_identity);
                if (state->drag == _gradient_drag_t::stop && index < count)
                {
                    float32_t wanted = clamp(state->press_position + travel.x / run_scale.span, 0.0f, 1.0f);
                    if (wanted != value->stops[index].position)
                    {
                        _gradient_place(value, state, index, wanted);
                        event.changed = true;
                    }
                    state->drag_out = fabsf(travel.y) > GRADIENT_REMOVE_DISTANCE && count > 2;
                }
                else if (state->drag == _gradient_drag_t::midpoint && index + 1 < count)
                {
                    const gradient_stop_t &near = value->stops[index];
                    const gradient_stop_t &far = value->stops[index + 1];
                    float32_t span = far.position - near.position;
                    if (span > 0.0f)
                    {
                        float32_t hint = clamp((state->press_position + travel.x / run_scale.span - near.position) / span, GRADIENT_MIDPOINT_MINIMUM, 1.0f - GRADIENT_MIDPOINT_MINIMUM);
                        if (hint != _gradient_hint(near))
                        {
                            value->stops[index].midpoint = hint;
                            event.changed = true;
                        }
                    }
                }
            }

            // ---- what the release does -----------------------------------------------------------
            if (released)
            {
                uint32_t index = _gradient_index(*state, count, state->drag_identity);
                if (editable && index < count && _gradient_stop_out(*state, count, state->drag_identity))
                {
                    _gradient_remove(value, state, index);
                    if (state->selected == state->drag_identity)
                    {
                        state->selected = 0;
                    }
                    event.stop_removed = true;
                    event.stop = index;
                    event.changed = true;
                }
                // Asked of the snapshot before it is given back: a release is an edit only when
                // the run is not the one the press found.
                if (editable && _gradient_differs(*state, *value))
                {
                    event.committed = true;
                }
                _gradient_end_drag(state);
            }

            // ---- the keyboard --------------------------------------------------------------------
            count = _gradient_count(*value);
            for (uint32_t key_index = 0; key_index < track.key_count; key_index++)
            {
                const key_event_t &chord = track.keys[key_index];
                uint32_t index = _gradient_index(*state, count, state->selected);
                bool shift = (chord.modifiers & application::MODIFIER_SHIFT) != 0;
                bool fine = (chord.modifiers & (application::MODIFIER_CONTROL | application::MODIFIER_SUPER)) != 0;
                switch (chord.key)
                {
                case application::key_t::escape:
                {
                    if (state->drag != _gradient_drag_t::none)
                    {
                        // everything back as it was at the press, identities too - which takes a
                        // stop the same press added away with it, the first of an empty run
                        // included. `cancelled` for a restore that happened, `changed` for one
                        // that moved something.
                        bool moved = false;
                        if (_gradient_restore(state, value, &moved))
                        {
                            event.changed = event.changed || moved;
                            event.cancelled = true;
                        }
                        _gradient_end_drag(state);
                        if (_gradient_index(*state, _gradient_count(*value), state->selected) >= _gradient_count(*value))
                        {
                            state->selected = 0;
                        }
                    }
                    else if (state->selected)
                    {
                        state->selected = 0;
                    }
                    break;
                }
                case application::key_t::left:
                case application::key_t::right:
                {
                    bool leftward = chord.key == application::key_t::left;
                    if (!shift)
                    {
                        // walk the stops; with none selected, the first key selects an end
                        uint32_t next = index >= count ? (leftward ? count - 1 : 0) : (leftward ? (index > 0 ? index - 1 : 0) : (index + 1 < count ? index + 1 : index));
                        if (count && next < count)
                        {
                            state->selected = state->identities[next];
                        }
                        break;
                    }
                    if (!editable || index >= count || state->drag != _gradient_drag_t::none)
                    {
                        break;
                    }
                    float32_t step = GRADIENT_NUDGE * (fine ? 0.1f : 1.0f) * (leftward ? -1.0f : 1.0f);
                    float32_t wanted = clamp(value->stops[index].position + step, 0.0f, 1.0f);
                    if (wanted != value->stops[index].position)
                    {
                        _gradient_place(value, state, index, wanted);
                        event.changed = true;
                        event.committed = true; // a key is a whole edit, unlike a drag's step
                    }
                    break;
                }
                case application::key_t::delete_key:
                case application::key_t::backspace:
                {
                    if (!editable || index >= count || count <= 2 || state->drag != _gradient_drag_t::none)
                    {
                        break; // never the last two: a run of one stop is a solid color wearing a gradient's name
                    }
                    _gradient_remove(value, state, index);
                    state->selected = 0;
                    event.stop_removed = true;
                    event.stop = index;
                    event.changed = true;
                    event.committed = true;
                    count = _gradient_count(*value);
                    break;
                }
                default:
                {
                    break;
                }
                }
            }
            event.activated = event.activated || track.focus_gained;
            event.deactivated = event.deactivated || track.focus_lost;

            // ---- the declaration -----------------------------------------------------------------
            box_t column = {};
            column.id = named.id;
            column.key = named.key;
            column.width = options.width > 0.0f ? fixed(options.width) : grow();
            column.gap = points(_GRADIENT_GAP);
            column.disabled = options.disabled;
            column.source = source;
            begin_box(builder, column, source);

            // 1. the ramp, the run laid left to right exactly as a style lays it - and the track
            //    flush under it, one strip with no gap, so the roofs reach the ramp - and beside the
            //    strip the remove button, at the end of the run beside the stops it removes, which is
            //    Illustrator's place for it. In the stop row it was the one thing that wrapped: an
            //    editor a little narrower than position, color and an icon put a line under the row
            //    for one icon. The row and the strip are anonymous, so the ramp, the track, its marks
            //    and the button keep the column's id path. The button is centred on the **ramp**, not
            //    on the ramp and the track, since the run is what it acts on; whichever of the two is
            //    the taller is pushed down by half the difference, so neither ever stands above the
            //    row's top edge.
            count = _gradient_count(*value);
            uint32_t selected_index = _gradient_index(*state, count, state->selected);
            bool has_selection = selected_index < count;
            float32_t above_ramp = maximum(0.0f, (remove_size - GRADIENT_RAMP_HEIGHT) * 0.5f);
            float32_t above_remove = maximum(0.0f, (GRADIENT_RAMP_HEIGHT - remove_size) * 0.5f);
            begin_box(builder, {.width = grow(), .direction = direction_t::row, .gap = points(_GRADIENT_GAP), .align_y = alignment_t::start}, source);
            begin_box(builder, {.width = grow(), .padding = {.top = points(above_ramp)}}, source);
            element_t ramp = box(builder, {.id = "ramp", .width = grow(), .height = fixed(GRADIENT_RAMP_HEIGHT)}, source);

            // 2. the track: one item holding the keyboard, with a mark per stop and a diamond per
            //    offered midpoint as absolute children - which draw nothing themselves, every mark
            //    going into the track's own buffer in one pass
            chord_t chords[GRADIENT_CHORDS];
            uint32_t chord_count = _gradient_chords(chords, editable, state->drag != _gradient_drag_t::none || state->selected != 0);
            item_options_t track_gesture = {};
            track_gesture.focusable = interactive;
            track_gesture.tab_stop = _control_tab_stop(builder, options.disabled);
            track_gesture.no_activation_keys = true;
            track_gesture.label = named.name;
            track_gesture.cursor = editable ? application::cursor_t::pointer : application::cursor_t::arrow;
            if (interactive)
            {
                track_gesture.buttons = POINTER_BUTTON_LEFT;
                track_gesture.drag = true;
                track_gesture.focus_keys = chords; // every frame: the frame the keyboard arrives in is routed by this one's
                track_gesture.focus_key_count = chord_count;
            }
            item_t declared_track = begin_item(builder, {.id = "track", .width = grow(), .height = fixed(GRADIENT_TRACK_HEIGHT)}, track_gesture, source);
            item_t marks[GRADIENT_MAXIMUM_STOPS] = {};
            item_t diamonds[GRADIENT_MAXIMUM_STOPS] = {};
            // The diamonds are declared **before** the marks: where a diamond and a house overlap -
            // two stops closer than a house is wide - the later item is the topmost and the press
            // goes to the stop, which is what a press there means; dragging it clear uncovers the
            // diamond. They are drawn under the houses for the same reason.
            for (uint32_t index = 0; !options.no_midpoints && index + 1 < count; index++)
            {
                if (!_gradient_diamond_offered(*value, selected_index, index))
                {
                    continue;
                }
                rectangle_t diamond_box = _gradient_diamond_box(run_scale, _gradient_midpoint_place(*value, index));
                item_options_t diamond_gesture = {};
                diamond_gesture.no_blur = true;
                diamond_gesture.no_focus_ring = true;
                diamond_gesture.label = "midpoint";
                if (interactive)
                {
                    diamond_gesture.buttons = POINTER_BUTTON_LEFT;
                    diamond_gesture.drag = true;
                    diamond_gesture.cursor = editable ? application::cursor_t::resize_ew : application::cursor_t::arrow;
                }
                diamonds[index] = item(builder, {.id = "midpoint", .key = state->identities[index], .width = fixed(diamond_box.width), .height = fixed(diamond_box.height), .position = position_t::absolute, .offset = {diamond_box.x, diamond_box.y}},
                                       diamond_gesture, source);
            }
            for (uint32_t index = 0; index < count; index++)
            {
                rectangle_t mark_box = _gradient_stop_box(run_scale, value->stops[index].position);
                item_options_t mark_gesture = {};
                mark_gesture.no_blur = true; // a press on a mark is a press on the editor, which the track holds the keyboard for
                mark_gesture.no_focus_ring = true;
                mark_gesture.label = "stop";
                if (interactive)
                {
                    mark_gesture.buttons = POINTER_BUTTON_LEFT | POINTER_BUTTON_RIGHT;
                    mark_gesture.drag = true;
                    mark_gesture.cursor = editable ? application::cursor_t::resize_ew : application::cursor_t::pointer;
                }
                marks[index] = item(builder, {.id = "stop", .key = state->identities[index], .width = fixed(mark_box.width), .height = fixed(mark_box.height), .position = position_t::absolute, .offset = {mark_box.x, mark_box.y}},
                                    mark_gesture, source);
            }
            end_box(builder); // the track
            end_box(builder); // the strip
            // The remove button: its press is answered after the drawing below, which reads the
            // marks just declared for the run as it was, one mark per stop. Declared here, after
            // the track, so the keyboard goes track, remove, position, color - the order they are
            // seen in.
            begin_box(builder, {.padding = {.top = points(above_remove)}, .control_size = control_size_t::small}, source); // anonymous: the button's id is the column's
            bool remove = icon_button(builder, builtin_icons(), _builtin_icon("trash"), "##remove",
                                      {.kind = button_kind_t::ghost, .disabled = !editable || !has_selection || count <= 2, .tooltip = "Remove the stop"}, source) &&
                          has_selection;
            end_box(builder);
            end_box(builder); // the row
            // A press on a mark is a press on the editor: the marks are `no_blur` and take no focus
            // themselves, which leaves nothing to give the keyboard to the track but this - and
            // `pointer`, because a press never shows the focus ring. At the press and not at the end of
            // the gesture, as a part that only hands the keyboard on does: a drag of a mark
            // needs it while it is held, Escape putting the run back mid-drag.
            if (press_on_child && !track.focused)
            {
                focus(builder, track_id, focus_reason_t::pointer);
            }

            // the drawing: the ramp's run, then the marks and the diamonds into the track's buffer
            float32_t alpha = options.disabled ? _disabled_alpha() : 1.0f;
            {
                render_buffer_t buffer = element_render(builder, ramp);
                rectangle_t area = {run_scale.inset, 0.0f, run_scale.span, GRADIENT_RAMP_HEIGHT};
                _gradient_draw_run(builder, buffer, area, value, {gradient_kind_t::linear, {0.0f, 0.5f}, {1.0f, 0.5f}}, corners(2.0f), tokens.border, tokens.ground, alpha);
            }
            {
                render_buffer_t buffer = element_render(builder, declared_track.element);
                // a hairline the marks stand on, so the track reads as a place a press lands
                vector2_t rule[2] = {{run_scale.inset, GRADIENT_TRACK_HEIGHT - 0.5f}, {run_scale.inset + run_scale.span, GRADIENT_TRACK_HEIGHT - 0.5f}};
                add_stroke(buffer, rule, 2, {.width = pixels(1), .paint = solid(_fade(tokens.border, alpha))});
                for (uint32_t index = 0; index < count; index++)
                {
                    if (!_gradient_diamond_offered(*value, selected_index, index) || options.no_midpoints)
                    {
                        continue;
                    }
                    const item_t &diamond = diamonds[index];
                    bool held = state->drag == _gradient_drag_t::midpoint && state->drag_identity == state->identities[index];
                    bool lit = interactive && (held || diamond.state == control_state_t::hovered || diamond.state == control_state_t::active);
                    _gradient_draw_diamond(buffer, _gradient_diamond_box(run_scale, _gradient_midpoint_place(*value, index)), tokens, lit, held, alpha, theme_tokens.text);
                }
                for (uint32_t index = 0; index < count; index++)
                {
                    uint32_t identity = state->identities[index];
                    const item_t &mark = marks[index];
                    bool held = state->drag == _gradient_drag_t::stop && state->drag_identity == identity;
                    bool lit = interactive && (held || mark.state == control_state_t::hovered || mark.state == control_state_t::active);
                    rectangle_t mark_box = _gradient_stop_box(run_scale, value->stops[index].position);
                    _gradient_draw_stop(builder, buffer, mark_box, value->stops[index].color, tokens, identity == state->selected, _gradient_stop_out(*state, count, identity), lit,
                                        held, alpha, theme_tokens.text);
                }
            }

            if (remove)
            {
                _gradient_remove(value, state, selected_index);
                state->selected = 0;
                event.stop_removed = true;
                event.stop = selected_index;
                event.changed = true;
                event.committed = true;
                count = _gradient_count(*value);
            }

            // 3. the selected stop: its position and its color; nothing selected, the row is there
            //    and disabled, so the editor does not change height under a click
            selected_index = _gradient_index(*state, count, state->selected);
            has_selection = selected_index < count;
            // A row that **wraps** rather than clipping: an editor narrower than the position and
            // the color's floor side by side - about 218 points - drops the color field to a line
            // of its own instead of cutting its hex short, which is what a color field that cannot
            // show its value is.
            begin_box(builder, {.id = "stop_row", .width = grow(), .direction = direction_t::row, .gap = points(_GRADIENT_GAP), .align_y = alignment_t::center, .wrap = true, .disabled = !has_selection},
                      source);
            float64_t percent = has_selection ? (float64_t)value->stops[selected_index].position * 100.0 : 0.0;
            number_field_options_t position_options = {};
            position_options.minimum = 0.0;
            position_options.maximum = 100.0;
            position_options.step = 0.1;
            position_options.decimals = 1;
            position_options.unit = "%";
            position_options.width = 80.0f; // "100.0 %" and no more: the color beside it needs the room for its hex
            position_options.read_only = options.read_only;
            position_options.mixed = !has_selection; // an em dash: no stop, so no position - where a 0 would read as one
            field_event_t position_event = number_field(builder, "##position", &percent, position_options, source);
            if (position_event.changed && has_selection && editable && state->drag == _gradient_drag_t::none)
            {
                float32_t wanted = clamp((float32_t)(percent / 100.0), 0.0f, 1.0f);
                if (wanted != value->stops[selected_index].position)
                {
                    selected_index = _gradient_place(value, state, selected_index, wanted);
                    event.changed = true;
                }
            }
            _gradient_merge(&event, position_event);
            color_t color = has_selection ? value->stops[selected_index].color : color_t{0.0f, 0.0f, 0.0f, 1.0f};
            color_field_options_t color_options = {};
            color_options.alpha = options.alpha;
            color_options.read_only = options.read_only;
            color_options.model = color_model_t::hex;
            color_options.mixed = !has_selection; // no stop, so no color: an em dash and an empty plate, where #000000 would read as one
            color_options.swatches = options.swatches;
            color_options.swatch_count = options.swatch_count;
            begin_box(builder, {.width = grow(1.0f, 132.0f)}, source); // anonymous, so the field's id path is the row's; a swatch and "#rrggbbaa" is the floor the row wraps at
            field_event_t color_event = color_field(builder, "##color", &color, color_options, source);
            end_box(builder);
            if (color_event.changed && has_selection && editable && color != value->stops[selected_index].color)
            {
                value->stops[selected_index].color = color;
                event.changed = true;
            }
            _gradient_merge(&event, color_event);
            end_box(builder);

            // 4. the settings: the space, the spread, and - given a geometry - its kind, the two
            //    points it is laid by and the run laid that way
            if (!options.no_settings)
            {
                begin_box(builder, {.id = "settings", .width = grow(), .direction = direction_t::row, .gap = points(_GRADIENT_GAP), .align_y = alignment_t::center, .disabled = !editable}, source);
                uint32_t space = minimum((uint32_t)value->space, 2u);
                if (dropdown(builder, "##space", _SPACE_NAMES, PYCO_COUNT_OF(_SPACE_NAMES), &space, 88.0f, source) && space != (uint32_t)value->space)
                {
                    value->space = (color_space_t)space;
                    event.changed = true;
                    event.committed = true;
                }
                uint32_t spread = minimum((uint32_t)value->spread, 2u);
                if (dropdown(builder, "##spread", _SPREAD_NAMES, PYCO_COUNT_OF(_SPREAD_NAMES), &spread, 88.0f, source) && spread != (uint32_t)value->spread)
                {
                    value->spread = (gradient_spread_t)spread;
                    event.changed = true;
                    event.committed = true;
                }
                if (options.geometry)
                {
                    uint32_t kind = minimum((uint32_t)options.geometry->kind, 2u);
                    if (dropdown(builder, "##kind", _KIND_NAMES, PYCO_COUNT_OF(_KIND_NAMES), &kind, 88.0f, source) && kind != (uint32_t)options.geometry->kind)
                    {
                        // **A new kind writes its own default points.** An axis, a centre with a
                        // radius and a centre with a direction are three different things, and
                        // numbers kept across the change are a placement nobody chose.
                        *options.geometry = gradient_default_geometry((gradient_kind_t)kind);
                        event.changed = true;
                        event.committed = true;
                    }
                }
                end_box(builder);
                if (options.geometry)
                {
                    begin_box(builder, {.id = "geometry", .width = grow(), .direction = direction_t::row, .gap = points(8.0f), .align_y = alignment_t::center}, source);
                    begin_box(builder, {.id = "points", .width = grow(), .gap = points(_GRADIENT_GAP)}, source);
                    // The points the run is **laid by**: a zero geometry resolved, so the fields
                    // never show a placement the renderer does not draw - and written back only when
                    // one is edited, when the placement becomes the numbers in front of the person.
                    gradient_geometry_t laid = *options.geometry;
                    bool placed = laid.start.x != 0.0f || laid.start.y != 0.0f || laid.end.x != 0.0f || laid.end.y != 0.0f;
                    if (!placed)
                    {
                        laid = gradient_default_geometry(laid.kind);
                    }
                    static const char *const START_NAMES[] = {"X", "Y"};
                    vector_field_options_t point_options = {};
                    point_options.step = 0.01;
                    point_options.decimals = 2;
                    point_options.names = START_NAMES;
                    point_options.read_only = !editable;
                    field_event_t start_event = vector_field(builder, "##start", &laid.start, point_options, source);
                    field_event_t end_event = vector_field(builder, "##end", &laid.end, point_options, source);
                    if ((start_event.changed || end_event.changed) && editable)
                    {
                        options.geometry->start = laid.start;
                        options.geometry->end = laid.end;
                        event.changed = true;
                    }
                    _gradient_merge(&event, start_event);
                    _gradient_merge(&event, end_event);
                    end_box(builder);
                    element_t preview = box(builder, {.id = "preview", .width = fixed(GRADIENT_SWATCH_SIZE), .height = fixed(GRADIENT_SWATCH_SIZE)}, source);
                    _gradient_draw_run(builder, element_render(builder, preview), {0.0f, 0.0f, GRADIENT_SWATCH_SIZE, GRADIENT_SWATCH_SIZE}, value, *options.geometry,
                                       corners(theme_tokens.corner_radius), tokens.border, tokens.ground, alpha);
                    end_box(builder);
                }
            }

            // 5. the picker a double click opened, over the stop it was opened for - closed the
            //    moment that stop is gone, since it would otherwise be editing a color nobody has
            count = _gradient_count(*value);
            uint32_t picker_index = _gradient_index(*state, count, state->picker_identity);
            if (picker_index >= count && is_open(builder, picker_layer))
            {
                close(builder, picker_layer);
            }
            if (begin_floating(builder, picker_layer, _popup_box(builder, popup_kind_t::panel, 0.0f), {}, source))
            {
                if (picker_index < count)
                {
                    color_t picked = value->stops[picker_index].color;
                    color_picker_options_t picker = {};
                    picker.alpha = options.alpha;
                    picker.read_only = !editable;
                    picker.model = options.model;
                    picker.previous = &state->picker_before;
                    picker.swatches = options.swatches;
                    picker.swatch_count = options.swatch_count;
                    if (color_picker(builder, "##stop_picker", &picked, picker, source) && editable && picked != value->stops[picker_index].color)
                    {
                        value->stops[picker_index].color = picked;
                        event.changed = true;
                    }
                }
                end_floating(builder);
            }
            end_box(builder);

            // what moved the selection, said once whatever moved it
            if (state->selected != selected_before)
            {
                event.selection_changed = true;
                if (!event.stop_added && !event.stop_removed && !event.context_menu)
                {
                    uint32_t now = _gradient_index(*state, _gradient_count(*value), state->selected);
                    event.stop = now < _gradient_count(*value) ? now : GRADIENT_MAXIMUM_STOPS;
                }
            }
            state->known = *value;
            if (!editable)
            {
                event.changed = false; // a read-only or disabled editor reports no edit it did not make
                event.committed = false;
                event.cancelled = false;
            }
            return event;
        }

        uint32_t gradient_editor_selected(builder_t builder, const char *label, uint64_t key)
        {
            uint64_t control = id(builder, label, key);
            // A reader never creates the entry: an editor that has not been declared yet answers
            // with nothing, which is the honest answer about a control nobody has drawn.
            const _gradient_state_t *state = (const _gradient_state_t *)pyco::ui::state(builder, control, _gradient_state_kind(context(builder)));
            if (!state || !state->selected)
            {
                return GRADIENT_MAXIMUM_STOPS;
            }
            uint32_t count = _gradient_count(state->known);
            uint32_t index = _gradient_index(*state, count, state->selected);
            return index < count ? index : GRADIENT_MAXIMUM_STOPS;
        }

        // ---- the field ---------------------------------------------------------------------------
        // The color field's shape, as curve_field's is: the leading slot is the door and there is
        // no chevron. The slot draws the run laid the way the editor in the layer lays it - by the
        // editor's geometry when it has one, left to right when it has not - so the field and its
        // layer show one picture.

        struct _gradient_thumbnail_t
        {
            builder_t builder; // the frame the field is declared in, which the swatch is drawn in
            const gradient_t *run;
            const gradient_geometry_t *geometry;
            color_t border;
            color_t ground; // the field's surface, which a disabled swatch is washed toward
        };

        static void _gradient_thumbnail(render_buffer_t buffer, float32_t size, float32_t alpha, void *user_data)
        {
            const _gradient_thumbnail_t *thumbnail = (const _gradient_thumbnail_t *)user_data;
            if (!thumbnail || !thumbnail->run)
            {
                return;
            }
            gradient_geometry_t laid = thumbnail->geometry ? *thumbnail->geometry : gradient_geometry_t{gradient_kind_t::linear, {0.0f, 0.5f}, {1.0f, 0.5f}};
            _gradient_draw_run(thumbnail->builder, buffer, {0.0f, 0.0f, size, size}, thumbnail->run, laid, corners(size * 0.15f), thumbnail->border, thumbnail->ground, alpha);
        }

        field_event_t gradient_field(builder_t builder, const char *label, gradient_t *value, const gradient_field_options_t &options, source_t source)
        {
            field_event_t event = {};
            if (!value)
            {
                set_error("ui::gradient_field: a value is required");
                return event;
            }
            // The option, where set, wins - `box_t::source`'s rule: a component passes its caller's
            // place through it, and the call's own is what stands where it passed none. It stood the
            // other way round here, where the option was read by nothing: a call's own place is
            // always there in a debug build.
            source = options.source.file ? options.source : source;
            const theme_t &tokens = theme(builder);
            _gradient_thumbnail_t thumbnail = {builder, value, options.editor.geometry, tokens.border, tokens.surface};

            _field_decorations_t decorations = {};
            decorations.leading_draw = _gradient_thumbnail;
            decorations.leading_user_data = &thumbnail;
            decorations.leading_opens = !options.no_popup;
            decorations.leading_label = "gradient";
            decorations.invalid = options.invalid;
            decorations.read_only = options.read_only;
            decorations.disabled = options.disabled;
            decorations.gesture = _field_gesture_t::acts;

            _label_t named = _label(builder, label, options.id, options.key);
            uint64_t control = id(builder, named.id, named.key);
            uint64_t layer = child_id(control, "editor");
            bool open_now = is_open(builder, layer);

            _field_t field = _field_begin(builder, named, options.width, 0.0f, decorations, source);
            uint32_t count = _gradient_count(*value);
            // format(), not snprintf: the frame's own arena
            const char *words = format(builder, "%u stop%s  %s", count, count == 1 ? "" : "s", _SPACE_NAMES[minimum((uint32_t)value->space, 2u)]);
            text(builder, words, {.style = {.text = solid(options.disabled ? tokens.text_disabled : tokens.text_muted)}, .id = "value", .source = source}, source);
            _field_result_t trailing = _field_end(builder, field, decorations, source);
            PYCO_UNUSED(trailing);

            if (options.no_popup)
            {
                _authoring_layer_report(builder, control, layer, false, false, &event);
                return event;
            }
            // Read-only opens it too, read-only with it: looking at the stops of a run one may not
            // edit is exactly what a field one may not edit is still for.
            bool opened = field.leading_disclosed && !open_now;
            bool closed = field.leading_disclosed && open_now;
            if (opened)
            {
                open(builder, layer, {.kind = layer_kind_t::popup, .anchor_id = control, .placement = {.gap = POPUP_GAP}});
            }
            else if (closed)
            {
                close(builder, layer);
            }
            if (begin_floating(builder, layer, _popup_box(builder, popup_kind_t::panel, 0.0f), {}, source))
            {
                // The editor in the layer is the same control at the popup's width. It holds the
                // keyboard while it is being used and a press in a popup never blurs by itself, so
                // the layer needs no close-on-blur rule of its own - and Escape reaches the core,
                // which closes it, only once the editor has had its chance: it takes Escape only
                // while it has a drag to put back or a stop to deselect.
                gradient_editor_options_t editor = options.editor;
                editor.width = GRADIENT_POPUP_WIDTH;
                editor.read_only = editor.read_only || options.read_only;
                editor.disabled = editor.disabled || options.disabled;
                gradient_event_t edited = gradient_editor(builder, "##editor", value, editor, source);
                event.changed = edited.changed;
                event.committed = edited.committed;
                event.cancelled = edited.cancelled;
                end_floating(builder);
            }
            _authoring_layer_report(builder, control, layer, opened, closed, &event);
            return event;
        }
    } // namespace ui
} // namespace pyco
