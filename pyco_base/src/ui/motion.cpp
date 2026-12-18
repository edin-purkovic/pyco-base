// motion.cpp - the ui core's motion primitives: the easing curves, the two
// integrators (eased-to-target and damped spring) over one store-backed scalar, the frame's
// clamped delta, and the question every entrance animation begins with.
//
// There is no animation system here and there is not meant to be one. A caller asks for a number
// at the top of a frame and declares itself with it, the same way it declares itself with a
// color; the entry behind that number is dropped as soon as nothing asks about it, so nothing is
// registered, nothing is started and nothing can be leaked. What the *core* animates with these -
// a control's state ramp, a layer's entrance and exit, a scroll, a text reveal, an element the
// solve moved - is built on these.

#include "internal.h"
#include <math.h> // powf, sinf, cosf, expf, fabsf

namespace pyco
{
    namespace ui
    {
        // ---- the curves -------------------------------------------------------------------

        float32_t easing_evaluate(const easing_t &easing, float32_t amount)
        {
            float32_t t = clamp(amount, 0.0f, 1.0f);
            switch (easing.kind)
            {
            case easing_kind_t::automatic: // resolved by _easing before it ever reaches here
            case easing_kind_t::linear:
            {
                return t;
            }
            case easing_kind_t::in_quad:
            {
                return t * t;
            }
            case easing_kind_t::out_quad:
            {
                return 1.0f - (1.0f - t) * (1.0f - t);
            }
            case easing_kind_t::in_out_quad:
            {
                return t < 0.5f ? 2.0f * t * t : 1.0f - 2.0f * (1.0f - t) * (1.0f - t);
            }
            case easing_kind_t::in_cubic:
            {
                return t * t * t;
            }
            case easing_kind_t::out_cubic:
            {
                float32_t inverse = 1.0f - t;
                return 1.0f - inverse * inverse * inverse;
            }
            case easing_kind_t::in_out_cubic:
            {
                if (t < 0.5f)
                {
                    return 4.0f * t * t * t;
                }
                float32_t inverse = 1.0f - t;
                return 1.0f - 4.0f * inverse * inverse * inverse;
            }
            case easing_kind_t::in_back:
            {
                constexpr float32_t overshoot = 1.70158f;
                return t * t * ((overshoot + 1.0f) * t - overshoot);
            }
            case easing_kind_t::out_back:
            {
                constexpr float32_t overshoot = 1.70158f;
                float32_t inverse = t - 1.0f;
                return 1.0f + inverse * inverse * ((overshoot + 1.0f) * inverse + overshoot);
            }
            case easing_kind_t::in_out_back:
            {
                constexpr float32_t overshoot = 1.70158f * 1.525f;
                if (t < 0.5f)
                {
                    float32_t scaled = 2.0f * t;
                    return 0.5f * (scaled * scaled * ((overshoot + 1.0f) * scaled - overshoot));
                }
                float32_t scaled = 2.0f * t - 2.0f;
                return 0.5f * (scaled * scaled * ((overshoot + 1.0f) * scaled + overshoot) + 2.0f);
            }
            case easing_kind_t::out_elastic:
            {
                if (t <= 0.0f || t >= 1.0f)
                {
                    return t;
                }
                constexpr float32_t period = 0.3f;
                return powf(2.0f, -10.0f * t) * sinf((t - period * 0.25f) * (2.0f * PI) / period) + 1.0f;
            }
            case easing_kind_t::out_bounce:
            {
                constexpr float32_t factor = 7.5625f;
                constexpr float32_t divisor = 2.75f;
                if (t < 1.0f / divisor)
                {
                    return factor * t * t;
                }
                if (t < 2.0f / divisor)
                {
                    float32_t shifted = t - 1.5f / divisor;
                    return factor * shifted * shifted + 0.75f;
                }
                if (t < 2.5f / divisor)
                {
                    float32_t shifted = t - 2.25f / divisor;
                    return factor * shifted * shifted + 0.9375f;
                }
                float32_t shifted = t - 2.625f / divisor;
                return factor * shifted * shifted + 0.984375f;
            }
            case easing_kind_t::bezier:
            {
                // pyco::bezier_ease, in core, and not a solver of this file's own: a curve
                // editor's segment normalises to the same unit square and calls the same
                // function, and two numeric inversions of a cubic agree only to the looser of
                // their two tolerances. It clamps the control points' x itself, which is CSS's
                // own constraint and what makes x monotone in t.
                return bezier_ease(easing.first, easing.second, t);
            }
            case easing_kind_t::custom:
            {
                return easing.curve ? easing.curve(easing.user_data, t) : t;
            }
            }
            return t;
        }

