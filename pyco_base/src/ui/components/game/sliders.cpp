// pyco_base/src/ui/components/game/sliders.cpp - a value on a track, three ways.
//
// **The handle is placed by the solver and not by arithmetic over a measured rectangle.** The
// track is a row of [fill grow(fraction)] [handle] [rest grow(1 - fraction)], so the handle's
// travel is the track's width less its own - which is the right geometry - and it lands exactly
// where the value says in the frame the value changes, rather than a frame later from last
// frame's solve. The only thing last frame's rectangle is used for is the other direction: a
// pointer position turned back into a value, which nothing can answer without knowing how wide
// the track was drawn.
//
// **A slider is a pad control.** Left and right step it with the core's own key repeat, Home and
// End take the ends, and that is the whole of it: south is Enter and a slider opts out of the
// activation keys (`no_activation_keys`), so a pad's south still reaches the dialog's accept
// button past a focused slider. Up and down are deliberately *not* taken - a menu has to be
// walked past a slider, and an item that consumes a direction stops spatial navigation dead.
//
// The progress bar's **ghost** is one `ui::animate`: a second fill behind the first, eased toward
// the value, so a rise is hidden behind the fill and a fall is legible as a fall. The health
// bar's **pulse is stateless** - `sinf` of the frame's time, as examples/motion's HUD page does -
// which costs no entry and is exactly reproducible at a pinned clock.

#include "internal.h"
#include <math.h>

namespace pyco
{
    namespace ui
    {
        namespace game
        {
            constexpr uint32_t SLIDER_CHORD_COUNT = 4;
            static const chord_t SLIDER_CHORDS[SLIDER_CHORD_COUNT] = {
                {application::key_t::left, 0},
                {application::key_t::right, 0},
                {application::key_t::home, 0},
                {application::key_t::end, 0},
            };

            struct _slider_state_t
            {
                float32_t grab; // points between the pointer and the handle's middle at the press
            };

            static state_kind_t _slider_kind(builder_t builder)
            {
                return register_state(context(builder), "ui.game.slider", sizeof(_slider_state_t), alignof(_slider_state_t), state_lifetime_t::while_declared);
            }

            static float32_t _settle(float32_t value, float32_t low, float32_t high, bool whole)
            {
                float32_t settled = clamp(value, minimum(low, high), maximum(low, high));
                return whole ? floorf(settled + 0.5f) : settled;
            }

            static float32_t _fraction(float32_t value, float32_t low, float32_t high)
            {
                float32_t span = high - low;
                return fabsf(span) <= 0.0f ? 0.0f : clamp((value - low) / span, 0.0f, 1.0f);
            }

