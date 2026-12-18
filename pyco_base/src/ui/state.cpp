// state.cpp - the ui core's state store: persistent per-id data a component
// keeps between frames, read as a frozen snapshot while a frame is declared and written when it
// ends. An open-addressing map from (id, kind) to an entry over per-kind slabs with free lists.

#include "internal.h"
#include <math.h>   // fabs
#include <stdio.h>  // snprintf: a kind's asker
#include <string.h> // strcmp: a kind is its name

namespace pyco
{
    namespace ui
    {
        constexpr uint32_t SLAB_BYTES = 64 * 1024; // a kind's slab holds this much, at least one entry, at most 256
        constexpr uint32_t MAXIMUM_ENTRIES_PER_SLAB = 256;

        static bool _power_of_two(size_t value) { return value && (value & (value - 1)) == 0; }

        void _store_init(_share_t *share)
        {
            list_init(&share->kinds, share->allocator);
            map_init(&share->store, share->allocator);
        }

        // An entry's value may own something the store knows nothing about (a field's editor
        // owns a piece table); the kind's release hook is the one place that is given back.
        static void _release(const _state_kind_t *kind, void *data)
        {
            if (kind->release)
            {
                kind->release(data, kind->user_data);
            }
        }

        void _store_free(_share_t *share)
        {
            for (uint32_t slot = 0; map_next(&share->store, &slot); slot++)
            {
                const _state_kind_t *kind = &share->kinds.data[share->store.keys[slot].kind - 1];
                _release(kind, share->store.values[slot].data);
            }
            for (uint32_t kind_index = 0; kind_index < share->kinds.length; kind_index++)
            {
                _state_kind_t *kind = &share->kinds.data[kind_index];
                for (uint32_t slab_index = 0; slab_index < kind->slabs.length; slab_index++)
                {
                    free(share->allocator, kind->slabs.data[slab_index], (size_t)kind->stride * kind->entries_per_slab);
                }
                list_free(&kind->slabs);
                free(share->allocator, kind->asker_write, strlen(kind->asker_write) + 1);
                free(share->allocator, kind->asker_sweep, strlen(kind->asker_sweep) + 1);
            }
            list_free(&share->kinds);
            map_free(&share->store);
        }

        // The words a kind's asking is said in: the store's, with the kind's name after them, so
        // "why this frame" names the component and not only the store. Made once a kind.
        static char *_asker(_context_t *owner, const char *words, const char *name)
        {
            size_t length = strlen(words) + strlen(name);
            char *text = (char *)allocate(owner->share->allocator, length + 1, 1);
            if (text)
            {
                snprintf(text, length + 1, "%s%s", words, name);
            }
            return text;
        }