        // ---- what the theme says ----------------------------------------------------------

        void set_motion_scale(context_t handle, float32_t scale)
        {
            _context_t *state = _context(handle);
            if (!state)
            {
                set_error("ui: set_motion_scale: invalid context");
                return;
            }
            // The group's, under the group's lock: a part begun on another thread copies it under
            // this lock (`begin_subtree`) - a part of any member of the group, set through any.
            lock(state->share->mutex);
            float32_t was = state->share->motion_scale;
            state->share->motion_scale = maximum(scale, 0.0f);
            bool changed = state->share->motion_scale != was;
            unlock(state->share->mutex);
            // **A setting that changes what is drawn asks its own frame**: since a
            // diagram's flow, the scale changes what a frame draws and not only how a clock settles - a still flow begins to
            // move, a moving one stands at its phase at time 0 - so the frame that shows it is asked by the change, of every
            // member of the group. The same scale again asks nothing.
            if (changed)
            {
                _share_ask(state, "set_motion_scale");
            }
        }

        float32_t motion_scale(context_t handle)
        {
            const _context_t *state = _context(handle);
            return state ? state->share->motion_scale : 1.0f;
        }

        // The motion's scale as a builder has it. The frame's own builder reads the context's,
        // so that `set_motion_scale` inside a frame takes effect at once, as it says; a part,
        // which may be built on another thread while that call is made, reads the copy it took
        // where it was begun.
        static float32_t _motion_scale(const _builder_t *builder)
        {
            return builder->part ? builder->motion_scale : builder->state->share->motion_scale;
        }

        float32_t motion_scale(builder_t handle)
        {
            const _builder_t *builder = _builder(handle);
            return builder ? _motion_scale(builder) : 1.0f;
        }

        static float32_t _duration(const _builder_t *builder, length_t duration)
        {
            const theme_t &theme = *builder->theme; // the builder's: a part may be built on another thread
            float32_t themed = theme.motion_normal > 0.0f ? theme.motion_normal : MOTION_NORMAL;
            float32_t seconds = duration.set ? duration.value : themed;
            return maximum(seconds, 0.0f) * _motion_scale(builder);
        }

        // The preset's curve, for the core's own motion outside this file (an eased scroll).
        easing_t _theme_easing(const _context_t *state)
        {
            return state->theme.motion_easing.kind != easing_kind_t::automatic ? state->theme.motion_easing : easing_t{easing_kind_t::out_cubic};
        }

        static easing_t _easing(const theme_t &theme, const easing_t &easing)
        {
            // easing_t{} is `automatic`: the theme's curve, and out_cubic where the theme has
            // none either. `linear` is a real answer a caller can give and is never the default,
            // which is the reason for the extra enumerator - the same shape control_state_t has.
            if (easing.kind != easing_kind_t::automatic)
            {
                return easing;
            }
            if (theme.motion_easing.kind != easing_kind_t::automatic)
            {
                return theme.motion_easing;
            }
            return {easing_kind_t::out_cubic};
        }

        static spring_t _spring(const theme_t &theme, const spring_t &options)
        {
            spring_t resolved = options;
            if (resolved.stiffness <= 0.0f)
            {
                resolved.stiffness = theme.motion_spring.stiffness > 0.0f ? theme.motion_spring.stiffness : MOTION_SPRING_STIFFNESS;
            }
            if (resolved.damping <= 0.0f)
            {
                resolved.damping = theme.motion_spring.damping > 0.0f ? theme.motion_spring.damping : MOTION_SPRING_DAMPING;
            }
            return resolved;
        }