            event_t slider(builder_t builder, const char *label, float32_t *value, float32_t low, float32_t high,
                           const slider_options_t &options, source_t source)
            {
                event_t event = {};
                if (!value)
                {
                    set_error("ui: game::slider: a value is required");
                    return event;
                }
                const theme_t &tokens = theme(builder);
                _metrics_t metrics = _metrics(builder);
                // with an id, the label is text, shown whole
                const char *visible = _label(builder, label, options.id).visible;
                float32_t height = _game_height(builder);
                float32_t handle_size = options.handle_size > 0.0f ? options.handle_size : height;
                float32_t thickness = options.track_thickness > 0.0f ? options.track_thickness : height * GAME_TRACK_FACTOR;
                float32_t step = options.step > 0.0f ? options.step : maximum(fabsf(high - low) * 0.01f, options.whole ? 1.0f : 0.0f);
                *value = _settle(*value, low, high, options.whole);

                box_t run = {};
                run.id = options.id ? options.id : label;
                run.width = _extent_unset(options.width) ? grow() : options.width;
                run.height = fixed(maximum(height, handle_size));
                run.direction = direction_t::row;
                run.gap = points(metrics.spacing_x);
                run.align_y = alignment_t::center;
                run.disabled = options.disabled;
                run.source = source;
                begin_box(builder, run, source);
                if (*visible)
                {
                    _content_label(builder, visible, source);
                }

                box_t track = {};
                track.id = "track";
                track.width = grow();
                track.height = grow();
                track.direction = direction_t::row;
                track.align_y = alignment_t::center;
                track.disabled = options.disabled;
                track.source = source;
                item_t resolved = interaction(builder, track);
                control_state_t state_kind = _game_state(builder, track, resolved);

                item_options_t gesture = {};
                gesture.tab_stop = _control_tab_stop(builder, options.disabled);
                gesture.no_focus_ring = true;
                gesture.no_activation_keys = true; // south is the dialog's, not the slider's
                gesture.cursor = application::cursor_t::pointer;
                gesture.role = role_t::slider;
                gesture.label = visible;
                if (!options.disabled)
                {
                    gesture.focus_keys = SLIDER_CHORDS; // every frame: the frame the keyboard arrives in is routed by this one's
                    gesture.focus_key_count = SLIDER_CHORD_COUNT;
                }
                item_t item = begin_item(builder, track, gesture, source);

                float32_t travel = maximum(item.rectangle.width / item.scale - handle_size, 0.0f); // last frame's pixels, by the scale they were solved at
                if (!options.disabled && (item.pressed || item.held) && travel > 0.0f)
                {
                    state_kind_t kind = _slider_kind(builder);
                    _slider_state_t *slider_state = (_slider_state_t *)write_state(builder, item.id, kind);
                    if (slider_state)
                    {
                        float32_t pointer = item.pointer.x / item.scale;
                        float32_t middle = _fraction(*value, low, high) * travel + handle_size * 0.5f;
                        if (item.pressed)
                        {
                            // A press on the handle picks it up where it was grabbed; a press on
                            // the track puts the handle under the pointer and drags from there.
                            slider_state->grab = fabsf(pointer - middle) <= handle_size * 0.5f ? middle - pointer : 0.0f;
                        }
                        float32_t asked = low + (high - low) * clamp((pointer + slider_state->grab - handle_size * 0.5f) / travel, 0.0f, 1.0f);
                        asked = _settle(asked, low, high, options.whole);
                        if (asked != *value)
                        {
                            *value = asked;
                            event.changed = true;
                        }
                    }
                }
                for (uint32_t index = 0; index < item.key_count; index++)
                {
                    float32_t moved = *value;
                    switch (item.keys[index].key)
                    {
                    case application::key_t::left:
                        moved -= step;
                        break;
                    case application::key_t::right:
                        moved += step;
                        break;
                    case application::key_t::home:
                        moved = low;
                        break;
                    case application::key_t::end:
                        moved = high;
                        break;
                    default:
                        break;
                    }
                    moved = _settle(moved, low, high, options.whole);
                    if (moved != *value)
                    {
                        *value = moved;
                        event.changed = true;
                    }
                }

                float32_t fraction = _fraction(*value, low, high);
                style_t track_style = _game_style(builder, options.track_style ? options.track_style : GAME_SLIDER_TRACK, _flat_inset(tokens, metrics));
                style_t fill_style = _game_style(builder, options.fill_style ? options.fill_style : GAME_SLIDER_FILL, _flat_fill(tokens, metrics));
                style_t flat_handle[CONTROL_STATE_COUNT];
                _flat_handle(tokens, metrics, flat_handle);
                _game_face_t handle = _game_face(builder, item.id, options.handle_style ? options.handle_style : GAME_SLIDER_HANDLE, state_kind, flat_handle);

                // The bar itself is absolute and centred, so that the row below it places the
                // handle without the bar's own thickness taking part in the arithmetic.
                float32_t bar_y = (maximum(height, handle_size) - thickness) * 0.5f;
                box(builder, {.id = "bar", .width = percent(1.0f), .height = fixed(thickness), .position = position_t::absolute, .offset = {0.0f, bar_y}, .style = track_style}, source);
                // **An empty share is `fixed(0)` and not `grow(0)`.** The solver reads a grow
                // weight of 0 as 1 (`extent.value > 0 ? extent.value : 1`, layout.cpp), which is
                // the right convention for a bare `grow()` and the wrong answer here: at either
                // end of the track the two shares would be 0 and 1, read as 1 and 1, and the
                // handle would sit in the middle at both ends. A value read back says nothing
                // about that, which is why the case measures where the handle *is*.
                box(builder, {.id = "fill", .width = fraction > 0.0f ? grow(fraction) : fixed(0.0f), .height = fixed(thickness), .style = fill_style}, source);
                box(builder, {.id = "handle", .width = fixed(handle_size), .height = fixed(handle_size), .style = handle.style}, source);
                box(builder, {.id = "rest", .width = fraction < 1.0f ? grow(1.0f - fraction) : fixed(0.0f), .height = fixed(thickness)}, source);
                end_box(builder); // the track item
                end_box(builder); // the run
                game::tooltip(builder, options.tooltip, {}, source);

                event.pressed = item.pressed;
                event.released = item.released;
                event.focus_gained = item.focus_gained;
                event.focus_lost = item.focus_lost;
                return event;
            }