        state_kind_t register_state(context_t context, const char *name, size_t size, size_t alignment, state_lifetime_t lifetime,
                                    state_release_t release, void *user_data)
        {
            PYCO_ASSERT(is_main_thread());
            _context_t *owner = _context(context);
            if (!owner)
            {
                set_error("ui: register_state: invalid context");
                return {};
            }
            if (!size)
            {
                set_error("ui: register_state(%s): a kind needs a size", name ? name : "?");
                return {};
            }
            if (!alignment)
            {
                alignment = DEFAULT_ALIGNMENT;
            }
            if (!_power_of_two(alignment))
            {
                set_error("ui: register_state(%s): the alignment must be a power of two", name ? name : "?");
                return {};
            }
            // A kind is its name: a component registers on every call and the first one wins,
            // which is the only way a control first used in the middle of a frame can have a
            // kind at all. Disagreeing about what the name means is an error, not a silent
            // second kind under one name.
            const char *kind_name = name ? name : "state";
            for (uint32_t kind_index = 0; kind_index < owner->share->kinds.length; kind_index++)
            {
                const _state_kind_t *existing = &owner->share->kinds.data[kind_index];
                if (strcmp(existing->name, kind_name) != 0)
                {
                    continue;
                }
                if (existing->size != size || existing->alignment != alignment || existing->lifetime != lifetime || existing->release != release || existing->user_data != user_data)
                {
                    set_error("ui: register_state(%s): already registered with a different size, alignment, lifetime or release hook", kind_name);
                    return {};
                }
                return {kind_index + 1};
            }
            size_t link_size = sizeof(void *);
            size_t stride = align_up(size > link_size ? size : link_size, alignment > alignof(void *) ? alignment : alignof(void *));
            _state_kind_t kind = {};
            kind.name = kind_name;
            kind.size = (uint32_t)size;
            kind.alignment = (uint32_t)alignment;
            kind.lifetime = lifetime;
            kind.release = release;
            kind.user_data = user_data;
            kind.stride = (uint32_t)stride;
            kind.entries_per_slab = (uint32_t)clamp<size_t>(SLAB_BYTES / stride, 1, MAXIMUM_ENTRIES_PER_SLAB);
            // Every room before the kind is kept: a refused one leaves no kind, and the next call
            // registers again.
            if (!list_reserve_more(&owner->share->kinds, 1))
            {
                set_error("ui: register_state(%s): the room for the kind was refused", kind_name);
                return {};
            }
            kind.asker_write = _asker(owner, "the store: ", kind_name);
            kind.asker_sweep = _asker(owner, "the store's sweep: ", kind_name);
            if (!kind.asker_write || !kind.asker_sweep)
            {
                if (kind.asker_write)
                {
                    free(owner->share->allocator, kind.asker_write, strlen(kind.asker_write) + 1);
                }
                if (kind.asker_sweep)
                {
                    free(owner->share->allocator, kind.asker_sweep, strlen(kind.asker_sweep) + 1);
                }
                set_error("ui: register_state(%s): the room for the kind was refused", kind_name);
                return {};
            }
            list_init(&kind.slabs, owner->share->allocator);
            list_push_reserved(&owner->share->kinds) = kind;
            return {owner->share->kinds.length};
        }

        static const _state_kind_t *_kind(const _context_t *owner, state_kind_t kind, const char *function)
        {
            if (!kind.value || kind.value > owner->share->kinds.length)
            {
                set_error("ui: %s: kind %u is not registered on this context", function, kind.value);
                return nullptr;
            }
            return &owner->share->kinds.data[kind.value - 1];
        }

        // ---- slabs ----------------------------------------------------------------------

        // One entry's slot, or null when the room for a new slab was refused: the kind as it was.
        static void *_slab_take(_context_t *owner, _state_kind_t *kind)
        {
            if (!kind->free_list)
            {
                if (!list_reserve_more(&kind->slabs, 1))
                {
                    return nullptr;
                }
                size_t alignment = kind->alignment > DEFAULT_ALIGNMENT ? kind->alignment : DEFAULT_ALIGNMENT;
                size_t bytes = (size_t)kind->stride * kind->entries_per_slab;
                uint8_t *slab = (uint8_t *)allocate(owner->share->allocator, bytes, alignment);
                if (!slab)
                {
                    return nullptr;
                }
                list_push_reserved(&kind->slabs) = (void *)slab;
                for (uint32_t entry_index = kind->entries_per_slab; entry_index > 0; entry_index--) // pushed last to first, so the first is taken first
                {
                    void *entry = slab + (size_t)(entry_index - 1) * kind->stride;
                    *(void **)entry = kind->free_list;
                    kind->free_list = entry;
                }
            }
            void *entry = kind->free_list;
            kind->free_list = *(void **)entry;
            kind->count++;
            return entry;
        }

        static void _slab_give(_state_kind_t *kind, void *entry)
        {
            *(void **)entry = kind->free_list;
            kind->free_list = entry;
            kind->count--;
        }

        // ---- declaration: reads and recorded writes ---------------------------------------