        // ---- the entry ---------------------------------------------------------------------

        void _motion_init(_context_t *owner)
        {
            map_init(&owner->motions, owner->allocator);
            map_init(&owner->state_motions, owner->allocator);
            map_init(&owner->placements, owner->allocator);
            owner->motion_mutex = mutex_create();
        }

        void _motion_free(_context_t *owner)
        {
            map_free(&owner->motions);
            map_free(&owner->state_motions);
            map_free(&owner->placements);
            if (owner->motion_mutex._sdl)
            {
                destroy(owner->motion_mutex);
                owner->motion_mutex = {};
            }
        }

        // Everything that touches the three tables runs under the context's motion lock, because a
        // component is declared on whatever thread built its part and every one of them may be
        // advancing a value. The critical section is a map lookup and a dozen floating-point
        // operations. Locked and unlocked by hand rather than by a scope guard: there are no
        // destructors in this library, so every path out of these functions unlocks for itself.

        // **A clock that begins in a frame begins at nothing**. A frame's delta
        // is the time that passed *before* it, so it belongs to what was already running when the
        // frame began: a value at rest that is given a target in a frame takes nothing of that
        // frame and the whole of the next one's. Added in the call that begins the leg - as it
        // was - the leg began a frame's time in, which nobody saw while every frame was a
        // sixtieth after the last; after a rest the delta is its clamp, a tenth of a second, and
        // a control's ramp of nine hundredths was over in the frame it began. What is already in
        // flight goes on taking the delta whatever it is retargeted to, or a value retargeted
        // every frame would never move. **And the delta is one step a value a frame**: a second
        // reader of an id in one frame is answered and steps nothing - the frame's delta is one
        // time, and added twice it was also added in the very frame a leg began. Every stepper
        // below says `begins`, and each that a caller can ask twice in a frame says `again`. An
        // element's placement says the first alone: the layout asks it once a frame of each
        // element, by the one pass of the tree it stands in (_place_pass).

        // The entry for an id, made at the target and settled if it is new: an element appearing
        // is where it belongs and does not fly in from zero. `created` says which happened, since
        // a new entry answers immediately rather than advancing; `again`, that the id was already
        // asked in this frame.
        //
        // **Stamped with the frame of the builder it was asked through**, not with the context's
        // count: a part begun between two frames is for the next one, and stamped with the last
        // its entry was swept by that frame's `end` before the part was ever spliced - made
        // afresh, settled, in every call, so such a part's values never moved - and "already
        // asked in this frame" read the same stamp the same wrong way.
        static _motion_t *_motion_entry(_context_t *state, uint32_t frame, uint64_t id, float32_t target, bool *created, bool *again)
        {
            *created = false;
            *again = false;
            _motion_t *value = map_get(&state->motions, id);
            if (!value)
            {
                _motion_t fresh = {};
                fresh.start = target;
                fresh.value = target;
                fresh.target = target;
                fresh.settled = true;
                value = map_set(&state->motions, id, fresh);
                *created = true;
            }
            if (!value)
            {
                return nullptr;
            }
            *again = !*created && value->touched == frame;
            value->touched = frame;
            return value;
        }

