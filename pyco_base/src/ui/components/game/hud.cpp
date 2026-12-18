// pyco_base/src/ui/components/game/hud.cpp - the marks a HUD is made of.
//
// A sprite is **an element with an image fill**, not a blit into somebody's render buffer, which
// is the whole reason it is here: a HUD icon then lays out, animates, clips and scales like
// everything else on the screen, and a health bar beside it needs no arithmetic of its own.
//
// `animated_sprite` is the one place the family keeps a clock. The paint system has no time - a
// paint is a region and a tint - so the frame index has to come from somewhere, and it comes from
// the family's own start stamp under the element's id (`while_declared`, so a torch that goes
// away and comes back starts its run again rather than resuming mid-flicker). The alternative,
// deriving the frame from the absolute clock, is stateless and wrong for anything that does not
// loop: a one-shot would be over before it was ever declared.
//
// `counter` is `ui::animate` and nothing else, which is what makes a score read as a score rather
// than as a label that changed.

#include "internal.h"
#include <math.h>
#include <stdio.h>

namespace pyco
{
    namespace ui
    {
        namespace game
        {
            struct _animation_state_t
            {
                float64_t started;
            };

            static state_kind_t _animation_kind(builder_t builder)
            {
                return register_state(context(builder), "ui.game.sprite", sizeof(_animation_state_t), alignof(_animation_state_t), state_lifetime_t::while_declared);
            }

            void sprite(builder_t builder, const paint_t &paint, vector2_t size, source_t source)
            {
                box_t mark = {};
                mark.id = "sprite";
                mark.width = size.x > 0.0f ? fixed(size.x) : fit();
                mark.height = size.y > 0.0f ? fixed(size.y) : fit();
                mark.style.fill = paint;
                mark.source = source;
                box(builder, mark, source);
            }

            void sprite(builder_t builder, const char *qualified_name, vector2_t size, source_t source)
            {
                // paint_t{} and no error() on a miss, exactly as sprite_paint is: a control asks
                // this every frame, and "the sheet is not registered yet" is the same kind of
                // answer as "the theme has no skin for this name".
                sprite(builder, _game_sprite(builder, qualified_name), size, source);
            }

            void animated_sprite(builder_t builder, const char *name, const sprite_animation_t &animation, vector2_t size, source_t source)
            {
                if (!animation.frames || !animation.count)
                {
                    return;
                }
                uint64_t identity = id(builder, name ? name : "sprite");
                state_kind_t kind = _animation_kind(builder);
                float64_t now = time(builder);
                const _animation_state_t *stored = (const _animation_state_t *)state(builder, identity, kind);
                float64_t started = stored ? stored->started : now;
                if (!stored)
                {
                    _animation_state_t *write = (_animation_state_t *)write_state(builder, identity, kind);
                    if (write)
                    {
                        write->started = now;
                    }
                }
                // A rate that is not a finite number above 0 is the default's, and one past GAME_SPRITE_RATE_MAXIMUM is
                // held there: an infinity's period is 0, and the walks below never ended.
                float32_t rate = animation.rate > 0.0f && isfinite(animation.rate) ? minimum(animation.rate, GAME_SPRITE_RATE_MAXIMUM) : GAME_SPRITE_RATE;
                // **Step k begins at a time, judged and asked as one**: `started`
                // plus k periods, one expression in float64. The step a frame's time is in is found by
                // comparing it with those boundaries - the division a guess, the comparisons its
                // correction - and the next boundary is asked for verbatim, so the frame at a step's
                // time is the first that draws it. A run that does not loop asks nothing at its last.
                float64_t period = 1.0 / (float64_t)rate;
                int64_t step = 0;
                if (now >= started)
                {
                    // The guess an integer through the door: the clock is finite (`set_time` refuses one that is not)
                    // and the rate held, so this is the cast's own range, never a bound that is reached.
                    float_to_integer((now - started) * (float64_t)rate, 0, (int64_t)1 << 53, &step);
                    while (step > 0 && started + (float64_t)step * period > now)
                    {
                        step--;
                    }
                    while (started + (float64_t)(step + 1) * period <= now)
                    {
                        step++;
                    }
                }
                uint32_t frame = animation.loop ? (uint32_t)(step % (int64_t)animation.count) : (uint32_t)minimum(step, (int64_t)animation.count - 1);
                if (motion_scale(builder) <= 0.0f)
                {
                    // **The picture is motion**: with none asked for, the run is the code
                    // with no motion in it - a loop at its first frame, a run that plays once settled
                    // at its last, as `animate` answers its target - and nothing is asked.
                    frame = animation.loop ? 0 : animation.count - 1;
                }
                else if (animation.loop || step + 1 < (int64_t)animation.count)
                {
                    request_frame_at(builder, started + (float64_t)(step + 1) * period, source);
                }

                box_t mark = {};
                mark.id = name ? name : "sprite";
                mark.width = size.x > 0.0f ? fixed(size.x) : fit();
                mark.height = size.y > 0.0f ? fixed(size.y) : fit();
                mark.style.fill = _game_sprite(builder, animation.frames[frame]);
                mark.source = source;
                box(builder, mark, source);
            }

            void counter(builder_t builder, int64_t value, const counter_options_t &options, source_t source)
            {
                const char *name = options.id ? options.id : "counter";
                int64_t shown = value;
                if (!options.immediate)
                {
                    float32_t reached = animate(builder, id(builder, name), (float32_t)value,
                                                options.duration.set ? options.duration : points(GAME_COUNTER_DURATION))
                                            .value;
                    shown = (int64_t)floor((float64_t)reached + 0.5);
                }
                char printed[48];
                snprintf(printed, sizeof(printed), "%s%lld%s", options.prefix ? options.prefix : "", (long long)shown, options.suffix ? options.suffix : "");
                game::label(builder, printed, {.style = options.style, .id = name}, source);
            }
        } // namespace game
    } // namespace ui
} // namespace pyco