        const void *state(builder_t handle, uint64_t id, state_kind_t kind)
        {
            _builder_t *builder = _builder(handle);
            if (!builder)
            {
                set_error("ui: state: invalid builder (the frame has ended, or the part was spliced or dropped)");
                return nullptr;
            }
            const _state_kind_t *record = _kind(builder->state, kind, "state");
            if (!record || !id)
            {
                return nullptr; // an anonymous element has no state: a miss, not a failure
            }
            _state_key_t key = {id, kind.value, 0};
            // **A pair this builder wrote this frame answers its own copy**: the copy owns what the entry
            // owns, so a kind whose copy regrew a list or freed a block has freed what the entry still names - a read of
            // the entry after the write followed a pointer into freed memory (the sanitizer's first listing, through the
            // code view's line map). Released this frame, it answers null: the entry goes at `end`. A read before any
            // write is the entry, as it was when begin ran. A `frame` kind is the frame before's word and answers the
            // entry always - its copy is the word to the frame after. A part is a builder of its own: a frame's read
            // after a part's write still reads the entry.
            if (record->lifetime != state_lifetime_t::frame)
            {
                void *const *handed = map_get(&builder->written, key);
                if (handed)
                {
                    return *handed;
                }
            }
            const _state_entry_t *entry = map_get(&builder->state->share->store, key);
            return entry ? entry->data : nullptr;
        }

        void *write_state(builder_t handle, uint64_t id, state_kind_t kind)
        {
            _builder_t *builder = _builder(handle);
            if (!builder)
            {
                set_error("ui: write_state: invalid builder (the frame has ended, or the part was spliced or dropped)");
                return nullptr;
            }
            const _state_kind_t *record = _kind(builder->state, kind, "write_state");
            if (!record)
            {
                return nullptr;
            }
            if (!id)
            {
                if (_seed_known(builder))
                {
                    set_error("ui: write_state(%s): an anonymous element (id 0) has no state", record->name);
                }
                return nullptr; // past ABANDONED_DEPTH no id is known: the write is dropped, the frame's abandon said
            }
            // **A second write of the pair in this frame continues the first's copy**: the operation the
            // first pushed carries it, and what the second writes is what lands. Two copies of one entry were two owners
            // of what it holds - a value made at first sight made twice and one lost, a value freed before the next is
            // made freed twice - and the two declarations of a duplicate id are one item, so one press reached both.
            _state_key_t key = {id, kind.value, 0};
            void *const *handed = map_get(&builder->written, key);
            if (handed && *handed)
            {
                return *handed;
            }
            // **Released earlier in this frame** - a null copy in the map: the entry goes at `end`, its hook run over what
            // it holds, so a write after the release **starts zeroed**. A copy of the entry would land after the hook had
            // freed what it points at, and the new entry would hold it.
            bool released = handed != nullptr;
            // **A refused room answers null, said, and abandons the frame** - or the part, which abandons the
            // frame at its splice. Never a stand-in: the copy carries the entry's ownership, so a second one would free
            // what the live entry still points at, and a zeroed one would leak whatever the caller allocates into it. The
            // map's room is asked with the operation's, so the `map_set` below never grows it (nothing is removed from
            // the map, so it holds no tombstones).
            bool room = list_reserve_more(&builder->operations, 1) && map_reserve(&builder->written, builder->written.length + 1);
            void *value = room ? arena_allocate(builder->arena, record->size, record->alignment) : nullptr;
            if (!value)
            {
                if (builder->abandoned)
                {
                    set_error("ui: the room for a stored %s was refused: its write is lost", record->name);
                }
                _abandon(builder, "a stored value's write");
                return nullptr;
            }
            const _state_entry_t *entry = released ? nullptr : map_get(&builder->state->share->store, key);
            if (entry)
            {
                memcpy(value, entry->data, record->size);
            }
            else
            {
                memset(value, 0, record->size);
            }
            list_push_reserved(&builder->operations) = {id, kind.value, value};
            map_set(&builder->written, key, value); // its room asked above
            return value;
        }

        void release_state(builder_t handle, uint64_t id, state_kind_t kind)
        {
            _builder_t *builder = _builder(handle);
            if (!builder)
            {
                set_error("ui: release_state: invalid builder (the frame has ended, or the part was spliced or dropped)");
                return;
            }
            if (!_kind(builder->state, kind, "release_state") || !id)
            {
                return;
            }
            if (!list_reserve_more(&builder->operations, 1) || !map_reserve(&builder->written, builder->written.length + 1))
            {
                if (builder->abandoned)
                {
                    set_error("ui: the room for a stored value's release was refused: the entry stays");
                }
                _abandon(builder, "a stored value's release");
                return;
            }
            list_push_reserved(&builder->operations) = {id, kind.value, nullptr};
            // **The release ends the frame's copy of the pair**: a null copy in the map says "released this
            // frame", so a write after it starts zeroed - never from the entry, whose hook runs over what it holds at
            // `end` before that write lands. Its room asked above.
            map_set(&builder->written, _state_key_t{id, kind.value, 0}, (void *)nullptr);
        }