        animation_t animate(builder_t handle, uint64_t id, float32_t target, length_t duration, const easing_t &easing)
        {
            _builder_t *builder = _builder(handle);
            if (!builder || !id)
            {
                return {target, true};
            }
            _context_t *state = builder->state;
            float32_t seconds = _duration(builder, duration);
            if (seconds <= 0.0f)
            {
                // Motion off is not a very short animation: it is this, with no entry made.
                return {target, true};
            }
            lock(state->motion_mutex);
            bool created = false;
            bool again = false;
            _motion_t *value = _motion_entry(state, builder->frame, id, target, &created, &again);
            if (!value || created)
            {
                unlock(state->motion_mutex);
                return {target, true};
            }
            bool begins = value->settled && value->target != target; // at rest, and given a target: its leg begins in this frame
            if (value->target != target)
            {
                value->start = value->value;
                value->target = target;
                value->elapsed = 0.0f;
                value->settled = false;
            }
            if (!value->settled && !begins && !again)
            {
                value->elapsed += builder->delta; // the delta the builder was begun under: its frame's, or for a part begun between two frames the last frame's
                float32_t amount = clamp(value->elapsed / seconds, 0.0f, 1.0f);
                value->value = interpolate(value->start, value->target, easing_evaluate(_easing(*builder->theme, easing), amount));
                if (amount >= 1.0f)
                {
                    value->value = value->target;
                    value->settled = true;
                }
            }
            animation_t answer = {value->value, value->settled};
            unlock(state->motion_mutex);
            if (!answer.settled)
            {
                _frame_ask(builder, 0.0f, FRAME_ASKED_CLOCK, "animate"); // on its way: the next frame, through the builder it was read on
            }
            return answer;
        }

        // The substep count is bounded, and the bound has to *cover* the delta's own clamp or a
        // frame at the clamp would leave time unconsumed and the spring would quietly become
        // frame-rate dependent again. Checked here rather than trusted, because both numbers are
        // in pyco_base_config.h and a project overriding one of them would not think to look.
        static_assert(MOTION_MAXIMUM_DELTA <= MOTION_SPRING_STEP * (float32_t)MOTION_SPRING_MAXIMUM_STEPS,
                      "MOTION_SPRING_MAXIMUM_STEPS must cover MOTION_MAXIMUM_DELTA at MOTION_SPRING_STEP");

        animation_t spring(builder_t handle, uint64_t id, float32_t target, const spring_t &options)
        {
            _builder_t *builder = _builder(handle);
            if (!builder || !id)
            {
                return {target, true};
            }
            _context_t *state = builder->state;
            float32_t motion_scale = _motion_scale(builder);
            if (motion_scale <= 0.0f)
            {
                return {target, true};
            }
            lock(state->motion_mutex);
            bool created = false;
            bool again = false;
            _motion_t *value = _motion_entry(state, builder->frame, id, target, &created, &again);
            if (!value || created)
            {
                unlock(state->motion_mutex);
                return {target, true};
            }
            bool begins = value->settled && value->target != target; // at rest, and given a target: nothing is integrated in the frame it leaves rest in
            if (value->target != target)
            {
                value->target = target;
                value->settled = false;
                // The velocity is deliberately kept: that is the whole difference from animate().
            }
            if (!value->settled && !begins && !again)
            {
                spring_t resolved = _spring(*builder->theme, options);
                // A fixed substep, so that 60 Hz and 144 Hz reach the same place at the same
                // moment. motion_scale divides the time rather than the stiffness, so that
                // slowing everything down slows a spring exactly as it lengthens a duration - and
                // the result is clamped to what the loop can consume, so an extreme speed-up on a
                // hitching frame lags visibly instead of silently integrating less than it says.
                float32_t remaining = minimum(builder->delta / motion_scale, MOTION_SPRING_STEP * (float32_t)MOTION_SPRING_MAXIMUM_STEPS);
                uint32_t steps = 0;
                while (remaining > 0.0f && steps < MOTION_SPRING_MAXIMUM_STEPS)
                {
                    float32_t step = minimum(remaining, MOTION_SPRING_STEP);
                    float32_t acceleration = resolved.stiffness * (value->target - value->value) - resolved.damping * value->velocity;
                    value->velocity += acceleration * step;
                    value->value += value->velocity * step;
                    remaining -= step;
                    steps++;
                }
                if (fabsf(value->target - value->value) < MOTION_SETTLE_VALUE && fabsf(value->velocity) < MOTION_SETTLE_VELOCITY)
                {
                    value->value = value->target;
                    value->velocity = 0.0f;
                    value->settled = true;
                }
            }
            animation_t answer = {value->value, value->settled};
            unlock(state->motion_mutex);
            if (!answer.settled)
            {
                _frame_ask(builder, 0.0f, FRAME_ASKED_CLOCK, "spring");
            }
            return answer;
        }