            // The shared drawing behind `progress` and `bar`: a track, a ghost that eases down
            // after a drop, and a fill. Both fills are absolute over the track, so the ghost is
            // *behind* the fill rather than beside it, which is the whole of what a ghost is.
            static void _bar(builder_t builder, float32_t fraction, const char *id, const char *track_name, const char *fill_name, const char *ghost_name,
                             extent_t width, float32_t thickness, bool ghosted, length_t ghost_duration, float32_t pulse_alpha, source_t source)
            {
                const theme_t &tokens = theme(builder);
                _metrics_t metrics = _metrics(builder);
                fraction = clamp(fraction, 0.0f, 1.0f);
                box_t track = {};
                track.id = id;
                track.width = _extent_unset(width) ? grow() : width;
                track.height = fixed(thickness > 0.0f ? thickness : _game_height(builder) * GAME_TRACK_FACTOR);
                track.overflow = overflow_t::clip; // a sliced track is the shape the fill is cut to
                track.style = _game_style(builder, track_name, _flat_inset(tokens, metrics));
                track.source = source;
                element_t element = begin_box(builder, track, source);

                if (ghosted)
                {
                    float32_t ghost = animate(builder, child_id(element_id(builder, element), "ghost"), fraction, ghost_duration.set ? ghost_duration : points(GAME_GHOST_DURATION)).value;
                    if (ghost > fraction)
                    {
                        box(builder, {.id = "ghost", .width = percent(ghost), .height = percent(1.0f), .position = position_t::absolute, .style = _game_style(builder, ghost_name, _flat_ghost(tokens, metrics))}, source);
                    }
                }
                style_t fill = _game_style(builder, fill_name, _flat_fill(tokens, metrics));
                if (pulse_alpha < 1.0f)
                {
                    fill.opacity = points(pulse_alpha);
                }
                box(builder, {.id = "fill", .width = percent(fraction), .height = percent(1.0f), .position = position_t::absolute, .style = fill}, source);
                end_box(builder);
            }

            void progress(builder_t builder, float32_t fraction, const progress_options_t &options, source_t source)
            {
                _bar(builder, fraction, options.id ? options.id : "progress",
                     options.track_style ? options.track_style : GAME_PROGRESS_TRACK,
                     options.fill_style ? options.fill_style : GAME_PROGRESS_FILL,
                     options.ghost_style ? options.ghost_style : GAME_PROGRESS_GHOST,
                     options.width, options.thickness, !options.no_ghost, options.ghost_duration, 1.0f, source);
            }

            void bar(builder_t builder, float32_t fraction, const bar_options_t &options, source_t source)
            {
                float32_t alpha = 1.0f;
                // Under a motion scale of 0 the pulse is drawn at rest and asks for nothing: a
                // person who asked for no motion is not shown one.
                if (options.pulse_below > 0.0f && fraction < options.pulse_below && motion_scale(builder) > 0.0f)
                {
                    // Stateless on purpose: no entry, no id to key it by, and the same picture at
                    // the same clock on any machine - which is what a golden page needs and what
                    // examples/motion's HUD page already proved. **A pulse drawn asks for the next
                    // frame**: it is a picture that moves every frame, which
                    // nothing but its own asking brings, and a bar above its threshold asks for
                    // none.
                    float32_t rate = options.pulse_rate > 0.0f ? options.pulse_rate : GAME_PULSE_RATE;
                    float32_t phase = sinf((float32_t)time(builder) * rate * 2.0f * PI);
                    alpha = 1.0f - GAME_PULSE_DEPTH * (0.5f - 0.5f * phase);
                    request_frame(builder, 0.0f, source);
                }
                _bar(builder, fraction, options.id ? options.id : "bar",
                     options.track_style ? options.track_style : GAME_PROGRESS_TRACK,
                     options.fill_style ? options.fill_style : GAME_PROGRESS_FILL,
                     options.ghost_style ? options.ghost_style : GAME_PROGRESS_GHOST,
                     options.width, options.thickness, !options.no_ghost, options.ghost_duration, alpha, source);
            }
        } // namespace game
    } // namespace ui
} // namespace pyco