        // A scroll container's offset. Both go through the live entry rather than through
        // write_state's snapshot: this is not declaration state but the container's position,
        // which the wheel has already moved this frame and which the solve reads at end. A
        // deferred write would land after the solve, so a component that reveals its caret
        // would draw one frame with the caret outside the clip - and would then be reading a
        // different offset than the one its own rows were placed with.
        scroll_offset_t scroll_offset(builder_t handle, uint64_t id)
        {
            _builder_t *builder = _builder(handle);
            if (!builder)
            {
                set_error("ui: scroll_offset: invalid builder (the frame has ended, or the part was spliced or dropped)");
                return {};
            }
            const _scroll_state_t *value = (const _scroll_state_t *)_store_value(builder->state, id, builder->state->scroll_kind, false);
            return value ? scroll_offset_t{value->x, value->y} : scroll_offset_t{};
        }

        bool scroll_dragging(builder_t handle, uint64_t id)
        {
            _builder_t *builder = _builder(handle);
            if (!builder || !id)
            {
                return false;
            }
            // The interaction's own record, not the store's: a track drag is a gesture in flight
            // and lives exactly as long as the button is down.
            return builder->state->interaction.track_id == id;
        }

        void set_scroll_offset(builder_t handle, uint64_t id, const scroll_offset_t &offset)
        {
            _builder_t *builder = _builder(handle);
            if (!builder)
            {
                set_error("ui: set_scroll_offset: invalid builder (the frame has ended, or the part was spliced or dropped)");
                return;
            }
            if (!id)
            {
                set_error("ui: set_scroll_offset: an anonymous element (id 0) has no offset to set");
                return;
            }
            _scroll_state_t *value = (_scroll_state_t *)_store_value(builder->state, id, builder->state->scroll_kind, true);
            if (!value)
            {
                return;
            }
            value->x = maximum(offset.x, 0.0);
            value->y = maximum(offset.y, 0.0);
            // A direct write cancels an animation: this is somebody saying where the container is,
            // not where it should end up.
            value->animating_x = false;
            value->animating_y = false;
        }

        void scroll_to(builder_t handle, uint64_t id, const scroll_offset_t &offset, length_t duration)
        {
            _builder_t *builder = _builder(handle);
            if (!builder)
            {
                set_error("ui: scroll_to: invalid builder (the frame has ended, or the part was spliced or dropped)");
                return;
            }
            if (!id)
            {
                set_error("ui: scroll_to: an anonymous element (id 0) has no offset to set");
                return;
            }
            _context_t *state = builder->state;
            float32_t themed = state->theme.motion_normal > 0.0f ? state->theme.motion_normal : MOTION_NORMAL;
            float32_t seconds = maximum(duration.set ? duration.value : themed, 0.0f) * state->share->motion_scale;
            if (seconds <= 0.0f)
            {
                set_scroll_offset(handle, id, offset); // motion off is exactly the direct write
                return;
            }
            _scroll_state_t *value = (_scroll_state_t *)_store_value(state, id, state->scroll_kind, true);
            if (!value)
            {
                return;
            }
            value->target_x = maximum(offset.x, 0.0);
            value->target_y = maximum(offset.y, 0.0);
            value->start_x = value->x;
            value->start_y = value->y;
            value->wrote_x = value->x;
            value->wrote_y = value->y;
            value->elapsed_x = 0.0f;
            value->elapsed_y = 0.0f;
            value->animating_x = true;
            value->animating_y = true;
            value->seconds_x = seconds;
            value->seconds_y = seconds;
            // Asked from declaration, a leg begins after this frame's step and the next `begin`'s
            // is its first: the time between the two has passed with the leg running, which is
            // what a frame's delta is - as a layer opened at `end` is running
            // from there. Only a notch begins *before* its own begin's step, and says so to that
            // step (_scroll_to, input.cpp); nothing is said here.
            _frame_ask(builder, 0.0f, FRAME_ASKED_CLOCK, "scroll_to"); // ... and that step has a frame to be taken in
        }