        // ---- an element easing into its place -----------------------------------------------

        void _placement_offset(_context_t *owner, uint64_t id, const motion_t &motion, const float32_t position[2], const float32_t scrolled[2], uint64_t space,
                               const float32_t origin[2], float32_t space_scale, float32_t offset[2])
        {
            offset[0] = 0.0f;
            offset[1] = 0.0f;
            if (!id || !motion.enabled)
            {
                return;
            }
            float32_t themed = owner->theme.motion_normal > 0.0f ? owner->theme.motion_normal : MOTION_NORMAL;
            float32_t seconds = maximum(motion.duration.set ? motion.duration.value : themed, 0.0f) * owner->share->motion_scale;
            if (seconds <= 0.0f)
            {
                return;
            }
            // The place it is remembered at: the solve's, less the scroll its ancestors have
            // applied. A container scrolling by 200 shifts every child, and easing that is a list
            // that lags behind its own scrollbar. **And in the nearest zoom root's own points**,
            // from where that root stands: a pinch moves every element of a
            // node in pixels, and easing that is a node whose rows lag behind it.
            float32_t target[2] = {(position[0] + scrolled[0] - origin[0]) / space_scale, (position[1] + scrolled[1] - origin[1]) / space_scale};
            lock(owner->motion_mutex);
            _placement_t *value = map_get(&owner->placements, id);
            if (!value)
            {
                // No previous place means no motion: an element that just appeared is drawn where
                // it belongs and does not fly in from nowhere. Where a thing comes *from* is a
                // design decision, and the solve has no opinion about it.
                _placement_t fresh = {};
                fresh.drawn[0] = target[0];
                fresh.drawn[1] = target[1];
                fresh.start[0] = target[0];
                fresh.start[1] = target[1];
                fresh.target[0] = target[0];
                fresh.target[1] = target[1];
                fresh.space = space;
                fresh.space_scale = space_scale;
                value = map_set(&owner->placements, id, fresh);
                if (value)
                {
                    value->touched = owner->frame;
                }
                unlock(owner->motion_mutex);
                return;
            }
            value->touched = owner->frame; // placed once a frame: the layout asks each element by the one pass of the tree it stands in (_place_pass)
            if (value->space != space)
            {
                // **Another space - a zoom crossing 1, an element into or out of a zoom root**: its
                // places are numbers of the old one. What crosses is the element's offset from its
                // own target - the leg's start and where it is drawn, each a difference from the
                // old target, in the new space's units - and the target is this frame's. Settled
                // it stays settled; on its way it goes on from where it is drawn, by its node.
                float32_t factor = value->space_scale / space_scale;
                for (uint32_t axis = 0; axis < 2; axis++)
                {
                    value->start[axis] = target[axis] + (value->start[axis] - value->target[axis]) * factor;
                    value->drawn[axis] = target[axis] + (value->drawn[axis] - value->target[axis]) * factor;
                    value->target[axis] = target[axis];
                }
                value->space = space;
            }
            value->space_scale = space_scale; // the same space at another zoom: its points are the points they were
            // Where it was when the frame began: drawn at the place the solve last gave it, or on
            // its way there. One that leaves a settled place in this frame begins here.
            bool begins = value->drawn[0] == value->target[0] && value->drawn[1] == value->target[1];
            if (value->target[0] != target[0] || value->target[1] != target[1])
            {
                value->start[0] = value->drawn[0];
                value->start[1] = value->drawn[1];
                value->target[0] = target[0];
                value->target[1] = target[1];
                value->elapsed = 0.0f;
            }
            if (value->drawn[0] == target[0] && value->drawn[1] == target[1])
            {
                unlock(owner->motion_mutex);
                return; // settled: the element is where it belongs and nothing is applied
            }
            if (begins)
            {
                // It takes nothing of the frame it leaves its place in: drawn where it was, the
                // whole of its travel still ahead of it.
                offset[0] = (value->drawn[0] - target[0]) * space_scale;
                offset[1] = (value->drawn[1] - target[1]) * space_scale;
                unlock(owner->motion_mutex);
                _frame_ask(owner, 0.0f, FRAME_ASKED_CLOCK, "a placement"); // the solve's, inside `end` on the main thread: asked of the context
                return;
            }
            value->elapsed += owner->delta;
            float32_t amount = clamp(value->elapsed / seconds, 0.0f, 1.0f);
            float32_t eased = easing_evaluate(_easing(owner->theme, motion.easing), amount); // the solve's, on the main thread
            for (uint32_t axis = 0; axis < 2; axis++)
            {
                value->drawn[axis] = amount >= 1.0f ? value->target[axis] : interpolate(value->start[axis], value->target[axis], eased);
                offset[axis] = (value->drawn[axis] - target[axis]) * space_scale; // the space's points, turned back by this frame's scale
            }
            unlock(owner->motion_mutex);
            if (amount < 1.0f)
            {
                _frame_ask(owner, 0.0f, FRAME_ASKED_CLOCK, "a placement"); // still on its way to the place the solve gave it
            }
        }