        // Every animated scroll container, once per frame at begin: after the resolve, so a wheel
        // or a thumb this frame has already cancelled whatever it should, and before declaration,
        // so the solve places with the position this frame actually has.
        void _scroll_advance(_context_t *owner)
        {
            if (!owner->scroll_kind.value)
            {
                return;
            }
            for (uint32_t slot = 0; map_next(&owner->share->store, &slot); slot++)
            {
                // **The containers this context shows**: in a share group the
                // store holds every window's, and each is stepped by its own window's delta alone.
                if (owner->share->store.keys[slot].kind != owner->scroll_kind.value || owner->share->store.values[slot].owner != owner->context_id)
                {
                    continue;
                }
                _scroll_state_t *value = (_scroll_state_t *)owner->share->store.values[slot].data;
                // **What the resolve said to this step is taken here, from every state and before
                // anything is asked of it** - the one place the two flags are put down. They are
                // the resolve's word to the step of its own `begin` and to no later one: a notch
                // may begin a leg and something behind it in the same events cancel it (a drag's
                // edge scrolling the container), so that neither axis is easing by now, and a flag
                // left up there would be read by the step of some later frame as its own - a
                // `scroll_to` from declaration losing the step that is its first.
                bool began[2] = {value->began_x, value->began_y};
                value->began_x = false;
                value->began_y = false;
                if (!value->animating_x && !value->animating_y)
                {
                    continue;
                }
                easing_t curve = _theme_easing(owner);
                for (uint32_t axis = 0; axis < 2; axis++)
                {
                    bool *animating = axis == 0 ? &value->animating_x : &value->animating_y;
                    if (!*animating)
                    {
                        continue;
                    }
                    if (began[axis])
                    {
                        // A leg that is running asks where it is stepped, whoever else does: the
                        // notch that began it is an event, so "input" has asked for this very
                        // frame today - a fact about that asker and not about this clock, and
                        // what the answer's why says of it is "a clock" as well.
                        _frame_ask(owner, 0.0f, FRAME_ASKED_CLOCK, "an eased scroll");
                        continue; // a notch began this leg, from rest, in this begin's resolve: nothing of this frame, and the whole of the next one's
                    }
                    float64_t *position = axis == 0 ? &value->x : &value->y;
                    float64_t wrote = axis == 0 ? value->wrote_x : value->wrote_y;
                    // The solve clamps the position and writes the clamped value back, so a
                    // target past the end of the content shows up here as a position that is no
                    // longer the one this wrote. Stopping then is what keeps an animation from
                    // pulling against the clamp for the rest of its duration - and it needs no
                    // knowledge of the limits, which only the solve has.
                    if (*position != wrote)
                    {
                        *animating = false;
                        continue;
                    }
                    // Each axis on its own clock. They are independent legs - a wheel notch
                    // re-bases one of them and leaves the other alone - so a shared elapsed
                    // restarted the untouched axis's easing at 0 against a start it had long
                    // since left, which reads as the content jumping back to where that leg began.
                    float32_t *elapsed = axis == 0 ? &value->elapsed_x : &value->elapsed_y;
                    float32_t given = axis == 0 ? value->seconds_x : value->seconds_y;
                    float32_t seconds = given > 0.0f ? given : MOTION_NORMAL;
                    *elapsed += owner->delta;
                    float32_t amount = clamp(*elapsed / seconds, 0.0f, 1.0f);
                    float64_t eased = (float64_t)easing_evaluate(curve, amount);
                    float64_t start = axis == 0 ? value->start_x : value->start_y;
                    float64_t target = axis == 0 ? value->target_x : value->target_y;
                    *position = start + (target - start) * eased;
                    if (amount >= 1.0f)
                    {
                        *position = target;
                        *animating = false;
                    }
                    else
                    {
                        _frame_ask(owner, 0.0f, FRAME_ASKED_CLOCK, "an eased scroll"); // still on its way: the next frame
                    }
                    (axis == 0 ? value->wrote_x : value->wrote_y) = *position;
                }
            }
        }