        // ---- the sweep ---------------------------------------------------------------------

        void _motion_sweep(_context_t *owner)
        {
            if (!owner->motions.length && !owner->state_motions.length && !owner->placements.length)
            {
                return;
            }
            lock(owner->motion_mutex);
            for (uint32_t slot = 0; map_next(&owner->state_motions, &slot); slot++)
            {
                if (owner->state_motions.values[slot].touched != owner->frame)
                {
                    map_remove(&owner->state_motions, owner->state_motions.keys[slot]);
                }
            }
            for (uint32_t slot = 0; map_next(&owner->placements, &slot); slot++)
            {
                // An element undeclared for a frame is new when it comes back, and is drawn where
                // it belongs rather than flying in from where it used to be: a dock tab switched
                // away and back, or a row a virtual container recycled, must not cross the room.
                if (owner->placements.values[slot].touched != owner->frame)
                {
                    map_remove(&owner->placements, owner->placements.keys[slot]);
                }
            }
            for (uint32_t slot = 0; map_next(&owner->motions, &slot); slot++)
            {
                if (owner->motions.values[slot].touched != owner->frame)
                {
                    // Nothing read it this frame, so nothing is animating it: an animation nobody
                    // reads is not running. That is the whole lifetime rule, and it is why these
                    // do not live in the state store - whose rule is about the id being declared,
                    // which is a different question and would keep a settled entry alive for as
                    // long as its element exists.
                    map_remove(&owner->motions, owner->motions.keys[slot]); // a tombstone: the walk is not disturbed
                }
            }
            unlock(owner->motion_mutex);
        }

        // ---- a control's state, blended -------------------------------------------------

        static uint32_t _state_index(control_state_t state)
        {
            // `automatic` means "resolve it", and by the time a component has a state to draw it
            // has been resolved; anything unknown reads as normal, which is what theme_style does.
            uint32_t index = (uint32_t)state;
            return index >= 1 && index <= CONTROL_STATE_COUNT ? index - 1 : 0;
        }

        static state_blend_t _settled_blend(control_state_t state)
        {
            state_blend_t blend = {};
            blend.weight[_state_index(state)] = 1.0f;
            blend.state = state;
            blend.settled = true;
            return blend;
        }