        // Give one entry back: its own release hook, then its slab slot, then the key. The one
        // door for it, because there are two sweeps at end - this file's, which asks whether the
        // id was declared, and motion.cpp's, which asks whether anything read the value - and the
        // three steps must not exist twice.
        void _store_drop(_context_t *owner, _state_key_t key)
        {
            _state_entry_t *entry = map_get(&owner->share->store, key);
            if (!entry)
            {
                return;
            }
            _state_kind_t *kind = &owner->share->kinds.data[key.kind - 1];
            _release(kind, entry->data);
            _slab_give(kind, entry->data);
            map_remove(&owner->share->store, key); // a tombstone: a walk in progress is not disturbed
        }

        // The live entry, for the input resolve at begin - which is not declaration and so does
        // not go through write_state's snapshot rule (the wheel moves a scroll offset before
        // anything is declared, and the layout reads the moved value the same frame).
        void *_store_value(_context_t *owner, uint64_t id, state_kind_t kind, bool create)
        {
            if (!kind.value || kind.value > owner->share->kinds.length || !id)
            {
                return nullptr;
            }
            _state_kind_t *record = &owner->share->kinds.data[kind.value - 1];
            _state_key_t key = {id, kind.value, 0};
            _state_entry_t *entry = map_get(&owner->share->store, key);
            if (!entry)
            {
                if (!create)
                {
                    return nullptr;
                }
                void *data = _slab_take(owner, record);
                if (data)
                {
                    memset(data, 0, record->size);
                    entry = map_set(&owner->share->store, key, _state_entry_t{.data = data, .kind = kind.value, .frame = owner->frame, .owner = owner->context_id});
                    if (!entry)
                    {
                        _slab_give(record, data);
                    }
                }
                if (!entry)
                {
                    set_error("ui: the room for a stored %s was refused: the input that moves it is lost", record->name);
                    return nullptr; // every caller that creates answers null as a miss: the offset stays where it was
                }
            }
            return entry->data; // a read and a write stamp nothing: the one kind a stamp is read of, `frame`, is never reached by this door
        }

        // ---- end: the writes land ---------------------------------------------------------

        void _store_apply(_context_t *owner, const _state_operation_t *operations, uint32_t count)
        {
            for (uint32_t operation_index = 0; operation_index < count; operation_index++)
            {
                const _state_operation_t *operation = &operations[operation_index];
                _state_kind_t *kind = &owner->share->kinds.data[operation->kind - 1];
                _state_key_t key = {operation->id, operation->kind, 0};
                _state_entry_t *entry = map_get(&owner->share->store, key);
                // **The settle's second term, asked where the writes land**:
                // the store is not what it was - an entry made, its bytes other than they were,
                // or released - and the next frame's declaration reads it, so that frame is
                // asked for. Compared before the copy and never assumed: a component writes its
                // state every frame whether or not anything moved, and a write of the bytes that
                // are there is no change. One that writes other bytes every frame never rests,
                // and is the thing to find. **Not of a `frame` kind**: what one holds is the
                // frame's own memory, read only where input or the solve brings a frame anyway,
                // and a pointer into the frame arena is other bytes every frame by construction.
                bool settles = kind->lifetime != state_lifetime_t::frame;
                if (operation->value)
                {
                    bool changed = !entry;
                    if (!entry)
                    {
                        void *data = _slab_take(owner, kind);
                        if (data)
                        {
                            entry = map_set(&owner->share->store, key, _state_entry_t{.data = data, .kind = operation->kind, .frame = owner->frame, .owner = owner->context_id});
                            if (!entry)
                            {
                                _slab_give(kind, data);
                            }
                        }
                        if (!entry)
                        {
                            // One write lost, said, and the rest land: the entry is not made, so the next
                            // frame reads what it would have read with no write, and writes again.
                            set_error("ui: the room for a stored %s was refused: its write is lost", kind->name);
                            _release(kind, operation->value); // the copy owns what it holds, as a dropped entry does: given to the hook
                            continue;
                        }
                    }
                    else
                    {
                        changed = memcmp(entry->data, operation->value, kind->size) != 0;
                    }
                    memcpy(entry->data, operation->value, kind->size);
                    // A `frame` kind is the writer's own word to its next frame - a pointer into its
                    // frame's memory - so it is the writer's, whoever had it; any other kind is the
                    // one whose frame declares its id, and a write changes no hands.
                    if (!settles)
                    {
                        entry->owner = owner->context_id;
                        entry->marked = false;
                    }
                    if (!settles)
                    {
                        entry->frame = owner->frame; // a `frame` kind's word is to the frame after the one that wrote it: nothing else stamps one
                    }
                    if (changed && settles)
                    {
                        _frame_ask(owner, 0.0f, FRAME_ASKED_LANDED, kind->asker_write);
                    }
                }
                else if (entry)
                {
                    _release(kind, entry->data);
                    _slab_give(kind, entry->data);
                    map_remove(&owner->share->store, key);
                    if (settles)
                    {
                        _frame_ask(owner, 0.0f, FRAME_ASKED_LANDED, kind->asker_write);
                    }
                }
            }
        }

        // **A context sweeps the entries it owns**. Every entry whose id it
        // declared this frame is its own from now - an entry changing hands at the end of the frame
        // of the context that declares it, which is a panel arriving in another window; a `frame`
        // entry it did not write this frame is gone, this frame
        // having been the one after it - its pointer is into the memory of a frame whose arena the
        // next `begin` takes back; and a `while_declared` entry it owns and did not declare is
        // released - the field it belonged to is gone. **In a share group, not at once**: a panel
        // moved in one window's frame is declared by the other only after this `end` has run, so
        // such an entry is marked, and goes at this context's first `end` after every other member
        // has ended a frame since, none of them declaring it.
        void _store_sweep(_context_t *owner, _builder_t *builder, const _id_set_t *declared)
        {
            _share_t *share = owner->share;
            uint64_t now = ++share->ends;
            bool grouped = _grouped(owner);
            uint64_t round = grouped ? _round_floor(owner) : 0; // the oldest end of the others: a mark older than it has seen a whole round
            // **A refused frame releases nothing it did not declare**: what a refusal kept it from declaring -
            // a component's rows, a section's fields - is kept, and a frame refused nothing releases it as before.
            bool refused = _frame_refused(builder);
            bool asked = false;
            for (uint32_t slot = 0; map_next(&share->store, &slot); slot++)
            {
                _state_key_t key = share->store.keys[slot];
                _state_entry_t *entry = &share->store.values[slot];
                const _state_kind_t *kind = &share->kinds.data[key.kind - 1];
                if (kind->lifetime == state_lifetime_t::frame)
                {
                    // No element need carry its id, and its going is no reason for a frame: what
                    // it held was read by the frame it was kept for, or by nothing.
                    if (entry->owner == owner->context_id && entry->frame != owner->frame)
                    {
                        _store_drop(owner, key);
                    }
                    continue;
                }
                if (_id_set_has(declared, key.id))
                {
                    if (entry->owner != owner->context_id)
                    {
                        // **Declared by two windows**: what another member took from this one in
                        // this very round - since this context's last end - is declared here again.
                        // A panel that moved does not come back within a round, a move back being a
                        // new drag; one id declared by two windows at once changes hands at every
                        // end. Said where it comes back, which is the frame that declares it twice -
                        // and never of an entry its owner has stopped declaring (marked): that one
                        // is on its way, whatever the order the two windows ran in.
                        if (grouped && !entry->marked && entry->taken_from == owner->context_id && entry->taken_at > owner->last_end)
                        {
                            uint32_t element = _id_set_find(declared, key.id);
                            _diagnose(builder, diagnostic_kind_t::duplicate_id, element,
                                      "id %llu (state \"%s\") is declared by two windows of a share group: an id is a window's own, and a thing in several windows at once is two things",
                                      (unsigned long long)key.id, kind->name);
                        }
                        entry->taken_from = entry->owner;
                        entry->taken_at = now;
                        entry->owner = owner->context_id;
                    }
                    entry->declared = true;
                    entry->marked = false;
                    if (key.kind == owner->scroll_kind.value)
                    {
                        // Asked of the element that declared it, at every end: whether its offset
                        // is the store's to keep or its owner's (box_t::scroll_while_declared).
                        uint32_t element = _id_set_find(declared, key.id);
                        uint32_t box = element ? builder->elements.data[element].box : 0;
                        entry->lapses = box && builder->boxes.data[box].scroll_while_declared;
                    }
                    continue;
                }
                bool lapses = kind->lifetime == state_lifetime_t::while_declared || entry->lapses;
                if (entry->owner != owner->context_id || !lapses || refused)
                {
                    continue;
                }
                if (grouped && !entry->marked)
                {
                    entry->marked = true;
                    entry->marked_at = now;
                    if (!asked)
                    {
                        // **A mark asks for the frame its drop may come in**, as a drop asks for the
                        // frame that reads the store without it: so an entry is not kept by a
                        // context at rest. Once - an end that keeps it for the others asks nothing.
                        _frame_ask(owner, 0.0f, FRAME_ASKED_LANDED, kind->asker_sweep);
                        asked = true;
                    }
                    continue;
                }
                if (grouped && entry->marked_at >= round)
                {
                    continue; // a member has not ended a frame since the mark, and may yet declare it
                }
                // **No context of the group ever declared its id**: an orphan, which is not the
                // same thing as an element that went away - and telling the two apart is the whole
                // value of this. A component computes an id with `id()` or `child_id()` and writes
                // state under it; `ui::id` folds the scope it is called in, so an id asked for in
                // the wrong scope names no element, the entry is created and swept, for ever, and
                // **nothing reports it**. Four bugs had that one cause and no two
                // of their symptoms looked alike: a scroll position that would not stick, a gesture
                // that vanished between the press and the drag, a tally that flickered once a
                // frame, and a text buffer handed back after its release hook had freed it -
                // garbage of the right length. That is the profile of a thing to be diagnosed
                // rather than remembered. A flag set at the first declaration and not a frame's
                // stamp: in a group an entry outlives the frame it was made in
                // by a round, and a stamp read "made this frame" of no orphan there.
                if (!entry->declared)
                {
                    _diagnose(builder, diagnostic_kind_t::state_orphan_id, 0,
                              "state \"%s\" written under id %llu, which no element declared: `id()` folds the scope it is called in",
                              kind->name, (unsigned long long)key.id);
                }
                _store_drop(owner, key);
                // An entry gone with its element: the next declaration reads a store without it.
                // The store's own word of it, said where the store changes - the frame is brought
                // by another asker as well today (an id no longer declared is an element gone,
                // which the solved tree's fold sees; an entry made and swept in one frame was
                // asked for as it was made), and that is a fact about those two and not about this.
                _frame_ask(owner, 0.0f, FRAME_ASKED_LANDED, kind->asker_sweep);
            }
            owner->last_end = now;
        }

        void _store_hand_over(_context_t *from, _context_t *to)
        {
            _share_t *share = from->share;
            if (!to)
            {
                return; // the group's last member: it frees the store, every hook once
            }
            bool asked = false;
            for (uint32_t slot = 0; map_next(&share->store, &slot); slot++)
            {
                _state_key_t key = share->store.keys[slot];
                _state_entry_t *entry = &share->store.values[slot];
                if (entry->owner != from->context_id)
                {
                    continue;
                }
                const _state_kind_t *kind = &share->kinds.data[key.kind - 1];
                if (kind->lifetime == state_lifetime_t::frame)
                {
                    _store_drop(from, key); // its word was to its own next frame, and there is none
                    continue;
                }
                entry->owner = to->context_id;
                if (kind->lifetime == state_lifetime_t::while_declared || entry->lapses)
                {
                    entry->marked = true;
                    entry->marked_at = share->ends;
                    if (!asked)
                    {
                        _ask_between_frames(to, kind->asker_sweep);
                        asked = true;
                    }
                }
            }
        }
    } // namespace ui
} // namespace pyco