        state_blend_t animated_state(builder_t handle, uint64_t id, control_state_t state, length_t duration)
        {
            _builder_t *builder = _builder(handle);
            if (!builder || !id)
            {
                return _settled_blend(state);
            }
            _context_t *owner = builder->state;
            const theme_t &theme = *builder->theme; // the builder's: a control is declared on any thread
            float32_t themed = theme.motion_fast > 0.0f ? theme.motion_fast : MOTION_FAST;
            float32_t seconds = maximum(duration.set ? duration.value : themed, 0.0f) * _motion_scale(builder);
            if (seconds <= 0.0f)
            {
                return _settled_blend(state);
            }
            uint32_t current = _state_index(state);
            lock(owner->motion_mutex);
            _state_motion_t *value = map_get(&owner->state_motions, id);
            if (!value)
            {
                // A control appearing is in the state it is in, not ramping into it.
                _state_motion_t fresh = {};
                fresh.weight[current] = 1.0f;
                fresh.asked = current;
                fresh.settled = true;
                value = map_set(&owner->state_motions, id, fresh);
                if (value)
                {
                    value->touched = builder->frame;
                }
                unlock(owner->motion_mutex);
                return _settled_blend(state);
            }
            bool again = value->touched == builder->frame; // asked once already in this frame - the frame the builder is for, as `_motion_entry` stamps
            value->touched = builder->frame;
            // Disabled is a mode and never ramps, in or out: a form that locks a field mid-edit
            // has to read as locked at once, and a control coming back has to read as live at once.
            uint32_t disabled = _state_index(control_state_t::disabled);
            if (current == disabled || value->weight[disabled] > 0.0f)
            {
                for (uint32_t index = 0; index < CONTROL_STATE_COUNT; index++)
                {
                    value->weight[index] = index == current ? 1.0f : 0.0f;
                }
                value->asked = current;
                value->settled = true;
                unlock(owner->motion_mutex);
                return _settled_blend(state);
            }
            // A ramp begins where a control that had arrived is asked for another state. **The
            // weights cannot say it**: a ramp that takes nothing of its first frame has, on its
            // second, the very weights it had - all on the state it is leaving, asked for another -
            // and would read as beginning again for ever. So the entry keeps what the last call
            // asked for and what it answered.
            bool begins = value->settled && value->asked != current;
            value->asked = current;
            float32_t step = begins || again ? 0.0f : builder->delta / seconds;
            float32_t total = 0.0f;
            for (uint32_t index = 0; index < CONTROL_STATE_COUNT; index++)
            {
                float32_t target = index == current ? 1.0f : 0.0f;
                float32_t weight = value->weight[index];
                weight += clamp(target - weight, -step, step);
                value->weight[index] = clamp(weight, 0.0f, 1.0f);
                total += value->weight[index];
            }
            state_blend_t blend = {};
            blend.state = state;
            // The curve is applied to the weights and the result renormalised, rather than to one
            // progress between two states: that is what keeps three states in play meaningful and
            // an interruption free of special cases. For the ordinary two-state crossfade it is
            // exact at both ends and at the middle, and a shade flatter than the curve in between,
            // which over 90 ms is not a difference anyone can see.
            easing_t curve = _easing(theme, {});
            float32_t eased_total = 0.0f;
            if (total > 0.0f)
            {
                for (uint32_t index = 0; index < CONTROL_STATE_COUNT; index++)
                {
                    blend.weight[index] = easing_evaluate(curve, value->weight[index] / total);
                    eased_total += blend.weight[index];
                }
            }
            if (total > 0.0f && eased_total > 0.0f)
            {
                for (uint32_t index = 0; index < CONTROL_STATE_COUNT; index++)
                {
                    blend.weight[index] /= eased_total;
                }
            }
            // Exactly the state once it has arrived, so a settled control is drawn with what it
            // would have been drawn with before any of this existed - which is what every golden
            // page checks. What is answered is kept: it is what "had arrived" is asked of, when
            // the control is next asked for another state.
            bool arrived = total <= 0.0f || eased_total <= 0.0f || blend.weight[current] >= 1.0f - MOTION_SETTLE_VALUE;
            value->settled = arrived;
            unlock(owner->motion_mutex);
            if (!arrived)
            {
                // A ramp of color moves nothing the next frame reads: this asking is the only
                // thing that brings its next step, which is what makes it the invariant's first row.
                _frame_ask(builder, 0.0f, FRAME_ASKED_CLOCK, "animated_state");
            }
            return arrived ? _settled_blend(state) : blend;
        }

        // Is there anything to blend? Settled is one state entirely, and a hand-made
        // state_blend_t{} carries no weight at all - zero has to be valid here as it is
        // everywhere else, and it reads as the state it names. One definition, because the three
        // below ask it identically and three copies of a rule are three chances for it to drift.
        static bool _blend_carries(const state_blend_t &blend)
        {
            if (blend.settled)
            {
                return false;
            }
            float32_t carried_total = 0.0f;
            for (uint32_t index = 0; index < CONTROL_STATE_COUNT; index++)
            {
                carried_total += blend.weight[index];
            }
            return carried_total > 0.0f;
        }

        color_t blend_color(const state_blend_t &blend, const color_t *by_state)
        {
            if (!by_state)
            {
                return {};
            }
            if (!_blend_carries(blend))
            {
                return by_state[_state_index(blend.state)];
            }
            // Summed **premultiplied**, and unpremultiplied at the end, for the reason
            // color_interpolate states: `color_t{}` is transparent black, and a control's rest
            // fill is very often exactly that, so summing straight alpha drags the color toward
            // black on its way in. Identical whenever every weighted state has the same alpha.
            color_t result = {};
            for (uint32_t index = 0; index < CONTROL_STATE_COUNT; index++)
            {
                float32_t weight = blend.weight[index];
                if (weight <= 0.0f)
                {
                    continue;
                }
                float32_t premultiplied = by_state[index].a * weight;
                result.r += by_state[index].r * premultiplied;
                result.g += by_state[index].g * premultiplied;
                result.b += by_state[index].b * premultiplied;
                result.a += premultiplied;
            }
            if (result.a > 0.0f)
            {
                result.r /= result.a;
                result.g /= result.a;
                result.b /= result.a;
            }
            return result;
        }

        // The two below fold pairwise rather than summing, because a paint and a style are not
        // vectors: their identities (a kind, a texture, a face) are chosen by the *nearer* end,
        // and "nearer" only means anything between two of them. Folding in order with a running
        // weight gives the heaviest one those fields, which is the rule interpolate_paint states.
        paint_t blend_paint(const state_blend_t &blend, const paint_t *by_state)
        {
            if (!by_state)
            {
                return {};
            }
            if (!_blend_carries(blend))
            {
                return by_state[_state_index(blend.state)];
            }
            paint_t result = {};
            float32_t carried = 0.0f;
            for (uint32_t index = 0; index < CONTROL_STATE_COUNT; index++)
            {
                float32_t weight = blend.weight[index];
                if (weight <= 0.0f)
                {
                    continue;
                }
                if (carried <= 0.0f)
                {
                    result = by_state[index];
                    carried = weight;
                    continue;
                }
                carried += weight;
                result = interpolate_paint(result, by_state[index], weight / carried);
            }
            return result;
        }

        style_t blend_style(const state_blend_t &blend, const style_t *by_state)
        {
            if (!by_state)
            {
                return {};
            }
            if (!_blend_carries(blend))
            {
                return by_state[_state_index(blend.state)];
            }
            style_t result = {};
            float32_t carried = 0.0f;
            for (uint32_t index = 0; index < CONTROL_STATE_COUNT; index++)
            {
                float32_t weight = blend.weight[index];
                if (weight <= 0.0f)
                {
                    continue;
                }
                if (carried <= 0.0f)
                {
                    result = by_state[index];
                    carried = weight;
                    continue;
                }
                carried += weight;
                result = interpolate_style(result, by_state[index], weight / carried);
            }
            return result;
        }

        // ---- the frame's numbers ------------------------------------------------------------

        float32_t delta(builder_t handle)
        {
            _builder_t *builder = _builder(handle);
            return builder ? builder->delta : 0.0f; // the builder's own copy: the frame's, or for a part begun between two frames the last frame's
        }

        bool first_frame(builder_t handle, uint64_t id)
        {
            _builder_t *builder = _builder(handle);
            if (!builder || !id)
            {
                return false;
            }
            const _frame_t *previous = _last_ended(builder->state);
            if (!previous)
            {
                return true; // the first frame of a context: everything in it is new
            }
            return !_id_set_has(&previous->ids, id);
        }
    } // namespace ui
} // namespace pyco
