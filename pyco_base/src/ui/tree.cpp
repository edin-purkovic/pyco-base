// tree.cpp - the ui core's foundation: contexts, builders, the linked
// element tree with its derived walks, path ids, the inherited scope, the two frame arenas,
// parts built on any thread and spliced on the main one, frame diagnostics. The declarations
// - boxes, spacers, virtual containers, floating roots, scroll tracks - record
// here and are solved in layout.cpp at end.

#include "internal.h"
#include <stdio.h> // snprintf, vsnprintf: diagnostic messages
#include <math.h>  // floorf: the frame's pixel size; isfinite: a zoom

namespace pyco
{
    namespace ui
    {
        static_assert(MAXIMUM_CONTEXTS <= HANDLE_MAXIMUM_CONTEXTS, "ui::MAXIMUM_CONTEXTS must fit HANDLE_CONTEXT_BITS: builders are handles stamped with their context");

        constexpr uint32_t ARENA_POOL_SIZE = 2 * MAXIMUM_SUBTREES_PER_FRAME; // a frame's parts plus the previous frame's spliced ones
        constexpr uint32_t BUILDER_POOL_SIZE = 1 + ARENA_POOL_SIZE;          // the frame's builder plus one per part arena: the frame's slot is always free
        constexpr uint32_t ROOT_INDEX = 1;
        constexpr uint32_t MINIMUM_ELEMENT_CAPACITY = 64;
        constexpr uint32_t MINIMUM_ID_SET_CAPACITY = 64;
        constexpr float32_t DEFAULT_ROOT_WIDTH = 1280.0f; // points, a context without a window
        constexpr float32_t DEFAULT_ROOT_HEIGHT = 720.0f;
        constexpr float32_t DEFAULT_SCROLLBAR_WIDTH = 12.0f; // points, until a theme is applied
        constexpr float32_t DEFAULT_FONT_SIZE = 15.0f;       // points, the em: what the imgui engine's 18 (ascent minus descent) drew Inter at

        // The registry - every context, and what is asked of all of them at once - the only static.
        // `fixed_clock` is a test's (`_fix_wall_clock`): what a context reads that would otherwise
        // read the wall clock, having neither an application's time nor a driven one; and
        // `wall_clock_frames` counts the frames that did read it, so a suite can say none did.
        struct _registry_t
        {
            pool_t<_context_t> contexts;
            bool fixed_clock;
            float64_t fixed_time;
            atomic_int64_t wall_clock_frames;
        };
        static _registry_t registry;

        void _fix_wall_clock(bool fixed, float64_t seconds)
        {
            registry.fixed_clock = fixed;
            registry.fixed_time = seconds;
        }

        int64_t _wall_clock_frames() { return atomic_load(&registry.wall_clock_frames); }

        // **The menu bar's question of the ui**: whether a context of `window` takes the Edit role -
        // asked of every context of the window, since each takes the role in its own place and its focused item is
        // whichever holds the keyboard. A window with no context of the ui's takes none.
        static bool _menu_role_taken(application::menu_role_t role, application::window_t window)
        {
            for (uint32_t slot = 0; registry.contexts.items && slot < registry.contexts.capacity; slot++)
            {
                const _context_t &state = registry.contexts.items[slot];
                if (state.active && handle_is_valid(window.handle) && handle_equals(state.window.handle, window.handle) && _menu_role_takes(state.self, role))
                {
                    return true;
                }
            }
            return false;
        }

        _context_t *_context(context_t context)
        {
            if (!registry.contexts.items)
            {
                return nullptr;
            }
            return pool_get(&registry.contexts, context.handle);
        }

        // Any thread: the builder's context comes from the handle's context bits, then the
        // builder pool's generation gate says whether the handle is still live - a part already
        // spliced or dropped and a frame already ended are refused here, lock-free.
        _builder_t *_builder(builder_t builder)
        {
            uint32_t context_index = handle_context(builder.handle);
            if (!registry.contexts.items || context_index == 0 || context_index > registry.contexts.capacity)
            {
                return nullptr;
            }
            _context_t *state = &registry.contexts.items[context_index - 1];
            if (!state->active)
            {
                return nullptr;
            }
            return pool_get(&state->builders, builder.handle);
        }

        _builder_t *_live(builder_t handle, const char *function)
        {
            _builder_t *builder = _builder(handle);
            if (!builder)
            {
                set_error("ui: %s: invalid builder (the frame has ended, or the part was spliced or dropped)", function);
            }
            return builder;
        }

        // **Inside a box's `placed` call nothing is declared**: the call runs
        // once the frame is solved, and an element made then would have no solve to stand in -
        // nor would a box closed, which would pop the scope the call runs in. Every door that
        // declares or closes asks this rather than `_live`, and is refused while a call runs,
        // said once a frame. `open` is among them: a layer nests under the layers open where it is
        // opened, and the call stands in none. The doors that only ask - `id`, `scope`,
        // `element_result`, `interaction` - and what names its target by id and lands after the
        // emission - `close`, `drag_pick_up`, `drag_cancel`, `focus`, `write_state`,
        // `request_frame` - stay on `_live`.
        static void _refuse_placing(_builder_t *builder, const char *function)
        {
            if (!builder->placing_said)
            {
                builder->placing_said = true;
                const _element_t *element = &builder->elements.data[builder->placing];
                _diagnose(builder, diagnostic_kind_t::declared_after_placement, builder->placing, "%s inside the `%s` call of \"%s\", which runs %s: nothing declared there has a solve to stand in, so it is refused", function,
                          builder->placing_anchor ? "anchor" : "placed", element->name, builder->placing_anchor ? "inside the solve" : "once the frame is solved");
            }
        }

        _builder_t *_declaring(builder_t handle, const char *function)
        {
            _builder_t *builder = _live(handle, function);
            if (builder && builder->placing)
            {
                _refuse_placing(builder, function);
                return nullptr;
            }
            return builder;
        }

        // " (file:line)" for a diagnostic message, or nothing when the element recorded no source. Made at its length in
        // the builder's arena, beside the message it goes into: a source is a path of any length, and a
        // fixed buffer cut the suffix short of its line.
        static const char *_source_suffix(_builder_t *builder, source_t source)
        {
            if (!source.file)
            {
                return "";
            }
            return string_format(&builder->allocator, " (%s:%u)", source.file, source.line);
        }

        // ---- the id set -----------------------------------------------------------------
        // Ids are never 0, so 0 is the empty slot. Sized for twice the expected count and
        // kept under half full; a set that fills is rehashed into a fresh table in the arena.

        bool _id_set_init(_id_set_t *set, allocator_t *allocator, uint32_t expected)
        {
            uint32_t capacity = MINIMUM_ID_SET_CAPACITY;
            while (capacity < expected * 2)
            {
                capacity *= 2;
            }
            *set = {};
            uint64_t *slots = allocate_array<uint64_t>(allocator, capacity);
            uint32_t *indices = slots ? allocate_array<uint32_t>(allocator, capacity) : nullptr;
            if (!indices)
            {
                free(allocator, slots, sizeof(uint64_t) * capacity);
                return false;
            }
            set->slots = slots;
            set->indices = indices;
            set->capacity = capacity;
            return true;
        }

        uint32_t _id_set_find(const _id_set_t *set, uint64_t id)
        {
            if (!set->capacity || !id)
            {
                return 0;
            }
            uint32_t mask = set->capacity - 1;
            uint32_t slot = (uint32_t)hash_mix(id) & mask;
            for (;;)
            {
                uint64_t value = set->slots[slot];
                if (!value)
                {
                    return 0;
                }
                if (value == id)
                {
                    return set->indices[slot];
                }
                slot = (slot + 1) & mask;
            }
        }

        bool _id_set_has(const _id_set_t *set, uint64_t id)
        {
            return _id_set_find(set, id) != 0;
        }

        static bool _id_set_place(_id_set_t *set, uint64_t id, uint32_t index) // false when already present
        {
            uint32_t mask = set->capacity - 1;
            uint32_t slot = (uint32_t)hash_mix(id) & mask;
            for (;;)
            {
                uint64_t value = set->slots[slot];
                if (!value)
                {
                    set->slots[slot] = id;
                    set->indices[slot] = index;
                    set->count++;
                    return true;
                }
                if (value == id)
                {
                    return false;
                }
                slot = (slot + 1) & mask;
            }
        }

        bool _id_set_reserve(_id_set_t *set, allocator_t *allocator, uint32_t more)
        {
            if ((set->count + more) * 2 <= set->capacity)
            {
                return true;
            }
            _id_set_t grown = {};
            if (!_id_set_init(&grown, allocator, maximum(set->count + more, set->capacity))) // at least twice the old capacity
            {
                return false;
            }
            for (uint32_t slot = 0; slot < set->capacity; slot++)
            {
                if (set->slots[slot])
                {
                    _id_set_place(&grown, set->slots[slot], set->indices[slot]);
                }
            }
            *set = grown;
            return true;
        }

        _id_insert_t _id_set_insert(_id_set_t *set, allocator_t *allocator, uint64_t id, uint32_t index)
        {
            if (!_id_set_reserve(set, allocator, 1))
            {
                return _id_insert_t::refused;
            }
            return _id_set_place(set, id, index) ? _id_insert_t::placed : _id_insert_t::present;
        }

        // ---- diagnostics ----------------------------------------------------------------

        // The message is made at its length in the builder's arena: its words come after names and a source of
        // any length, and a fixed buffer once cut them off - "was never spliced" lost behind a long path.
        void _diagnose(_builder_t *builder, diagnostic_kind_t kind, uint32_t element, const char *format, ...)
        {
            va_list arguments;
            va_start(arguments, format);
            char *message = string_format_variadic(&builder->allocator, format, arguments);
            va_end(arguments);
            if (!message || !list_push(&builder->diagnostics, {kind, {element}, message}))
            {
                _abandon(builder, "a frame's diagnostic"); // a frame is whole or abandoned, its diagnostics with it
            }
        }

        // The public door on to that, for a component. It records against no element, because a
        // component's own problems are about what it was *asked for* - a freeze and a split on one
        // axis, two merges over one cell - rather than about an element of its tree, and pointing
        // the inspector at one of the component's own boxes would say less than nothing.
        void diagnose(builder_t builder, diagnostic_kind_t kind, const char *message)
        {
            _builder_t *state = _builder(builder);
            if (!state || !message)
            {
                return;
            }
            _diagnose(state, kind, 0, "%s", message);
        }

        // Logged through set_error once per kind and element name, the first frame it appears
        // in; the frame's own list keeps every occurrence for the inspector.
        static void _log_diagnostics(_context_t *state, _builder_t *builder)
        {
            for (uint32_t diagnostic_index = 0; diagnostic_index < builder->diagnostics.length; diagnostic_index++)
            {
                const diagnostic_t *diagnostic = &builder->diagnostics.data[diagnostic_index];
                const char *name = "frame";
                if (diagnostic->element.index)
                {
                    name = builder->elements.data[diagnostic->element.index].name;
                }
                else if (diagnostic->kind == diagnostic_kind_t::unspliced)
                {
                    name = "part";
                }
                uint64_t key = hash_combine(pyco::hash_key((uint32_t)diagnostic->kind), hash_text(name)); // qualified: core's own hash_key overload (the store's key) hides pyco base's here
                if (map_get(&state->logged, key))
                {
                    continue;
                }
                map_set(&state->logged, key, state->frame);
                set_error("ui: frame %u: %s", state->frame, diagnostic->message);
            }
        }

        // ---- elements -------------------------------------------------------------------

        const char *_copy_text(_builder_t *builder, const char *text)
        {
            size_t length = strlen(text);
            char *copy = (char *)arena_allocate(builder->arena, length + 1, 1);
            if (!copy)
            {
                _abandon(builder, "a name"); // a frame whose names are not had is not published, so an empty one is never read
                return "";
            }
            memcpy(copy, text, length + 1);
            return copy;
        }

        const char *_box_name(_builder_t *builder, const box_t &box)
        {
            return box.id ? _copy_text(builder, box.id) : "box";
        }

        static const char *_opener_name(_open_kind_t kind)
        {
            switch (kind)
            {
            case _open_kind_t::forced_state:
                return "push_forced_state";
            case _open_kind_t::control_size:
                return "push_control_size";
            case _open_kind_t::root:
                return "begin";
            case _open_kind_t::box:
            default:
                return "begin_box";
            }
        }

        // The builder's root: element 1, the seed of every id below it (the context's own for the
        // frame - 0 in a context in no group - the mount id for a part) and the base scope. The
        // frame's root is anonymous whatever its seed: what reads an id of the
        // root - the inspector's anchor, `element_result` - reads 0 in every context.
        static void _declare_root(_builder_t *builder, uint64_t id, uint64_t seed, const char *name, uint32_t flags, source_t source, const scope_t &base)
        {
            // Every room it writes, asked first: refused, the builder begins abandoned with no root, and the
            // ids of what it is then given fold `seed`, the root's own. The open list's is the root's and one more:
            // the solve writes its open records - a virtual container's, an anchored box's, a placed
            // call's - over the root, one at a time, into this room, and a list never gives room back.
            if (builder->abandoned || !list_reserve_more(&builder->scopes, 1) || !list_reserve_more(&builder->elements, 1) ||
                !list_reserve_more(&builder->roots, 1) || !list_reserve_more(&builder->root_layers, 1) ||
                !list_reserve_more(&builder->open, 2) || (id && _id_set_insert(&builder->ids, &builder->allocator, id, builder->elements.length) == _id_insert_t::refused))
            {
                _abandon(builder, "a builder's root");
                builder->abandoned_base = seed;
                return;
            }
            list_push_reserved(&builder->scopes) = base;
            uint32_t index = builder->elements.length;
            _element_t *element = &list_push_reserved(&builder->elements);
            element->root = index;
            element->id = id;
            element->flags = flags;
            element->name = name;
            element->source = source;
            element->scale = builder->scale * _zoom_read(base.zoom); // a part begun inside a zoom is solved at it
            list_push_reserved(&builder->roots) = index;
            list_push_reserved(&builder->root_layers) = {index, 0, layer_kind_t::popup, 0};
            list_push_reserved(&builder->open) = {index, seed, 0, _open_kind_t::root};
            // A builder's own root is `last` until something is declared - "nothing yet" said
            // as an element rather than as 0, for the frame and for a part alike. It is the
            // splice that decides what a part leaves the *frame's* `last` at, and it does not
            // take the part's root: see splice.
            builder->last = index;
        }

        // The one place an element is made: appended, linked under the innermost open
        // container (or registered as a root of its own), named, given its id from the open
        // chain's seed and the scope it inherits - and, when it sets a scope property, a
        // derived scope its children get. Its box is copied into the builder's box array (a
        // transform along with it), so the solver reads records, never the caller's memory. A
        // container is pushed on the open chain until its end; a leaf is closed at once.
        uint32_t _declare(_builder_t *builder, const box_t &box, uint32_t flags, const char *name, source_t source, const scope_t *scope_override, _open_kind_t kind, bool container, uint64_t explicit_id)
        {
            // Its id first, from the seed it folds - the shadow chain's once the frame is abandoned - so a declaration that is
            // not made still says what its children's ids fold.
            uint64_t parent_seed = _seed_now(builder);
            bool named = false;
            // A floating layer's root is named after its layer, exactly, wherever it is declared.
            uint64_t value = _box_id(explicit_id ? explicit_id : parent_seed, box.id, box.key, &named);
            if (explicit_id)
            {
                named = true;
                value = value ? value : explicit_id;
            }
            else if (box.id_root)
            {
                named = true; // its own id whatever the path: `id` and `key` only name it
                value = box.id_root;
            }
            if (builder->abandoned)
            {
                if (container)
                {
                    _abandoned_open(builder, named ? value : parent_seed);
                }
                return 0;
            }
            _open_t parent_open = *list_last(&builder->open); // by value: the pushes below may move the lists
            uint32_t index = builder->elements.length;
            bool floating = (flags & ELEMENT_FLOATING_ROOT) != 0;
            bool scope_only = (flags & ELEMENT_SCOPE_ONLY) != 0;
            bool derives = scope_override || box.disabled || box.forced_state != control_state_t::automatic || box.control_size != control_size_t::normal || box.joined ||
                           builder->scopes.data[parent_open.scope].joined || _style_sets_scope(box.style) || box.zoom != 0.0f || (floating && builder->scopes.data[parent_open.scope].zoom != 0.0f);
            // **Every room it writes, asked before the first write**: refused, the frame is abandoned - nothing of
            // it is solved, so what was had is never read - and a container's seed goes on the shadow chain.
            transform_t *transform = !scope_only && box.transform ? allocate_struct<transform_t>(&builder->allocator) : nullptr;
            bool had = list_reserve(&builder->elements, index + 1) && (scope_only || list_reserve_more(&builder->boxes, 1)) && (scope_only || !box.transform || transform) &&
                       (!floating || (list_reserve_more(&builder->roots, 1) && list_reserve_more(&builder->root_layers, 1))) &&
                       (!derives || list_reserve_more(&builder->scopes, 1)) && (scope_only || !box.placed.draw || list_reserve_more(&builder->placed, 1)) &&
                       (scope_only || !box.anchor.function || list_reserve_more(&builder->anchors, 1)) && (!container || list_reserve_more(&builder->open, 1));
            _id_insert_t inserted = had && named ? _id_set_insert(&builder->ids, &builder->allocator, value, index) : _id_insert_t::placed;
            if (!had || inserted == _id_insert_t::refused)
            {
                _abandon(builder, "an element");
                if (container)
                {
                    _abandoned_open(builder, named ? value : parent_seed);
                }
                return 0;
            }
            _element_t *element = &list_push_reserved(&builder->elements);
            _element_t *parent = &builder->elements.data[parent_open.element];

            element->parent = parent_open.element;
            element->depth = floating ? 0 : parent->depth + 1;
            element->root = floating ? index : parent->root;
            element->flags = flags | (box.no_hit ? ELEMENT_NO_HIT : 0u);
            element->scope = parent_open.scope;
            element->name = name;
            element->source = box.source.file ? box.source : source;

            if (!scope_only)
            {
                element->box = builder->boxes.length;
                box_t *record = &list_push_reserved(&builder->boxes);
                *record = box;
                if (box.transform)
                {
                    *transform = *box.transform;
                    record->transform = transform;
                    element->flags |= ELEMENT_TRANSFORM_ROOT;
                }
            }

            element->id = named ? value : 0;
            if (inserted == _id_insert_t::present)
            {
                _diagnose(builder, diagnostic_kind_t::duplicate_id, index, "duplicate id \"%s\" under \"%s\"%s", name, parent->name, _source_suffix(builder, element->source));
            }

            if (floating)
            {
                list_push_reserved(&builder->roots) = index;
                list_push_reserved(&builder->root_layers) = {index, 0, layer_kind_t::popup, 0}; // begin_floating names the layer it belongs to
            }
            else if (parent->last_child)
            {
                builder->elements.data[parent->last_child].next_sibling = index;
                parent->last_child = index;
            }
            else
            {
                parent->first_child = index;
                parent->last_child = index;
            }

            uint32_t child_scope = parent_open.scope;
            if (box.zoom != 0.0f && _zoom_read(box.zoom) != box.zoom)
            {
                _diagnose(builder, diagnostic_kind_t::invalid_zoom, index, "\"%s\"%s: a zoom of %g is no zoom; read as 1", name, _source_suffix(builder, element->source), (float64_t)box.zoom);
            }
            // A run's flag reaches its segments and nothing further: a box inside a run that
            // does not say `joined` derives a scope of its own to clear it, so a popup opened
            // from a segment - whose scope is the scope of the element that declared it - is
            // not full of squared-off fields. That is the one scope field a box clears by not
            // setting it, which is why it is asked about here rather than folded blindly.
            // **A layer is the window's**: a floating root opened inside a zoom derives one to
            // begin the zoom again at 1 - its own `zoom`, where it says one, is still its own.
            if (derives)
            {
                scope_t derived = builder->scopes.data[parent_open.scope];
                if (scope_override)
                {
                    derived = *scope_override;
                }
                else
                {
                    derived = _own_scope(derived, &box);
                    if (box.control_size != control_size_t::normal)
                    {
                        derived.control_size = box.control_size;
                    }
                    derived.joined = box.joined;
                    if (floating)
                    {
                        derived.zoom = 0.0f;
                    }
                    if (box.zoom != 0.0f)
                    {
                        derived.zoom = _zoom_read(derived.zoom) * _zoom_read(box.zoom); // outer first: the product a reference context is set to
                    }

                    // **The one door a style's size is said at**: every box's, a text's own included - `text`
                    // declares its element with its style - once per element, naming the field that is no size.
                    if (!_fold_style(&derived, box.style))
                    {
                        bool font = box.style.font_size.set && !_size_valid(box.style.font_size);
                        bool icon = box.style.icon_size.set && !_size_valid(box.style.icon_size);
                        float64_t refused = font ? (float64_t)box.style.font_size.value : (float64_t)box.style.icon_size.value;
                        _diagnose(builder, diagnostic_kind_t::invalid_size, index, "\"%s\"%s: %s of %g is no size; the inherited size stands", name, _source_suffix(builder, element->source),
                                  font && icon ? "a font size and an icon size" : (font ? "a font size" : "an icon size"), refused);
                    }
                }
                child_scope = builder->scopes.length;
                list_push_reserved(&builder->scopes) = derived;
            }
            // The one expression: the context's scale times the zoom of the element's own scope,
            // which is the one its children inherit - so a zoom box is at its own zoom, as CSS's
            // `zoom` is, and is exactly the root of a context at that scale.
            builder->elements.data[index].scale = builder->scale * _zoom_read(builder->scopes.data[child_scope].zoom);
            if (!(flags & ELEMENT_SCOPE_ONLY) && box.placed.draw)
            {
                // Called once the frame is solved, in the scope its children have (_run_placed).
                list_push_reserved(&builder->placed) = {index, named ? value : parent_open.seed, child_scope};
            }
            if (!(flags & ELEMENT_SCOPE_ONLY) && box.anchor.function)
            {
                // Placed by its function in the solve, called in the scope its children have
                // (layout.cpp, _run_anchors) - an absolute box's alone: one in a flow has its place
                // from its siblings, and the anchor is nothing on it.
                if (box.position != position_t::absolute)
                {
                    _diagnose(builder, diagnostic_kind_t::anchor_not_absolute, index, "\"%s\"%s: an anchor on a box in its parent's flow is nothing; an anchored box is absolute", name,
                              _source_suffix(builder, element->source));
                }
                else
                {
                    list_push_reserved(&builder->anchors) = {index, named ? value : parent_open.seed, child_scope};
                    if (box.motion.enabled)
                    {
                        _diagnose(builder, diagnostic_kind_t::invalid_anchor, index, "\"%s\"%s: motion on an anchored box is nothing - its place is its function's every frame", name,
                                  _source_suffix(builder, element->source));
                    }
                }
            }

            if (!(flags & ELEMENT_SCOPE_ONLY) && box.collapse_with_parent)
            {
                // Its parent in the layout: the nearest ancestor that is more than a scope, as the
                // solve's own `layout_parent` is.
                uint32_t holder = parent_open.element;
                while (holder && (builder->elements.data[holder].flags & ELEMENT_SCOPE_ONLY))
                {
                    holder = builder->elements.data[holder].parent;
                }
                uint32_t holder_box = builder->elements.data[holder].box;
                bool pooled = box.collapse && !floating && box.position != position_t::absolute && holder_box && builder->boxes.data[holder_box].collapse;
                if (!pooled)
                {
                    _diagnose(builder, diagnostic_kind_t::collapse_with_parent_alone, index, "\"%s\"%s: collapse_with_parent where it or its parent does not collapse, or out of the flow, folds with nothing", name,
                              _source_suffix(builder, builder->elements.data[index].source));
                }
            }

            // Neither a floating root nor a scope element is ever `last`. `last` answers "the
            // element before this one" - what a tooltip, a popup and a context menu anchor to -
            // and a layer is a separate tree while a scope push has no box at all. Without this
            // a control that declares its own tooltip (every toolbar control, and any button
            // given one) leaves that tooltip as `last`, so the popup the very same click opens
            // is anchored to it; and a control wrapped in push_forced_state / pop_forced_state
            // would be lost behind the scope's own element. See _last_after_closing for the
            // other half of the rule.
            uint32_t previous_last = builder->last;
            if (!floating && !(flags & ELEMENT_SCOPE_ONLY))
            {
                builder->last = index;
            }
            if (container)
            {
                list_push_reserved(&builder->open) = {index, named ? value : parent_open.seed, child_scope, kind, previous_last};
            }
            return index;
        }

        // What closing an element leaves `last` at. A floating root puts back what `last` was
        // before it opened - a layer is a separate tree, and neither it nor anything inside it
        // is the element before the next one. A scope element leaves `last` alone: it has no
        // box, so it is neither the element before the next one nor a boundary - the control
        // declared inside a push_forced_state / pop_forced_state pair still is. Everything else
        // becomes `last` itself.
        static uint32_t _last_after_closing(const _builder_t *builder, const _open_t &open)
        {
            uint32_t flags = builder->elements.data[open.element].flags;
            if (flags & ELEMENT_FLOATING_ROOT)
            {
                return open.last_before;
            }
            return (flags & ELEMENT_SCOPE_ONLY) ? builder->last : open.element;
        }

        // Closes the innermost open element. Nothing open, or an end that does not match its
        // begin (end_box on a pushed scope, a pop on a box), is an unbalanced diagnostic; the
        // element is closed either way so the tree stays consistent.
        static void _close(builder_t handle, _open_kind_t kind, const char *function)
        {
            _builder_t *builder = _declaring(handle, function);
            if (!builder)
            {
                return;
            }
            if (builder->abandoned)
            {
                _abandoned_close(builder); // the shadow's, or the real chain's past it
                return;
            }
            if (builder->open.length <= 1)
            {
                _diagnose(builder, diagnostic_kind_t::unbalanced, 0, "%s with nothing open", function);
                return;
            }
            _open_t top = *list_last(&builder->open);
            if (top.kind != kind)
            {
                const _element_t *element = &builder->elements.data[top.element];
                _diagnose(builder, diagnostic_kind_t::unbalanced, top.element, "%s closes \"%s\"%s, which %s opened", function, element->name, _source_suffix(builder, element->source), _opener_name(top.kind));
            }
            builder->last = _last_after_closing(builder, top);
            list_pop(&builder->open);
        }

        void _close_element(_builder_t *builder)
        {
            if (builder->abandoned)
            {
                _abandoned_close(builder); // latched while it was open: after the latch the shadow chain is the chain
                return;
            }
            PYCO_ASSERT(builder->open.length > 1);
            builder->last = _last_after_closing(builder, *list_last(&builder->open));
            list_pop(&builder->open);
        }

        // end / end_subtree: every element still open is a diagnostic naming it, then closed.
        static void _close_all(_builder_t *builder, const char *function)
        {
            while (builder->open.length > 1)
            {
                _open_t top = *list_last(&builder->open);
                const _element_t *element = &builder->elements.data[top.element];
                _diagnose(builder, diagnostic_kind_t::unbalanced, top.element, "\"%s\"%s was still open at %s; closed", element->name, _source_suffix(builder, element->source), function);
                builder->last = _last_after_closing(builder, top);
                list_pop(&builder->open);
            }
        }

        element_t _begin_element(builder_t handle, const box_t &box, uint32_t flags, const char *name, source_t source)
        {
            _builder_t *builder = _declaring(handle, "begin_element");
            if (!builder)
            {
                return {};
            }
            return {_declare(builder, box, flags, name, source, nullptr, _open_kind_t::box, true, 0)};
        }

        element_t _begin_floating(builder_t handle, const box_t &box, uint64_t anchor_id, vector2_t anchor_point, bool at_point, const placement_t &placement, const char *name, source_t source)
        {
            _builder_t *builder = _declaring(handle, "begin_floating");
            if (!builder)
            {
                return {};
            }
            uint32_t index = _declare(builder, box, ELEMENT_FLOATING_ROOT, name, source, nullptr, _open_kind_t::box, true, 0);
            if (!index)
            {
                return {}; // abandoned: its seed is on the shadow chain, which its end pops
            }
            if (!list_push(&builder->floatings, {index, anchor_id, anchor_point, placement, 0.0f, at_point}))
            {
                _abandon(builder, "a floating root's anchor");
            }
            return {index};
        }

        static bool _scrolls(overflow_t overflow, uint32_t axis)
        {
            if (overflow == overflow_t::scroll)
            {
                return true;
            }
            return axis == 0 ? overflow == overflow_t::scroll_x : overflow == overflow_t::scroll_y;
        }

        // The two tracks of a scroll container that asked for them, declared first so they are
        // its first children: absolute, sized and placed by the solver over the content box's
        // far edges. Every way of opening a container goes through this - `scrollbars` is a
        // field of box_t, so a container opened with begin_item (a text area, which is the
        // item that takes the keyboard and the container its lines scroll in) gets its thumbs
        // exactly as one opened with begin_box does.
        void _declare_tracks(_builder_t *builder, const box_t &box)
        {
            if (!box.scrollbars)
            {
                return;
            }
            if (_scrolls(box.overflow, 1))
            {
                _declare(builder, {.position = position_t::absolute}, ELEMENT_TRACK_Y, "track", {}, nullptr, _open_kind_t::box, false, 0);
            }
            if (_scrolls(box.overflow, 0))
            {
                _declare(builder, {.position = position_t::absolute}, ELEMENT_TRACK_X, "track", {}, nullptr, _open_kind_t::box, false, 0);
            }
        }

        element_t begin_box(builder_t handle, const box_t &box, source_t source)
        {
            _builder_t *builder = _declaring(handle, "begin_box");
            if (!builder)
            {
                return {};
            }
            uint32_t index = _declare(builder, box, 0, _box_name(builder, box), source, nullptr, _open_kind_t::box, true, 0);
            _declare_tracks(builder, box);
            return {index};
        }

        void end_box(builder_t handle)
        {
            _close(handle, _open_kind_t::box, "end_box");
        }

        element_t box(builder_t handle, const box_t &box, source_t source)
        {
            _builder_t *builder = _declaring(handle, "box");
            if (!builder)
            {
                return {};
            }
            return {_declare(builder, box, 0, _box_name(builder, box), source, nullptr, _open_kind_t::box, false, 0)};
        }

        // A text leaf: a box carrying the string (copied into the arena), the style it
        // resolved from the options and the scope - the face, the size in pixels, the paint -
        // and the glyph storage the measure pass shapes into: one glyph per codepoint plus
        // room for an ellipsis per line a truncation may need.
        // text_options_t::highlights onto the leaf: checked in order, cut to the text, each widened to the graphemes it
        // touches, and runs that then meet merged - so the emission asks only "is this byte lit". One walk of the
        // text's graphemes with a cursor over the spans; the copy is at most one range per span. Out of order or
        // overlapping: said, and the text drawn unlit. Its room refused: said, and drawn unlit.
        static void _text_highlights(_builder_t *builder, uint32_t element, _text_leaf_t *leaf, const text_options_t &options)
        {
            leaf->highlight = options.highlight.kind != paint_kind_t::unset ? options.highlight : solid(builder->theme->accent);
            if (!options.highlight_count)
            {
                return;
            }
            const pyco::text::match_span_t *spans = options.highlights;
            uint32_t count = options.highlight_count;
            bool ordered = spans != nullptr;
            for (uint32_t span_index = 0; ordered && span_index < count; span_index++)
            {
                ordered = spans[span_index].begin <= spans[span_index].end && (span_index == 0 || spans[span_index].begin >= spans[span_index - 1].end);
            }
            if (!ordered)
            {
                _diagnose(builder, diagnostic_kind_t::invalid_text_runs, element, "text: the %u highlights must be sorted by begin and must not overlap; the text is drawn unlit", count);
                return;
            }
            string_t text = leaf->text;
            uint32_t capacity = minimum(count, text.length);
            pyco::text::match_span_t *lit = capacity ? (pyco::text::match_span_t *)arena_allocate(builder->arena, sizeof(pyco::text::match_span_t) * capacity, alignof(pyco::text::match_span_t)) : nullptr;
            if (capacity && !lit)
            {
                set_error("ui: the room for a text's %u highlight(s) was refused: it is drawn unlit this frame", count);
                builder->refused++;
                return;
            }
            uint32_t written = 0;
            uint32_t span_index = 0;
            for (uint32_t begin = 0; begin < text.length && span_index < count;)
            {
                uint32_t end = pyco::text::next_grapheme(text, begin);
                while (span_index < count && (spans[span_index].end <= begin || spans[span_index].begin == spans[span_index].end))
                {
                    span_index++; // wholly behind this grapheme, or empty
                }
                if (span_index < count && spans[span_index].begin < end)
                {
                    if (written && lit[written - 1].end == begin)
                    {
                        lit[written - 1].end = end;
                    }
                    else if (written < capacity)
                    {
                        lit[written++] = {begin, end};
                    }
                }
                begin = end;
            }
            leaf->highlights = lit;
            leaf->highlight_count = written;
        }

        static element_t _text(builder_t handle, string_t value, const text_options_t &options, source_t source)
        {
            _builder_t *builder = _declaring(handle, "text");
            if (!builder)
            {
                return {};
            }
            _context_t *state = builder->state;
            box_t box = {};
            box.id = options.id;
            box.key = options.key;
            box.width = options.width;
            box.height = options.height;
            box.padding = options.padding;
            box.style = options.style;
            box.source = options.source;
            uint32_t index = builder->abandoned ? 0 : _declare(builder, box, 0, options.id ? _copy_text(builder, options.id) : "text", source, nullptr, _open_kind_t::box, false, 0);
            char *copy = index && list_reserve_more(&builder->texts, 1) ? (char *)arena_allocate(builder->arena, value.length + 1, 1) : nullptr;
            if (!copy)
            {
                return {(uint32_t)_abandon(builder, "a text")}; // its leaf and its copy, had before the leaf is the element's
            }
            _element_t *element = &builder->elements.data[index];
            const scope_t *scope = &builder->scopes.data[element->scope];

            uint32_t leaf_index = builder->texts.length;
            _text_leaf_t *leaf = &list_push_reserved(&builder->texts);
            leaf->element = index;
            if (value.length)
            {
                memcpy(copy, value.data, value.length);
            }
            copy[value.length] = 0;
            leaf->text = {copy, value.length};

            pyco::text::face_t face = handle_is_valid(options.style.face.handle) ? options.style.face : scope->face;
            if (!handle_is_valid(face.handle))
            {
                face = state->default_face;
            }
            length_t size = scope->font_size;
            if (options.style.font_size.set)
            {
                // A text's own size is read here, before the scope its element sits in: asked by the same
                // rule, and said once by the fold its element's declaration passed (above), not again.
                if (_size_valid(options.style.font_size))
                {
                    size = options.style.font_size;
                }
            }
            float32_t pixel_size = 0.0f;
            if (size.set)
            {
                pixel_size = size.device_pixels ? size.value : size.value * element->scale;
            }
            else
            {
                pixel_size = _default_font_size(*builder->theme) * element->scale;
            }
            leaf->style.face = face;
            PYCO_ASSERT(pixel_size > 0.0f); // every door a size comes in by asks it: the scope's fold, the text's own, the theme's
            leaf->style.pixel_size = pixel_size;
            leaf->paint = options.style.text.kind != paint_kind_t::unset ? options.style.text : (scope->text.kind != paint_kind_t::unset ? scope->text : solid(builder->theme->text));
            leaf->wrap = options.wrap;
            leaf->truncate = options.truncate;
            leaf->align = options.align;
            leaf->maximum_lines = options.maximum_lines;
            leaf->line_height = options.line_height;
            // Read here and used only at emission: the measure and height passes never see it, so
            // the layout is the whole string's at every fraction.
            leaf->reveal = options.reveal.set ? clamp(options.reveal.value, 0.0f, 1.0f) : 1.0f;
            leaf->reveal_fade = options.reveal_fade.set ? maximum(options.reveal_fade.value, 0.0f) : 0.0f;
            _text_highlights(builder, index, leaf, options); // read at emission only, as the reveal is
            uint32_t newlines = 0;
            for (uint32_t byte_index = 0; byte_index < value.length; byte_index++)
            {
                if (value.data[byte_index] == '\n')
                {
                    newlines++;
                }
            }
            leaf->glyph_capacity = pyco::text::_codepoint_count(value) + pyco::text::ELLIPSIS_GLYPHS * (1 + newlines);
            leaf->glyphs = allocate_array<pyco::text::glyph_t>(&builder->allocator, leaf->glyph_capacity);
            if (!leaf->glyphs)
            {
                set_error("ui: the room to shape a text of %u byte(s) was refused: it draws nothing this frame", value.length);
                builder->refused++;
                leaf->glyph_capacity = 0;
                leaf->refused = true; // never measured: an unmeasured leaf draws nothing, as one whose style has no face
            }
            element->text = leaf_index;
            return {index};
        }

        element_t text(builder_t handle, const char *value, const text_options_t &options, source_t source)
        {
            return _text(handle, string(value), options, source);
        }

        element_t text(builder_t handle, string_t value, const text_options_t &options, source_t source)
        {
            return _text(handle, value, options, source);
        }

        float32_t _zoom_read(float32_t zoom)
        {
            return zoom > 0.0f && isfinite(zoom) ? zoom : 1.0f;
        }

        // The scope a declaration inherits now: the innermost open container's, or - in a frame abandoned before its root -
        // the base one. An abandoned frame reads the real chain's, as its latch or a close past the shadow left it.
        const scope_t &_scope_now(const _builder_t *builder)
        {
            static const scope_t base = {};
            return builder->open.length ? builder->scopes.data[builder->open.data[builder->open.length - 1].scope] : base;
        }

        float32_t _open_scale(const _builder_t *builder) { return builder->scale * _zoom_read(_scope_now(builder).zoom); }

        vector2_t _scope_points(const _builder_t *builder, vector2_t pixels)
        {
            float32_t scale = _open_scale(builder);
            return {pixels.x / scale, pixels.y / scale};
        }

        // Times the open scope's zoom and never through its scale and back: outside a zoom this
        // is the point as it was handed, to the bit.
        vector2_t _window_points(const _builder_t *builder, vector2_t points)
        {
            float32_t zoom = _zoom_read(builder->scopes.data[builder->open.data[builder->open.length - 1].scope].zoom);
            return {points.x * zoom, points.y * zoom};
        }

        float32_t scale(builder_t handle)
        {
            _builder_t *builder = _builder(handle);
            return builder ? _open_scale(builder) : 1.0f;
        }

        application::window_t window(context_t handle)
        {
            _context_t *state = _context(handle);
            return state ? state->window : application::window_t{};
        }

        vector2_t frame_size(builder_t handle)
        {
            _builder_t *builder = _builder(handle);
            return builder ? builder->size : vector2_t{}; // the builder's copy, taken with the clock
        }

        float32_t font_size(builder_t handle)
        {
            _builder_t *builder = _builder(handle);
            if (!builder)
            {
                return 0.0f;
            }
            const scope_t *current = &_scope_now(builder);
            if (current->font_size.set)
            {
                return current->font_size.device_pixels ? current->font_size.value / _open_scale(builder) : current->font_size.value;
            }
            return _default_font_size(*builder->theme);
        }

        // What an icon with no size of its own is drawn at. Its own channel, and the text size
        // when nothing set one: an icon beside a word should match the word, and only a strip
        // that is all pictures has a reason to say otherwise.
        float32_t icon_size(builder_t handle)
        {
            _builder_t *builder = _builder(handle);
            if (!builder)
            {
                return 0.0f;
            }
            const scope_t *current = &_scope_now(builder);
            if (current->icon_size.set)
            {
                return current->icon_size.device_pixels ? current->icon_size.value / _open_scale(builder) : current->icon_size.value;
            }
            return font_size(handle);
        }

        pyco::text::face_t face(builder_t handle)
        {
            _builder_t *builder = _builder(handle);
            if (!builder)
            {
                return {};
            }
            const scope_t *current = &_scope_now(builder);
            return handle_is_valid(current->face.handle) ? current->face : builder->state->default_face;
        }

        pyco::text::face_t default_face(context_t handle)
        {
            _context_t *state = _context(handle);
            return state ? state->default_face : pyco::text::face_t{};
        }

        float32_t default_font_size(context_t handle)
        {
            _context_t *state = _context(handle);
            return state ? _default_font_size(state->theme) : 0.0f;
        }

        float32_t scrollbar_width(builder_t handle)
        {
            _builder_t *builder = _builder(handle);
            return builder ? builder->state->scrollbar_width : 0.0f;
        }

        element_t spacer(builder_t handle)
        {
            _builder_t *builder = _declaring(handle, "spacer");
            if (!builder)
            {
                return {};
            }
            box_t box = {};
            if (direction(builder->self) == direction_t::row)
            {
                box.width = grow();
            }
            else
            {
                box.height = grow();
            }
            return {_declare(builder, box, 0, "spacer", {}, nullptr, _open_kind_t::box, false, 0)};
        }

        element_t spacer(builder_t handle, float32_t points)
        {
            _builder_t *builder = _declaring(handle, "spacer");
            if (!builder)
            {
                return {};
            }
            box_t box = {};
            if (direction(builder->self) == direction_t::row)
            {
                box.width = fixed(points);
            }
            else
            {
                box.height = fixed(points);
            }
            return {_declare(builder, box, 0, "spacer", {}, nullptr, _open_kind_t::box, false, 0)};
        }

        element_t virtual_box(builder_t handle, const box_t &box, const virtual_t &content, source_t source)
        {
            _builder_t *builder = _declaring(handle, "virtual_box");
            if (!builder)
            {
                return {};
            }
            box_t record = box;
            if (!_scrolls(box.overflow, 0) || !_scrolls(box.overflow, 1))
            {
                record.overflow = overflow_t::scroll; // the whole content scrolls under the viewport on both axes
            }
            // Opened as a container for its tracks and closed at once: the content is declared
            // by the solver, under the seed and scope recorded here.
            uint32_t index = _declare(builder, record, ELEMENT_VIRTUAL, _box_name(builder, box), source, nullptr, _open_kind_t::box, true, 0);
            if (!index)
            {
                _abandoned_close(builder); // opened on the shadow chain and closed at once, as below
                return {};
            }
            _declare_tracks(builder, record);
            const _open_t *open = list_last(&builder->open);
            if (!list_push(&builder->virtuals, {index, content, open->seed, open->scope, false}))
            {
                _abandon(builder, "a virtual container");
            }
            _close_element(builder);
            return {index};
        }

        void push_forced_state(builder_t handle, control_state_t state)
        {
            _builder_t *builder = _declaring(handle, "push_forced_state");
            if (!builder)
            {
                return;
            }
            if (builder->abandoned)
            {
                _abandoned_open(builder, _seed_now(builder)); // a scope has no id: its children fold its parent's seed
                return;
            }
            scope_t derived = builder->scopes.data[list_last(&builder->open)->scope];
            derived.forced_state = state;
            _declare(builder, {}, ELEMENT_SCOPE_ONLY, "forced_state", {}, &derived, _open_kind_t::forced_state, true, 0);
        }

        void pop_forced_state(builder_t handle)
        {
            _close(handle, _open_kind_t::forced_state, "pop_forced_state");
        }

        void push_control_size(builder_t handle, control_size_t size)
        {
            _builder_t *builder = _declaring(handle, "push_control_size");
            if (!builder)
            {
                return;
            }
            if (builder->abandoned)
            {
                _abandoned_open(builder, _seed_now(builder));
                return;
            }
            scope_t derived = builder->scopes.data[list_last(&builder->open)->scope];
            derived.control_size = size;
            _declare(builder, {}, ELEMENT_SCOPE_ONLY, "control_size", {}, &derived, _open_kind_t::control_size, true, 0);
        }

        void pop_control_size(builder_t handle)
        {
            _close(handle, _open_kind_t::control_size, "pop_control_size");
        }

        // ---- ids, scope, positions ------------------------------------------------------

        uint64_t id(builder_t handle, const char *label)
        {
            _builder_t *builder = _live(handle, "id");
            if (!builder)
            {
                return 0;
            }
            return _seed_known(builder) ? hash_combine(_seed_now(builder), hash_text(label ? label : "")) : 0; // past ABANDONED_DEPTH no id is known
        }

        uint64_t id(builder_t handle, const char *label, uint64_t key)
        {
            _builder_t *builder = _live(handle, "id");
            if (!builder)
            {
                return 0;
            }
            bool named = false;
            return _seed_known(builder) ? _box_id(_seed_now(builder), label ? label : "", key, &named) : 0;
        }

        uint64_t id(builder_t handle, uint64_t key)
        {
            _builder_t *builder = _live(handle, "id");
            if (!builder)
            {
                return 0;
            }
            return _seed_known(builder) ? hash_combine(_seed_now(builder), pyco::hash_key(key)) : 0;
        }

        uint64_t id(builder_t handle, const void *pointer)
        {
            return id(handle, (uint64_t)(uintptr_t)pointer);
        }

        uint64_t child_id(uint64_t parent, const char *label, uint64_t key)
        {
            bool named = false;
            return _box_id(parent, label, key, &named);
        }

        uint64_t element_id(builder_t handle, element_t element)
        {
            _builder_t *builder = _live(handle, "element_id");
            if (!builder)
            {
                return 0;
            }
            // The same rule an id path follows: an anonymous box does not break it, so the id
            // an element is known by is its own, or the nearest named ancestor's. A popup
            // anchored to last(builder) after a control that ends in an anonymous box would
            // otherwise be anchored to nothing and placed at the window's origin.
            for (uint32_t index = element.index; index && index < builder->elements.length; index = builder->elements.data[index].parent)
            {
                if (builder->elements.data[index].id)
                {
                    return builder->elements.data[index].id;
                }
            }
            return 0;
        }

        uint64_t frame_seed(builder_t handle)
        {
            _builder_t *builder = _builder(handle);
            return builder ? builder->state->seed : 0;
        }

        uint64_t _box_id(uint64_t seed, const char *id, uint64_t key, bool *named)
        {
            uint64_t value = seed;
            *named = false;
            if (id)
            {
                value = hash_combine(value, hash_text(id));
                *named = true;
            }
            if (key)
            {
                value = hash_combine(value, pyco::hash_key(key));
                *named = true;
            }
            return *named ? value : 0;
        }

        scope_t _own_scope(const scope_t &inherited, const box_t *box)
        {
            scope_t own = inherited;
            if (box)
            {
                own.disabled = own.disabled || box->disabled;
                if (box->forced_state != control_state_t::automatic)
                {
                    own.forced_state = box->forced_state;
                }
            }
            return own;
        }

        scope_t scope(builder_t handle)
        {
            _builder_t *builder = _live(handle, "scope");
            if (!builder)
            {
                return {};
            }
            return _scope_now(builder);
        }

        element_t current(builder_t handle)
        {
            _builder_t *builder = _live(handle, "current");
            if (!builder || builder->abandoned)
            {
                return {}; // an abandoned frame declares nothing: its elements are no one's
            }
            return {list_last(&builder->open)->element};
        }

        element_t last(builder_t handle)
        {
            _builder_t *builder = _live(handle, "last");
            if (!builder || builder->abandoned)
            {
                return {};
            }
            return {builder->last};
        }

        direction_t direction(builder_t handle)
        {
            _builder_t *builder = _builder(handle);
            if (!builder)
            {
                return direction_t::column;
            }
            if (builder->abandoned || !builder->open.length)
            {
                return direction_t::column; // nothing is laid out in an abandoned frame
            }
            const _element_t *element = &builder->elements.data[list_last(&builder->open)->element];
            return element->box ? builder->boxes.data[element->box].direction : direction_t::column;
        }

        allocator_t *allocator(context_t handle)
        {
            _context_t *state = _context(handle);
            return state ? state->allocator : allocator_default();
        }

        context_t context(builder_t handle)
        {
            _builder_t *builder = _builder(handle);
            return builder ? builder->state->self : context_t{};
        }

        float64_t time(builder_t handle)
        {
            _builder_t *builder = _builder(handle);
            return builder ? builder->time : 0.0; // the builder's own copy: the frame's, or for a part begun between two frames the last frame's
        }

        bool window_focused(builder_t handle, float64_t *since)
        {
            _builder_t *builder = _builder(handle);
            if (since)
            {
                *since = builder ? builder->focused_since : 0.0;
            }
            return builder && builder->window_focused; // the builder's own copy, taken with the clock
        }

        const theme_t &theme(builder_t handle)
        {
            static const theme_t fallback = {}; // an invalid builder: the zero theme, never written
            // The builder's own (_builder_t::theme): the frame's, which begin applied before the
            // first declaration and nothing writes until the next begin, or a part's copy.
            _builder_t *builder = _builder(handle);
            return builder ? *builder->theme : fallback;
        }

        const char *format(builder_t handle, const char *text, ...)
        {
            _builder_t *builder = _builder(handle);
            if (!builder)
            {
                return nullptr;
            }
            va_list arguments;
            va_start(arguments, text);
            va_list measuring;
            va_copy(measuring, arguments);
            int32_t length = vsnprintf(nullptr, 0, text, measuring);
            va_end(measuring);
            if (length < 0)
            {
                va_end(arguments);
                return nullptr;
            }
            char *result = allocate_array<char>(&builder->allocator, (uint32_t)length + 1);
            if (result)
            {
                vsnprintf(result, (size_t)length + 1, text, arguments);
            }
            va_end(arguments);
            return result;
        }

        allocator_t *frame_allocator(builder_t handle)
        {
            _builder_t *builder = _builder(handle);
            return builder ? &builder->allocator : nullptr;
        }

        uint32_t _find_element(builder_t handle, uint64_t id)
        {
            _builder_t *builder = _builder(handle);
            return builder ? _id_set_find(&builder->ids, id) : 0;
        }

        // ---- builders -------------------------------------------------------------------

        // What a builder copies of its frame where it takes the frame's number: read under the
        // context's mutex by whoever begins it, and handed in.
        struct _builder_clock_t
        {
            float32_t scale;
            float64_t time;
            float32_t delta;
            float32_t motion_scale;
            bool window_focused;
            float64_t focused_since;
            vector2_t size;
        };

        // With the context's mutex held, or on the thread that writes them. The motion's scale is
        // the group's and is handed in by the caller, who reads it where it may: `begin` on the main
        // thread, which is the setter's; `begin_subtree` under the group's mutex, the setter's lock.
        static _builder_clock_t _builder_clock(const _context_t *state, float32_t motion_scale)
        {
            return {state->scale, state->time, state->delta, motion_scale, state->window_focused, state->focused_since, state->size};
        }

        // **A builder's slot is whole before anything but its taker can see it.** What says what
        // a slot *is* - whose it is, that it is a part, the frame it is for, the arena it took
        // and where it mounts - is written here, by whoever takes the slot and with the
        // context's mutex still held: `begin` scans every slot for parts that missed their
        // frame, under that mutex, and a part is begun on any thread. Written after the mutex
        // was let go, as it was, the scan read a slot being filled: a freed slot is zeroed, so
        // between "it is a part" and "it is for frame N" it was a part for frame 0 - older than
        // every frame - and was dropped, its arena reset and its handle released, under the
        // thread filling it. (Read and not shown: two adjacent statements wide.)
        static void _builder_identify(_builder_t *builder, _context_t *state, builder_t self, bool part, uint32_t frame, uint32_t arena_slot, uint64_t mount_id)
        {
            builder->state = state;
            builder->self = self;
            builder->part = part;
            builder->frame = frame;
            builder->arena_slot = arena_slot;
            builder->mount_id = mount_id;
        }

        static void _builder_init(_builder_t *builder, arena_t *arena, const _builder_clock_t &clock, const theme_t *theme, bool ahead, uint32_t element_capacity, uint32_t id_capacity, uint64_t root_seed)
        {
            builder->abandoned = false;
            builder->abandoned_what = nullptr;
            builder->abandoned_depth = 0;
            builder->last = 0;
            builder->abandoned_base = root_seed; // what an id folds if the frame is abandoned before its root is declared
            builder->arena = arena;              // its identity is in it already (_builder_identify)
            builder->allocator = arena_allocator(arena);
            builder->refused = 0;
            builder->text_refusals = pyco::text::_refusals(builder->state->text); // what a refusal met while it is built moves
            builder->scale = clock.scale;
            builder->time = clock.time;
            builder->delta = clock.delta;
            builder->motion_scale = clock.motion_scale;
            builder->window_focused = clock.window_focused;
            builder->focused_since = clock.focused_since;
            builder->size = clock.size;
            builder->theme = theme;
            builder->ahead = ahead;
            builder->ahead_said = false;
            builder->request = {};
            builder->request_at = {};
            list_init(&builder->elements, &builder->allocator, element_capacity);
            list_init(&builder->boxes, &builder->allocator, element_capacity);
            list_init(&builder->scopes, &builder->allocator, 8);
            list_init(&builder->open, &builder->allocator, 16);
            list_init(&builder->roots, &builder->allocator, 4);
            list_init(&builder->root_walks, &builder->allocator);
            list_init(&builder->virtuals, &builder->allocator);
            list_init(&builder->placed, &builder->allocator);
            list_init(&builder->anchors, &builder->allocator);
            builder->placing = 0;
            builder->placing_said = false;
            builder->placing_anchor = false;
            list_init(&builder->floatings, &builder->allocator);
            list_init(&builder->arrows, &builder->allocator);
            list_init(&builder->scrolls, &builder->allocator);
            list_init(&builder->texts, &builder->allocator, 16);
            list_init(&builder->items, &builder->allocator, 16);
            list_init(&builder->root_layers, &builder->allocator, 4);
            list_init(&builder->thumbs, &builder->allocator, 4);
            list_init(&builder->layer_operations, &builder->allocator);
            list_init(&builder->floating_asked, &builder->allocator);
            list_init(&builder->layer_stack, &builder->allocator, 4);
            list_init(&builder->operations, &builder->allocator);
            map_init(&builder->written, &builder->allocator);
            list_init(&builder->part_operations, &builder->allocator);
            list_init(&builder->diagnostics, &builder->allocator);
            // **Index 0 of each, "none"**, into room asked first: refused, the frame - or the part - begins
            // abandoned, and nothing reads a record 0 that is not there.
            if (list_reserve(&builder->elements, 1) && list_reserve(&builder->boxes, 1) && list_reserve(&builder->texts, 1) && list_reserve(&builder->items, 1) &&
                _id_set_init(&builder->ids, &builder->allocator, id_capacity))
            {
                list_push_reserved(&builder->elements); // index 0 = none
                list_push_reserved(&builder->boxes);    // index 0 = no box
                list_push_reserved(&builder->texts);    // index 0 = none
                list_push_reserved(&builder->items);    // index 0 = none
                _render_init(builder);
            }
            else
            {
                builder->ids = {};
                _abandon(builder, builder->part ? "a part's first records" : "a frame's first records");
            }
        }

        // The walks the solver and the renderer iterate, derived from the links in one pass
        // per root with no recursion: a preorder (every parent before its children, siblings
        // in declaration order, the builder's root's tree first, then each floating root's in
        // declaration order) and its reverse. root_walks records where each root's tree begins.
        // Its three rooms are had before anything is written: refused, the frame is abandoned and
        // the walks it had stand untouched.
        void _derive_walks(_builder_t *builder)
        {
            uint32_t count = builder->elements.length - 1;
            uint32_t *preorder = allocate_array<uint32_t>(&builder->allocator, count);
            uint32_t *reverse = allocate_array<uint32_t>(&builder->allocator, count);
            if (!preorder || !reverse || !list_reserve(&builder->root_walks, builder->roots.length + 1))
            {
                _abandon(builder, "the frame's walks");
                return;
            }
            const _element_t *elements = builder->elements.data;
            uint32_t written = 0;
            list_clear(&builder->root_walks);
            for (uint32_t root_index = 0; root_index < builder->roots.length; root_index++)
            {
                uint32_t root = builder->roots.data[root_index];
                list_push_reserved(&builder->root_walks) = written;
                uint32_t node = root;
                for (;;)
                {
                    PYCO_ASSERT(written < count);
                    preorder[written++] = node;
                    if (elements[node].first_child)
                    {
                        node = elements[node].first_child;
                        continue;
                    }
                    while (node != root && !elements[node].next_sibling)
                    {
                        node = elements[node].parent;
                    }
                    if (node == root)
                    {
                        break;
                    }
                    node = elements[node].next_sibling;
                }
            }
            list_push_reserved(&builder->root_walks) = written;
            PYCO_ASSERT(written == count);
            for (uint32_t position = 0; position < count; position++)
            {
                reverse[position] = preorder[count - 1 - position];
            }
            builder->preorder = preorder;
            builder->reverse = reverse;
            builder->walk_count = count;
        }

        // A part that was never spliced by the begin after its frame is dropped: a diagnostic
        // on the new frame naming it, its arena back in the pool, its handle dead.
        static void _drop_stale_parts(_context_t *state, _builder_t *frame)
        {
            lock(state->mutex); // the whole scan: a slot another thread is taking is read here whole or not at all (_builder_identify)
            for (uint32_t slot = 0; slot < state->builders.capacity; slot++)
            {
                _builder_t *part = &state->builders.items[slot];
                if (!part->part || !handle_is_valid(part->self.handle) || part->frame >= state->frame)
                {
                    continue;
                }
                _diagnose(frame, diagnostic_kind_t::unspliced, 0, "part with mount id %016llx%s, begun for frame %u, was never spliced and is dropped", (unsigned long long)part->mount_id, _source_suffix(frame, part->elements.data[ROOT_INDEX].source), part->frame);
                arena_reset(&state->arenas[part->arena_slot]);
                state->free_arenas[state->free_arena_count++] = part->arena_slot;
                pool_release(&state->builders, part->self.handle);
            }
            unlock(state->mutex);
        }

        // ---- when the context next needs a frame -------------------------

        void _frame_ask(_frame_request_t *request, float64_t by, uint32_t terms, const char *asker, source_t source)
        {
            if (!(by < (float64_t)INFINITY))
            {
                return; // a time of no end is nothing asked, and sets no term: "no later than never" is no request
            }
            if (!request->asked || by < request->by)
            {
                request->by = by;
                request->asker = asker;
                request->source = source;
            }
            request->asked = true;
            request->terms |= terms;
        }

        // A time past, a negative number and no number at all are "the next frame".
        static float64_t _frame_ahead(float32_t seconds) { return seconds > 0.0f ? (float64_t)seconds : 0.0; }

        // **A time asked by seconds from now is never late**: now plus the
        // seconds, rounded toward now where the sum rounded away from it. A time after the change
        // it stands for is a frame that changed unasked, which is the one thing the record may not
        // say; a time before it costs a frame that asks again for the hair, and breaks nothing. The
        // sum's own rounding is found exactly (two-sum), so this is the one place it is decided.
        // A change that is a time of the frame clock asks for that time (`_frame_ask_at`), and is
        // exact; this door is for "in about so long".
        static float64_t _frame_after(float64_t now, float64_t seconds)
        {
            float64_t by = now + seconds;
            float64_t back = by - now;
            float64_t error = (now - (by - back)) + (seconds - back);
            return error < 0.0 ? nextafter(by, -(float64_t)INFINITY) : by;
        }

        // **A builder's request is kept as seconds from its own frame, and is no time until it
        // is folded** - at `end` for the frame's builder and at `splice` for a part's, both on
        // the main thread and both from the time of the frame the builder is in. A part may be
        // built on a worker, and between two frames for the next: turned into a time here it
        // read the context's clock from that thread while `begin` may be writing it, and
        // counted "from this frame" from the frame before the one the part goes into.
        void _frame_ask(_builder_t *builder, float32_t seconds, uint32_t term, const char *asker, source_t source)
        {
            _frame_ask(&builder->request, _frame_ahead(seconds), term, asker, source);
        }

        void _frame_ask(_context_t *state, float32_t seconds, uint32_t term, const char *asker)
        {
            _frame_ask(&state->asking, _frame_after(state->time, _frame_ahead(seconds)), term, asker, {});
        }

        void _frame_ask_at(_builder_t *builder, float64_t time, uint32_t term, const char *asker, source_t source)
        {
            _frame_ask(&builder->request_at, time, term, asker, source);
        }

        void _frame_ask_at(_context_t *state, float64_t time, uint32_t term, const char *asker)
        {
            _frame_ask(&state->asking, time, term, asker, {});
        }

        void mark_refused(builder_t handle)
        {
            _builder_t *builder = _builder(handle);
            if (!builder)
            {
                set_error("ui: mark_refused: invalid builder (the frame has ended, or the part was spliced or dropped)");
                return;
            }
            builder->refused++; // a part's is folded into its frame's at the splice, as its text refusals are
        }

        void request_frame(builder_t handle, float32_t seconds, source_t source)
        {
            _builder_t *builder = _builder(handle);
            if (!builder)
            {
                set_error("ui: request_frame: invalid builder (the frame has ended, or the part was spliced or dropped)");
                return;
            }
            _frame_ask(builder, seconds, FRAME_ASKED_REQUEST, "request_frame", source);
        }

        void request_group_frame(builder_t handle, source_t source)
        {
            _builder_t *builder = _builder(handle);
            if (!builder)
            {
                set_error("ui: request_group_frame: invalid builder (the frame has ended, or the part was spliced or dropped)");
                return;
            }
            PYCO_ASSERT(is_main_thread()); // the other members' records are asked from outside their frames
            _frame_ask(builder, 0.0f, FRAME_ASKED_REQUEST, "request_group_frame", source);
            _group_ask(builder->state, "request_group_frame: another window of the group");
        }

        void request_frame_at(builder_t handle, float64_t time, source_t source)
        {
            _builder_t *builder = _builder(handle);
            if (!builder)
            {
                set_error("ui: request_frame_at: invalid builder (the frame has ended, or the part was spliced or dropped)");
                return;
            }
            _frame_ask_at(builder, time, FRAME_ASKED_REQUEST, "request_frame_at", source);
        }

        float32_t next_frame(context_t context)
        {
            const _context_t *state = _context(context);
            if (state && !_last_ended(state))
            {
                return 0.0f; // its first frame is owed: nothing of it has been drawn
            }
            if (!state || !state->asked.asked)
            {
                return INFINITY; // nothing asked: no frame is needed until something comes in
            }
            // **What turns the record into a wait rounds up**: a wait that ended
            // a hair short of the time asked would find nothing changed and be a frame spent asking
            // again. The record is what was asked, and what judges "was this frame asked for" reads
            // it (`_frame_asked`), never this float32.
            float64_t wait = maximum(state->asked.by - state->time, 0.0);
            float32_t answer = (float32_t)wait;
            return (float64_t)answer < wait ? nextafterf(answer, INFINITY) : answer;
        }

        const _frame_request_t *_frame_asked(context_t context, bool less_solved)
        {
            const _context_t *state = _context(context);
            return !state ? nullptr : (less_solved ? &state->asked_less_solved : &state->asked);
        }

        // **What the next resolve reads of a frame**, folded into one number as the frame ends:
        // the settle's third term is this against the frame before's. The solved tree - every
        // element's place in it, its id, its flags, its rectangle and clip and whether it is
        // hidden, with what the resolve reads of its box - the scroll containers as solved, the
        // thumbs a track's press is classified against, the roots' layers, and **every item's
        // record**, an item's options being read a frame late: a target declared, an item
        // disabled or a cursor changed under a still pointer is seen by the resolve of the frame
        // after, and with no frame after it the hover and the cursor stand a frame stale.
        //
        // **By field and never the arrays raw**: an element holds two pointers (its name and
        // where it was declared) and three indices into what is paint alone, and an item's
        // options hold eight more pointers, each into the frame's own arena - bytes that differ
        // every frame under the same tree. What a field points at is folded where the resolve
        // *reads* it - the chords, the pad's buttons, a drop target's formats, a source's, a hit polygon's points - and
        // left out where the resolve only calls it or hands it on: a provider, `user_data`, a
        // flavour's bytes, a drag's image. And nothing of the picture is in it: nothing reads
        // paint back, so a frame that only painted differently owes no frame after it - which is
        // what makes a clock that forgot to ask stop where anyone can see it, in its first frame.
        //
        // Packed a record at a time into a block and hashed a block at a time, the block's hash
        // the next one's seed: a field at a time through a hasher is a call a field.
        struct _fold_t
        {
            uint64_t value;
            uint32_t used;
            uint8_t block[4096];
        };

        static void _fold_bytes(_fold_t *fold, const void *data, uint32_t size)
        {
            PYCO_ASSERT(size <= sizeof(fold->block));
            if (fold->used + size > sizeof(fold->block))
            {
                fold->value = hash_wyhash_64(fold->block, fold->used, fold->value);
                fold->used = 0;
            }
            memcpy(fold->block + fold->used, data, size);
            fold->used += size;
        }

        template <typename T>
        static void _fold_value(_fold_t *fold, const T &value)
        {
            _fold_bytes(fold, &value, (uint32_t)sizeof(T)); // a scalar, or a struct of one type with no padding: never a struct whose padding would be read
        }

        static void _fold_text(_fold_t *fold, const char *text)
        {
            uint32_t length = text ? (uint32_t)strlen(text) : 0;
            _fold_value(fold, length);
            for (uint32_t offset = 0; offset < length;)
            {
                uint32_t run = minimum(length - offset, (uint32_t)sizeof(fold->block));
                _fold_bytes(fold, text + offset, run);
                offset += run;
            }
        }

        static uint64_t _fold_end(_fold_t *fold)
        {
            return hash_wyhash_64(fold->block, fold->used, fold->value);
        }

        static uint64_t _solved_fold(const _frame_t *frame)
        {
            _fold_t fold = {};
            _fold_value(&fold, frame->width);
            _fold_value(&fold, frame->height);
            _fold_value(&fold, frame->scale);
            _fold_value(&fold, frame->drag_seen);
            _fold_value(&fold, frame->element_count);
            for (uint32_t index = 1; index < frame->element_count; index++)
            {
                const _element_t *element = &frame->elements[index];
                // Left out, each for what it is: `render_local` and `text` index what is drawn,
                // `name` and `source` are pointers and the inspector's.
                _fold_value(&fold, element->parent);
                _fold_value(&fold, element->first_child);
                _fold_value(&fold, element->last_child);
                _fold_value(&fold, element->next_sibling);
                _fold_value(&fold, element->root);
                _fold_value(&fold, element->depth);
                _fold_value(&fold, element->id);
                _fold_value(&fold, element->flags);
                _fold_value(&fold, element->item);
                _fold_value(&fold, element->rectangle);
                _fold_value(&fold, element->clip);
                _fold_value(&fold, element->scale); // the scale its numbers were solved at, which the next frame reads them by
                _fold_value(&fold, (uint8_t)(element->hidden ? 1 : 0));
                // Of its box, what the resolve reads: whether it scrolls and how a notch moves
                // it, whether Tab stays inside it, and the transform a pointer is brought into
                // its space by. The rest of a box is what the solve was given, and is in the
                // rectangles above.
                const box_t *box = element->box && frame->boxes ? &frame->boxes[element->box] : nullptr;
                if (box)
                {
                    _fold_value(&fold, (uint32_t)box->overflow);
                    _fold_value(&fold, (uint8_t)((box->smooth_wheel ? 1 : 0) | (box->focus_scope ? 2 : 0) | (box->transform ? 4 : 0)));
                    if (box->transform)
                    {
                        _fold_value(&fold, box->transform->scale);
                        _fold_value(&fold, box->transform->translation);
                        _fold_value(&fold, box->transform->rotation);
                    }
                }
            }
            _fold_value(&fold, frame->scroll_count);
            for (uint32_t index = 0; index < frame->scroll_count; index++)
            {
                const _scroll_result_t *scroll = &frame->scrolls[index];
                _fold_value(&fold, scroll->element);
                _fold_bytes(&fold, scroll->content, sizeof(scroll->content));
                _fold_bytes(&fold, scroll->viewport, sizeof(scroll->viewport));
                _fold_bytes(&fold, scroll->offset, sizeof(scroll->offset));
                _fold_bytes(&fold, scroll->offset_points, sizeof(scroll->offset_points));
            }
            _fold_value(&fold, frame->thumb_count);
            for (uint32_t index = 0; index < frame->thumb_count; index++)
            {
                _fold_value(&fold, frame->thumbs[index].track);
                _fold_value(&fold, frame->thumbs[index].rectangle);
            }
            _fold_value(&fold, frame->root_layer_count);
            for (uint32_t index = 0; index < frame->root_layer_count; index++)
            {
                const _root_layer_t *root = &frame->root_layers[index];
                _fold_value(&fold, root->element);
                _fold_value(&fold, root->layer);
                _fold_value(&fold, (uint32_t)root->kind);
                _fold_value(&fold, root->layer_number);
                _fold_value(&fold, (uint8_t)((root->inspector ? 1 : 0) | (root->drag_image ? 2 : 0) | (root->inert ? 4 : 0)));
            }
            _fold_value(&fold, frame->item_count);
            for (uint32_t index = 1; index < frame->item_count; index++)
            {
                const _item_record_t *record = &frame->items[index];
                const item_options_t *options = &record->options;
                _fold_value(&fold, record->element);
                _fold_value(&fold, record->id);
                uint32_t bits = (record->disabled ? 1u << 0 : 0) | (options->focusable ? 1u << 1 : 0) | (options->tab_stop ? 1u << 2 : 0) | (options->no_activation_keys ? 1u << 3 : 0) |
                                (options->drag ? 1u << 4 : 0) | (options->drag_source ? 1u << 5 : 0) | (options->drop_target ? 1u << 6 : 0) | (options->drag_hover ? 1u << 7 : 0) |
                                (options->no_drop_highlight ? 1u << 8 : 0) | (options->edge_scroll ? 1u << 9 : 0) | (options->repeat ? 1u << 10 : 0) | (options->wheel ? 1u << 11 : 0) |
                                (options->wheel_overflow ? 1u << 12 : 0) | (options->wheel_notched ? 1u << 13 : 0) | (options->pinch ? 1u << 14 : 0) | (options->text_input ? 1u << 15 : 0) |
                                (options->type_ahead ? 1u << 16 : 0) | (options->relative_pointer ? 1u << 17 : 0) | (options->no_blur ? 1u << 18 : 0) | (options->no_focus_ring ? 1u << 19 : 0);
                _fold_value(&fold, bits);
                _fold_value(&fold, options->buttons);
                _fold_value(&fold, options->drag_threshold);
                _fold_value(&fold, options->drag_buttons);
                _fold_value(&fold, options->enclosed_buttons); // read by the press: whose a press inside the item is
                _fold_value(&fold, options->drop_onto);
                _fold_value(&fold, options->drop_highlight);
                _fold_value(&fold, options->wheel_modifiers);
                _fold_value(&fold, options->drag_target);
                _fold_value(&fold, (uint32_t)options->cursor);
                _fold_value(&fold, options->hit_outset); // read by the hit test: where the item lies over its parent's
                _fold_value(&fold, options->hit_polygon_count);
                for (uint32_t point_index = 0; point_index < options->hit_polygon_count; point_index++)
                {
                    _fold_value(&fold, options->hit_polygon[point_index]); // read by the hit test: where in its rectangle the item is
                }
                // `role` and `label` are accessibility's and no resolve reads them.
                _fold_value(&fold, options->key_count);
                for (uint32_t key_index = 0; key_index < options->key_count; key_index++)
                {
                    _fold_value(&fold, (uint32_t)options->keys[key_index].key);
                    _fold_value(&fold, options->keys[key_index].modifiers);
                }
                _fold_value(&fold, options->focus_key_count);
                for (uint32_t key_index = 0; key_index < options->focus_key_count; key_index++)
                {
                    _fold_value(&fold, (uint32_t)options->focus_keys[key_index].key);
                    _fold_value(&fold, options->focus_keys[key_index].modifiers);
                }
                _fold_value(&fold, options->hot_key_count);
                for (uint32_t key_index = 0; key_index < options->hot_key_count; key_index++)
                {
                    _fold_value(&fold, (uint32_t)options->hot_keys[key_index].key);
                    _fold_value(&fold, options->hot_keys[key_index].modifiers);
                }
                _fold_value(&fold, options->pad_button_count);
                for (uint32_t button_index = 0; button_index < options->pad_button_count; button_index++)
                {
                    _fold_value(&fold, (uint32_t)options->pad_buttons[button_index]);
                }
                if (options->drop_target)
                {
                    // read by the walk: the patterns, in their order, and what it performs
                    _fold_value(&fold, options->drop_target->operations);
                    _fold_value(&fold, options->drop_target->format_count);
                    for (uint32_t format_index = 0; format_index < options->drop_target->format_count; format_index++)
                    {
                        _fold_text(&fold, options->drop_target->formats[format_index]);
                    }
                }
                if (options->drag_source)
                {
                    // Read at the threshold: what it offers by name, what it allows and whether
                    // it takes its own back. Its flavours' bytes, its provider and what that is
                    // handed, and its image are copied or called then and compared by nothing.
                    const drag_source_t *source = options->drag_source;
                    _fold_value(&fold, source->operations);
                    _fold_value(&fold, (uint8_t)(source->put_back ? 1 : 0));
                    _fold_value(&fold, source->flavor_count);
                    for (uint32_t flavor_index = 0; flavor_index < source->flavor_count; flavor_index++)
                    {
                        _fold_text(&fold, source->flavors[flavor_index].mime_type);
                    }
                    _fold_value(&fold, source->format_count);
                    for (uint32_t format_index = 0; format_index < source->format_count; format_index++)
                    {
                        _fold_text(&fold, source->formats[format_index]);
                    }
                }
            }
            return _fold_end(&fold);
        }

        // **What the frame that just ended leaves**: when the next one is
        // needed with no input, and why. Everything that asks has asked by now - the steps of
        // `begin` and the resolve's own clocks into the context's asking, declaration into the
        // frame's builder with every spliced part's folded in, the store and the layers as their
        // writes landed - but for two things that only `end` can say.
        //
        // **The settle's third term**: what the next resolve reads of this frame is not what
        // the last one read of the frame before. Input is resolved against the frame before, an
        // item's options are read a frame late and a component reads its own solve back the
        // frame after, so one frame after an event is not the picture and no count of frames is:
        // a frame is followed by another until what the next one reads stops changing. A frame
        // with nothing before it to compare with has changed everything.
        //
        // **And the inspector's one frame more**: what it shows is the frame before's, so at
        // rest it would show the frame before the one on the screen. While it is shown it asks
        // for one frame after each frame that anything else asked for; that frame is its own and
        // asks for none by this rule, so a tool rests one frame later inspected than not.
        //
        // Then the answer is handed over where there is somebody to hand it to: a context hooked
        // into application, whose window somebody can see - one that is not drawn asks for
        // nothing, or a caret would hold a hidden process awake. Less what the frame has taken
        // so far, application counting from the clock as it is at the call, and never below
        // nothing. A request made inside a frame is the next frame's, which is what is wanted. A
        // context with no application keeps its answer for whoever asks (`next_frame`).
        static void _frame_answer(_context_t *state, _builder_t *builder, _frame_t *frame, const _frame_t *previous)
        {
            if (builder->request.asked)
            {
                _frame_ask(&state->asking, _frame_after(state->time, builder->request.by), builder->request.terms, builder->request.asker, builder->request.source); // its seconds, from this frame's time
            }
            if (builder->request_at.asked)
            {
                _frame_ask(&state->asking, builder->request_at.by, builder->request_at.terms, builder->request_at.asker, builder->request_at.source); // a time, as it was handed
            }
            state->asked_less_solved = state->asking;
            frame->solved = _solved_fold(frame);
            if (!previous->ended || previous->solved != frame->solved)
            {
                _frame_ask(state, 0.0f, FRAME_ASKED_SOLVED, "the solved tree");
            }
            // This frame was asked for by something other than the inspector, and that
            // asking's time had come: what the inspector shows of it is seen in the frame
            // after. **Asked of what the others left, before the inspector's own asking was
            // folded into it**: the answer is one record, and once the inspector has asked the
            // nearest time in it is the inspector's while its terms still hold whoever asked
            // for later - read off that, a request standing a second off made every frame one
            // "something else asked for", and the inspector asked again after each, for ever.
            // Where this frame asks for the next one itself there is nothing to add: that frame
            // will have been asked for by something else in its turn.
            state->asked_less_inspector = state->asking;
            bool came_asked = state->came_for_others.asked && state->came_for_others.by <= state->time;
            bool asks_next = state->asking.asked && state->asking.by <= state->time;
            if (state->inspector.shown && came_asked && !asks_next)
            {
                _frame_ask(state, 0.0f, FRAME_ASKED_INSPECTOR, "the inspector");
            }
            state->asked = state->asking;
            if (state->hooked && state->asked.asked && !application::_window_unseen(state->window))
            {
                application::request_frame(maximum(state->asked.by - state->time - application::_time_since(), 0.0));
            }
        }

        builder_t begin(context_t context)
        {
            PYCO_ASSERT(is_main_thread());
            _context_t *state = _context(context);
            if (!state)
            {
                set_error("ui: begin: invalid context");
                return {};
            }
            if (state->frame_open)
            {
                set_error("ui: begin: frame %u is still open (end it first)", state->frame);
                return {};
            }
            // **One frame of a share group is open at a time**: the store has no
            // lock and hands out pointers into its entries, and what orders every write of it
            // against every read is that one frame of the group runs from its begin to its end with
            // no other's beside it - as one context's frame always did. Asked and taken under the
            // group's lock, given back by `end`.
            lock(state->share->mutex);
            uint32_t open = state->share->open;
            if (open && open != state->context_id && state->share->members > 1)
            {
                unlock(state->share->mutex);
                set_error("ui: begin: another context of this one's share group has its frame open: a group's frames run one after another, each ended before the next begins");
                return {};
            }
            state->share->open = state->context_id;
            unlock(state->share->mutex);
            // The frame's root is the window in layout points: its pixels over the scale the
            // layout is solved at (the window's dpi scale unless one was requested), so the
            // frame's pixel size is the window's by construction. Worked out before the frame
            // is open and written with the clock: written after, a part begun
            // in between - by a theme's reset callback below, or on another thread - took the
            // last frame's scale with this frame's number.
            float32_t frame_scale = state->requested_scale > 0.0f ? state->requested_scale : 1.0f;
            vector2_t frame_size = state->size;
            if (handle_is_valid(state->window.handle))
            {
                int32_t width = 0;
                int32_t height = 0;
                application::pixel_size(state->window, &width, &height);
                frame_scale = state->requested_scale > 0.0f ? state->requested_scale : application::dpi_scale(state->window);
                if (frame_scale <= 0.0f)
                {
                    frame_scale = 1.0f;
                }
                if (width > 0 && height > 0)
                {
                    frame_size = {(float32_t)width / frame_scale, (float32_t)height / frame_scale};
                }
            }
            lock(state->mutex);
            // **The frame's clock is written here, where its number is**:
            // under the mutex, before the frame is open and so before anything can be begun for
            // it - a part begun on another thread takes its frame's number under this lock, and
            // copies the clock with it. The frame's elapsed seconds are clamped: a hitch - a
            // level load, an alt-tab, a breakpoint held - hands this frame a delta of seconds,
            // and every spring integrated against it explodes. The first frame of a context has
            // no previous time and so has no delta, which is right: nothing has elapsed yet.
            if (!state->time_overridden)
            {
                float64_t application_time = application::time();
                if (application_time > 0.0)
                {
                    state->time = application_time;
                }
                else if (registry.fixed_clock)
                {
                    state->time = registry.fixed_time; // a test's: the wall clock is not the case's to read
                }
                else
                {
                    state->time = now();
                    // The fixed clock's witness: it exists so that a suite whose default was lost fails a
                    // case at once rather than on the day it has run long enough. Paid only here, by a
                    // context with no application and no driven time - never by an app's frame - so the
                    // library's one atomic add (sequentially consistent: pyco base has no relaxed one) costs nothing that matters.
                    atomic_add(&registry.wall_clock_frames, 1);
                }
            }
            float64_t elapsed = state->has_previous_time ? state->time - state->previous_time : 0.0;
            state->delta = (float32_t)clamp(elapsed, 0.0, (float64_t)MOTION_MAXIMUM_DELTA);
            // **Whether the window has the keyboard is a fact of the frame**, read here once and
            // kept with the clock: what `ui::window_focused` answers - a caret is drawn only where
            // typing lands - and what the resolve's `_takes_gamepad` asks. A context with no
            // window answers true, its app driving it. `since` moves where a `begin` first finds
            // it so, which is where a caret begins its blink again.
            bool window_focused = !handle_is_valid(state->window.handle) || application::has_focus(state->window);
            if (window_focused && !state->window_focused)
            {
                state->focused_since = state->time;
            }
            state->window_focused = window_focused;
            state->previous_time = state->time;
            state->has_previous_time = true;
            state->scale = frame_scale;
            state->size = frame_size;
            // A set_theme since the last begin lands here, with the clock and before anything is
            // declared: the frame reads one theme from begin to end, and a part begun between two
            // frames copied this very request under the same mutex. The request
            // is the group's, and each member applies it at its own begin; the
            // first to apply a preset runs the app's reset, once a request.
            bool reset_owed = false;
            lock(state->share->mutex);
            if (state->theme_applied != state->share->theme_version)
            {
                state->theme = state->share->requested_theme;
                state->theme_preset = state->share->requested_preset;
                state->theme_applied = state->share->theme_version;
                reset_owed = state->share->theme_reset_pending;
                state->share->theme_reset_pending = false;
            }
            unlock(state->share->mutex);
            state->frame += 1;
            state->frame_open = true;
            state->frame_resolved = false; // until the resolve below has run, a part begun is ahead of it
            uint32_t number = state->frame;
            state->building_slot = 1 - state->ended_slot; // never the last whole frame's, which the resolve below reads
            _frame_t *frame = &state->frames[state->building_slot];
            arena_reset(&frame->arena);
            frame->number = number;
            frame->ended = false;
            frame->refused = false;
            frame->elements = nullptr;
            frame->element_count = 0;
            frame->preorder = nullptr;
            frame->reverse = nullptr;
            frame->walk_count = 0;
            frame->scopes = nullptr;
            frame->scope_count = 0;
            frame->diagnostics = nullptr;
            frame->diagnostic_count = 0;
            frame->primitives = nullptr;
            frame->primitive_count = 0;
            frame->clips = nullptr;
            frame->clip_count = 0;
            frame->transforms = nullptr;
            frame->transform_count = 0;
            frame->gradients = nullptr;
            frame->gradient_count = 0;
            frame->images = nullptr;
            frame->image_count = 0;
            frame->texts = nullptr;
            frame->text_count = 0;
            frame->items = nullptr;
            frame->item_count = 0;
            frame->root_layers = nullptr;
            frame->root_layer_count = 0;
            frame->thumbs = nullptr;
            frame->thumb_count = 0;
            frame->scrolls = nullptr;
            frame->scroll_count = 0;
            frame->boxes = nullptr;
            frame->box_count = 0;
            frame->root_walks = nullptr;
            frame->ids = {};
            frame->layer_count = 0;
            frame->held_count = 0;
            frame->drag_seen = 0; // the snapshot says otherwise once the resolve has run
            handle_t handle = pool_alloc(&state->builders);
            if (handle_is_valid(handle))
            {
                _builder_identify(pool_get(&state->builders, handle), state, {handle}, false, number, 0, 0);
            }
            unlock(state->mutex);
            PYCO_ASSERT(handle_is_valid(handle)); // the frame's slot: parts take at most one slot per arena

            // The atlas: the previous frame's entries were needed until its draw; a frame never
            // drawn gives them up here. Then the one moment nothing points into the pages, and
            // this frame's hold, released by upload / present.
            _text_frame_release(state);
            pyco::text::compact(state->text);
            pyco::text::begin_frame(state->text);
            state->text_frame_held = true;

            // An app's own tokens (set_theme_fields) follow a preset, and they follow it
            // here rather than at the call: the two sets have to change on the same frame,
            // or a component reads pyco base's new tokens beside the app's old ones.
            if (reset_owed)
            {
                if (state->share->theme_reset)
                {
                    state->share->theme_reset(state->share->theme_reset_user_data, state->theme_preset);
                }
            }

            // What the frame before left of when the next one is needed is forgotten here: it
            // was about this frame, and this frame is here. It is kept as what this frame came
            // for - the inspector's line, and what its own one frame more is asked of - and
            // nothing is asked yet of the frame after.
            state->came_for = state->asked;
            state->came_for_others = state->asked_less_inspector;
            state->asked = {};
            state->asked_less_solved = {};
            state->asked_less_inspector = {};
            state->asking = {};

            _builder_t *builder = pool_get(&state->builders, handle);
            uint32_t element_capacity = state->last_element_count + state->last_element_count / 4 + MINIMUM_ELEMENT_CAPACITY;
            _builder_init(builder, &frame->arena, _builder_clock(state, state->share->motion_scale), &state->theme, false, element_capacity, state->last_id_count, state->seed); // the clock: on the thread that wrote it
            _declare_root(builder, 0, state->seed, "frame", 0, {}, scope_t{});
            state->frame_builder = {handle};
            _drop_stale_parts(state, builder);
            _inspector_phase(state, nullptr); // the phases the inspector times: the resolve, then declaration until end
            _resolve_input(builder);          // the queue against the previous frame's solved tree: hot, active, focus, gestures, keys, layers
            _layers_advance(state);           // every layer's entrance and exit weight, before anything is declared against it
            _scroll_advance(state);           // and every container an eased scroll is carrying
            lock(state->mutex);
            state->frame_resolved = true; // a part begun from here reads this frame's resolve
            unlock(state->mutex);
            _inspector_phase(state, &state->inspector.open.input);
            return {handle};
        }

        // **Drawing after placement**: each box that asked, once the whole frame is solved - after
        // the last floating root and the virtual containers' content, which a box's subtree may hold, so "once its own
        // subtree is placed" is not one moment - and before the layers are ordered and the frame emitted, in
        // declaration order. The call runs in the scope the box's children have, as a virtual container's `declare`
        // does, and with `placing` set, which refuses every declaring door and turns `element_result` to this frame.
        // Nothing it may do changes the tree, so the records are walked as they are. **A refusal stops the calls**:
        // a call's recorder latched - the frame is abandoned, and no call after it runs.
        void _run_placed(_builder_t *builder)
        {
            for (uint32_t placed_index = 0; placed_index < builder->placed.length && !builder->abandoned; placed_index++)
            {
                const _placed_t record = builder->placed.data[placed_index];
                const _element_t *element = &builder->elements.data[record.element];
                if (element->hidden)
                {
                    continue; // collapsed away: not placed
                }
                const placed_t placed = builder->boxes.data[element->box].placed;
                // Into the room `_declare_root` asked for the open list: only the root is open
                // here, and the call opens nothing (`placing` refuses every declaring door), so one record at a time
                // over the root.
                list_push_reserved(&builder->open) = {record.element, record.seed, record.scope, _open_kind_t::box, builder->last};
                builder->placing = record.element;
                placed.draw(placed.user_data, builder->self, {record.element});
                // The bracket's other half, which no case can catch: what every door of the next
                // frame reads is `begin`'s reset (a builder starts with it down), and this keeps the
                // flag down for whatever `end` does after the calls - where today nothing reads it.
                builder->placing = 0;
                list_pop(&builder->open);
            }
        }

        // **The end of an abandoned frame**. Nothing of its tree is published - whatever of it was solved or
        // emitted before the latch (`end` asks at each phase's boundary) is let go with its arena: the last
        // whole frame stands as the one drawn and the one the next frame resolves against, and nothing is swept, its
        // animations included. What the person did lands: the store's operations, the frame's and each spliced part's,
        // and - in `_input_end` - the focus requests, the layer operations and a drag's cancel. The frame asked for the
        // next at its latch, and its own part arenas go back; the kept frame's stay. Its phases' time is no frame's:
        // the timing record the next frame fills starts empty.
        static void _end_abandoned(_builder_t *builder, builder_t handle)
        {
            _context_t *state = builder->state;
            _frame_t *frame = &state->frames[state->building_slot];
            _frame_t *kept = &state->frames[state->ended_slot];
            _inspector_phase(state, nullptr);
            state->inspector.open = {};
            _store_apply(state, builder->operations.data, builder->operations.length);
            for (uint32_t run_index = 0; run_index < builder->part_operations.length; run_index++)
            {
                const _operation_run_t *run = &builder->part_operations.data[run_index];
                _store_apply(state, run->operations, run->count);
            }
            _input_end(builder);
            frame->ended = false;
            frame->refused = true;
            _frame_answer(state, builder, kept, kept); // the kept frame's own fold: nothing solved changed
            lock(state->mutex);
            for (uint32_t held_index = 0; held_index < frame->held_count; held_index++)
            {
                arena_reset(&state->arenas[frame->held_arenas[held_index]]);
                state->free_arenas[state->free_arena_count++] = frame->held_arenas[held_index];
            }
            frame->held_count = 0;
            state->frame_open = false;
            state->frame_builder = {};
            pool_release(&state->builders, handle.handle);
            unlock(state->mutex);
            lock(state->share->mutex);
            state->share->open = 0;
            unlock(state->share->mutex);
        }

        void end(builder_t handle)
        {
            PYCO_ASSERT(is_main_thread());
            _builder_t *builder = _builder(handle);
            if (!builder || builder->part || !builder->state->frame_open || !handle_equals(builder->state->frame_builder.handle, handle.handle))
            {
                set_error("ui: end: not the open frame's builder");
                return;
            }
            _context_t *state = builder->state;
            _frame_t *frame = &state->frames[state->building_slot];
            if (builder->abandoned)
            {
                _end_abandoned(builder, handle);
                return;
            }

            // **A refusal in end's call is one before it**: each phase asks its rooms before it
            // writes and stops at a refusal, and the latch is asked at each phase's boundary - so a frame latched by
            // the drag image's declaration, the inspector's, a virtual container's content, a placed call's recorder or
            // any room of the walks, the solve, the layer order or the emission ends abandoned, never half drawn.
            _close_all(builder, "end");
            _drag_declare_image(builder);                                // what follows the pointer while a payload is dragged: over every layer of the app's, under the inspector's
            _leader_declare(builder);                                    // the leader's hint panel, while one is open: over the app's layers, under the inspector's
            _inspector_phase(state, &state->inspector.open.declaration); // what the app declared, from begin's return to here
            _inspector_declare(builder);                                 // the inspector's own roots, over the app's tree and before the solve; it charges its own time
            if (!builder->abandoned)
            {
                _derive_walks(builder);
            }
            uint32_t declared = builder->elements.length;
            if (!builder->abandoned)
            {
                _solve_frame(builder); // may declare: a virtual container's content
            }
            if (!builder->abandoned && builder->elements.length != declared)
            {
                _derive_walks(builder); // the walks the next frame reads cover the layout-time declarations too
            }
            if (!builder->abandoned)
            {
                _run_placed(builder); // the boxes that draw from this frame's solve, before anything is emitted
            }
            _inspector_phase(state, &state->inspector.open.layout);
            if (!builder->abandoned)
            {
                _layers_order(builder); // the draw and hit order of the frame's roots - which titlebar_drag_at walks too, until the next frame ends
            }
            if (!builder->abandoned)
            {
                _emit_frame(builder); // the render buffer, from the solved tree
            }
            if (builder->abandoned)
            {
                _end_abandoned(builder, handle);
                return;
            }
            _inspector_phase(state, &state->inspector.open.emit);

            // Declaration read the snapshot; this is where it is written: the frame's own
            // operations first, then each spliced part's in splice order.
            _store_apply(state, builder->operations.data, builder->operations.length);
            for (uint32_t run_index = 0; run_index < builder->part_operations.length; run_index++)
            {
                const _operation_run_t *run = &builder->part_operations.data[run_index];
                _store_apply(state, run->operations, run->count);
            }
            _motion_sweep(state); // every animation nothing read this frame
            _store_sweep(state, builder, &builder->ids);
            _input_end(builder); // the layer operations, the OS text input session, the cursor
            _log_diagnostics(state, builder);

            frame->elements = builder->elements.data;
            frame->element_count = builder->elements.length;
            frame->preorder = builder->preorder;
            frame->reverse = builder->reverse;
            frame->walk_count = builder->walk_count;
            frame->scopes = builder->scopes.data;
            frame->scope_count = builder->scopes.length;
            frame->diagnostics = builder->diagnostics.data;
            frame->diagnostic_count = builder->diagnostics.length;
            frame->primitives = builder->primitives.data;
            frame->primitive_count = builder->primitives.length;
            frame->clips = builder->clips.data;
            frame->clip_count = builder->clips.length;
            frame->transforms = builder->transforms.data;
            frame->transform_count = builder->transforms.length;
            frame->gradients = builder->gradients.data;
            frame->gradient_count = builder->gradients.length;
            frame->images = builder->images.data;
            frame->image_count = builder->images.length;
            frame->texts = builder->texts.data;
            frame->text_count = builder->texts.length;
            frame->items = builder->items.data;
            frame->item_count = builder->items.length;
            frame->root_layers = builder->root_layers.data;
            frame->root_layer_count = builder->root_layers.length;
            frame->thumbs = builder->thumbs.data;
            frame->thumb_count = builder->thumbs.length;
            frame->scrolls = builder->scrolls.data;
            frame->scroll_count = builder->scrolls.length;
            frame->boxes = builder->boxes.data;
            frame->box_count = builder->boxes.length;
            frame->root_walks = builder->root_walks.data;
            frame->ids = builder->ids;
            frame->layer_count = builder->roots.length + 1;
            frame->width = (uint32_t)floorf(state->size.x * state->scale + 0.5f);
            frame->height = (uint32_t)floorf(state->size.y * state->scale + 0.5f);
            frame->scale = state->scale;
            frame->refused = _frame_refused(builder); // after the solve, whose own refusals count too
            frame->ended = true;
            state->last_element_count = builder->elements.length;
            state->last_id_count = builder->ids.count;
            _inspector_frame(state, builder); // the frame's counts into the timing ring; upload and draw add to the same record
            _frame_t *previous = &state->frames[state->ended_slot];
            _frame_answer(state, builder, frame, previous);

            // The previous frame's tree was read through this one and is done with: the part
            // arenas it held go back to the pool (its own arena is rewound by the next begin).
            lock(state->mutex);
            if (previous->ended)
            {
                for (uint32_t held_index = 0; held_index < previous->held_count; held_index++)
                {
                    arena_reset(&state->arenas[previous->held_arenas[held_index]]);
                    state->free_arenas[state->free_arena_count++] = previous->held_arenas[held_index];
                }
                previous->held_count = 0;
                previous->ended = false;
            }
            state->ended_slot = state->building_slot; // the frame just published is the one the next resolves against
            state->frame_open = false;
            state->frame_builder = {};
            pool_release(&state->builders, handle.handle);
            unlock(state->mutex);
            lock(state->share->mutex);
            state->share->open = 0;
            unlock(state->share->mutex);
        }

        builder_t begin_subtree(context_t context, uint64_t mount_id, const scope_t &scope, source_t source)
        {
            _context_t *state = _context(context);
            if (!state)
            {
                set_error("ui: begin_subtree: invalid context");
                return {};
            }
            if (is_main_thread() && state->frame_open)
            {
                // A part begun inside a box's `placed` call would be spliced into a frame already
                // solved. The call runs on the main thread inside `end`, so a worker's part is
                // never one: only the main thread reads the frame's builder here.
                _builder_t *frame = _builder(state->frame_builder);
                if (frame && frame->placing)
                {
                    _refuse_placing(frame, "begin_subtree");
                    return {};
                }
            }
            lock(state->mutex);
            // **In a share group a part is begun inside its own context's frame**:
            // what orders the group's store is one frame open at a time, and a part built between
            // two of its own frames would be built beside another member's, reading the store while
            // that frame's end writes it. A context in no group begins one between two frames as
            // it always could, for the next.
            lock(state->share->mutex);
            bool between = !state->frame_open && state->share->members > 1;
            unlock(state->share->mutex);
            if (between)
            {
                unlock(state->mutex);
                set_error("ui: begin_subtree: a context of a share group begins a part inside its own frame - between its begin and its end - and not between two frames");
                return {};
            }
            if (!state->free_arena_count)
            {
                unlock(state->mutex);
                set_error("ui: begin_subtree: every part arena is in use (MAXIMUM_SUBTREES_PER_FRAME = %u per frame; a spliced part's arena is returned when its frame's tree is released)", MAXIMUM_SUBTREES_PER_FRAME);
                return {};
            }
            uint32_t slot = state->free_arenas[--state->free_arena_count];
            handle_t handle = pool_alloc(&state->builders);
            uint32_t frame = state->frame_open ? state->frame : state->frame + 1; // the frame it is for
            // ... and the theme its frame will read: the request the next begin applies, for a
            // part begun between two frames, else the one in force. Copied here, under the mutex
            // begin applies a request under, so a set_theme after this reaches the frame and not
            // the part - as the clock's rule says of time. The motion's scale with it, under the
            // lock `set_motion_scale` writes it under: the group's, set through any member, maybe
            // while this part is begun on a worker.
            lock(state->share->mutex);
            theme_t part_theme = !state->frame_open && state->theme_applied != state->share->theme_version ? state->share->requested_theme : state->theme;
            float32_t motion_scale = state->share->motion_scale;
            unlock(state->share->mutex);
            _builder_clock_t clock = _builder_clock(state, motion_scale); // ... and the clock it is begun under: between two frames, as the last frame left it
            bool ahead = !state->frame_open || !state->frame_resolved;
            if (handle_is_valid(handle))
            {
                _builder_identify(pool_get(&state->builders, handle), state, {handle}, true, frame, slot, mount_id);
            }
            unlock(state->mutex);
            PYCO_ASSERT(handle_is_valid(handle)); // one builder slot per arena, plus the frame's

            arena_t *arena = &state->arenas[slot];
            arena_reset(arena);
            _builder_t *builder = pool_get(&state->builders, handle);
            // In the part's arena, which outlives the splice as its records do. Refused, the builder's own copy, and the part
            // begins abandoned: none of its records is kept, so none reads the copy once its slot is let go.
            theme_t *theme = (theme_t *)arena_allocate(arena, sizeof(theme_t), alignof(theme_t));
            builder->own_theme = part_theme;
            if (theme)
            {
                *theme = part_theme;
            }
            _builder_init(builder, arena, clock, theme ? theme : &builder->own_theme, ahead, MINIMUM_ELEMENT_CAPACITY, MINIMUM_ID_SET_CAPACITY / 2, mount_id);
            if (!theme)
            {
                _abandon(builder, "a part's theme");
            }
            _declare_root(builder, mount_id, mount_id, "part", ELEMENT_SCOPE_ONLY, source, scope);
            return {handle};
        }

        void end_subtree(builder_t handle)
        {
            _builder_t *builder = _live(handle, "end_subtree");
            if (!builder)
            {
                return;
            }
            if (!builder->part)
            {
                set_error("ui: end_subtree: the frame's builder is ended with end");
                return;
            }
            if (builder->ended)
            {
                set_error("ui: end_subtree: the part was already ended");
                return;
            }
            _close_all(builder, "end_subtree");
            builder->refused += pyco::text::_refusals(builder->state->text) - builder->text_refusals; // the text context's, met while it was built
            builder->ended = true;
        }

        bool _frame_refused(const _builder_t *builder) { return builder->refused || pyco::text::_refusals(builder->state->text) != builder->text_refusals; }

        // **A call the solve makes on a part's element runs in a scope of the part's** - a virtual
        // container's `declare`, a box's `placed` - and its record names both by index into the
        // part's own arrays, which the splice appends to the frame's at `offset` and
        // `scope_offset`. One function rebases both halves of every such record: the virtual
        // container's once kept its element and lost its scope, and ran its
        // content in whatever scope of the frame's sat at the part's index.
        static void _rebase_call(uint32_t *element, uint32_t *scope, uint32_t offset, uint32_t scope_offset)
        {
            *element += offset;
            *scope += scope_offset;
        }

        // **A part kept and not spliced**: its records add nothing to the frame's tree, and what its
        // declarations wrote of the store lands - its operations are kept, and its arena with them, until `end` applies
        // them. A part abandoned, a part spliced into an abandoned frame, and a part whose place in the frame was
        // refused all end here.
        static void _splice_kept(_context_t *state, _builder_t *frame, _builder_t *part, builder_t part_handle)
        {
            frame->refused += part->refused;
            if (part->operations.length && !list_push(&frame->part_operations, {part->operations.data, part->operations.length}))
            {
                set_error("ui: the room to keep a part's %u state write(s) was refused: they are lost", part->operations.length);
            }
            _frame_t *held = &state->frames[state->building_slot];
            PYCO_ASSERT(held->held_count < PYCO_COUNT_OF(held->held_arenas));
            held->held_arenas[held->held_count++] = part->arena_slot;
            lock(state->mutex);
            pool_release(&state->builders, part_handle.handle);
            unlock(state->mutex);
        }

        // **Every room the splice writes into is had first**: the elements, the id set's growth,
        // each record list and the drawing records - a refusal halfway would leave indices the walks follow into
        // nothing.
        static bool _splice_reserve(_builder_t *frame, const _builder_t *part)
        {
            uint32_t appended = part->elements.length - 1;
            uint32_t roots = part->roots.length ? part->roots.length - 1 : 0;
            return list_reserve_more(&frame->elements, appended) && _id_set_reserve(&frame->ids, &frame->allocator, appended) &&
                   list_reserve_more(&frame->boxes, part->boxes.length) && list_reserve_more(&frame->scopes, part->scopes.length) &&
                   list_reserve_more(&frame->texts, part->texts.length) && list_reserve_more(&frame->items, part->items.length) &&
                   list_reserve_more(&frame->roots, roots) && list_reserve_more(&frame->root_layers, roots) &&
                   list_reserve_more(&frame->layer_operations, part->layer_operations.length) &&
                   list_reserve_more(&frame->floating_asked, part->floating_asked.length) &&
                   list_reserve_more(&frame->virtuals, part->virtuals.length) && list_reserve_more(&frame->placed, part->placed.length) &&
                   list_reserve_more(&frame->anchors, part->anchors.length) && list_reserve_more(&frame->floatings, part->floatings.length) &&
                   list_reserve_more(&frame->diagnostics, part->diagnostics.length) && list_reserve_more(&frame->part_operations, 1) &&
                   _render_splice_reserve(frame, part);
        }

        // The part's element array is appended to the frame's with its indices rebased -
        // parents, children, siblings, roots, depths, scopes, boxes - in one memcpy plus one
        // fix-up pass, and its root is linked as the current element's next child. Ids were
        // seeded from the mount id at declaration and are not touched: a spliced element reads
        // its results during the job that declares it, by that final id. The part's
        // diagnostics, virtual containers, floating roots and state writes come along; its
        // arena stays with the frame's tree.
        void splice(builder_t into, builder_t part_handle)
        {
            PYCO_ASSERT(is_main_thread());
            _builder_t *frame = _builder(into);
            if (!frame || frame->part || !frame->state->frame_open || !handle_equals(frame->state->frame_builder.handle, into.handle))
            {
                set_error("ui: splice: `into` must be the open frame's builder");
                return;
            }
            if (frame->placing)
            {
                _refuse_placing(frame, "splice");
                return;
            }
            _context_t *state = frame->state;
            _builder_t *part = _builder(part_handle);
            if (!part || !part->part)
            {
                set_error("ui: splice: not a live part - never begun on a context, already spliced, or dropped");
                return;
            }
            if (part->state != state)
            {
                set_error("ui: splice: the part was begun on another context");
                return;
            }
            if (!part->ended)
            {
                set_error("ui: splice: the part has not been ended (end_subtree)");
                return;
            }
            if (part->abandoned || frame->abandoned)
            {
                // **A part abandoned abandons its frame**: a frame published without the part's subtree is
                // not whole. And a part spliced into an abandoned frame adds nothing to a tree that is not published.
                if (part->abandoned)
                {
                    _abandon(frame, part->abandoned_what ? part->abandoned_what : "a part"); // what the part met, said once
                }
                _splice_kept(state, frame, part, part_handle);
                return;
            }
            if (!_splice_reserve(frame, part))
            {
                _abandon(frame, "a part's place in its frame"); // as a part's own refusal: kept, not spliced
                _splice_kept(state, frame, part, part_handle);
                return;
            }

            frame->refused += part->refused;              // a refusal met in the part is the frame's
            uint32_t offset = frame->elements.length - 1; // part index p lands at p + offset
            uint32_t scope_offset = frame->scopes.length;
            uint32_t box_offset = frame->boxes.length - 1;  // part box b lands at b + box_offset (0 stays 0)
            uint32_t text_offset = frame->texts.length - 1; // likewise the text leaves
            uint32_t item_offset = frame->items.length - 1; // and the interaction records
            uint32_t current_index = list_last(&frame->open)->element;
            uint32_t appended = part->elements.length - 1;
            uint32_t part_root = ROOT_INDEX + offset;

            memcpy((void *)&frame->elements.data[frame->elements.length], &part->elements.data[ROOT_INDEX], (size_t)appended * sizeof(_element_t));
            frame->elements.length += appended;
            _element_t *current = &frame->elements.data[current_index];
            for (uint32_t index = part_root; index < frame->elements.length; index++)
            {
                _element_t *element = &frame->elements.data[index];
                bool in_part_tree = element->root == ROOT_INDEX; // the part root's own tree, as opposed to a floating root declared inside the part
                element->parent = index == part_root ? current_index : element->parent + offset;
                if (element->first_child)
                {
                    element->first_child += offset;
                }
                if (element->last_child)
                {
                    element->last_child += offset;
                }
                if (element->next_sibling)
                {
                    element->next_sibling += offset;
                }
                if (element->box)
                {
                    element->box += box_offset;
                }
                if (element->text)
                {
                    element->text += text_offset;
                }
                if (element->item)
                {
                    element->item += item_offset;
                }
                element->root = in_part_tree ? current->root : element->root + offset;
                if (in_part_tree)
                {
                    element->depth += current->depth + 1;
                }
                element->scope += scope_offset;
                if (element->id && _id_set_insert(&frame->ids, &frame->allocator, element->id, index) == _id_insert_t::present)
                {
                    _diagnose(frame, diagnostic_kind_t::duplicate_id, index, "duplicate id \"%s\" under \"%s\"%s, spliced", element->name, frame->elements.data[element->parent].name, _source_suffix(frame, element->source));
                }
            }
            for (uint32_t box_index = 1; box_index < part->boxes.length; box_index++)
            {
                list_push_reserved(&frame->boxes) = part->boxes.data[box_index]; // a transform pointer inside points into the part's arena, which the frame holds
            }
            for (uint32_t scope_index = 0; scope_index < part->scopes.length; scope_index++)
            {
                list_push_reserved(&frame->scopes) = part->scopes.data[scope_index];
            }
            for (uint32_t text_index = 1; text_index < part->texts.length; text_index++)
            {
                _text_leaf_t leaf = part->texts.data[text_index]; // its string and glyphs stay in the part's arena, which the frame holds
                leaf.element += offset;
                list_push_reserved(&frame->texts) = leaf;
            }
            for (uint32_t item_index = 1; item_index < part->items.length; item_index++)
            {
                _item_record_t record = part->items.data[item_index]; // its chord arrays stay in the part's arena, which the frame holds
                record.element += offset;
                list_push_reserved(&frame->items) = record;
            }
            for (uint32_t root_index = 1; root_index < part->roots.length; root_index++)
            {
                list_push_reserved(&frame->roots) = part->roots.data[root_index] + offset;
                _root_layer_t layer = part->root_layers.data[root_index];
                layer.element += offset;
                list_push_reserved(&frame->root_layers) = layer;
            }
            for (uint32_t operation_index = 0; operation_index < part->layer_operations.length; operation_index++)
            {
                list_push_reserved(&frame->layer_operations) = part->layer_operations.data[operation_index];
            }
            for (uint32_t asked_index = 0; asked_index < part->floating_asked.length; asked_index++)
            {
                list_push_reserved(&frame->floating_asked) = part->floating_asked.data[asked_index];
            }
            if (part->focus_requested)
            {
                frame->focus_request = part->focus_request; // in splice order, the last write of the frame winning
                frame->focus_requested = true;
            }
            if (part->focus_default_requested && !frame->focus_default_requested)
            {
                frame->focus_default_request = part->focus_default_request; // a weak request: the first of the frame wins
                frame->focus_default_requested = true;
            }
            if (part->pick_up_requested && !frame->pick_up_requested)
            {
                frame->pick_up_request = part->pick_up_request; // drag_pick_up: the first of the frame stands
                frame->pick_up_requested = true;
            }
            frame->cancel_requested = frame->cancel_requested || part->cancel_requested;
            if (part->request.asked)
            {
                // What the part asked of the frame after is asked of it by the frame the part is
                // in: the nearer wins and every term is kept, as two calls on one builder are -
                // seconds both, from this frame's time. A part never spliced asked nothing: its
                // request goes with it.
                _frame_ask(&frame->request, part->request.by, part->request.terms, part->request.asker, part->request.source);
            }
            if (part->request_at.asked)
            {
                _frame_ask(&frame->request_at, part->request_at.by, part->request_at.terms, part->request_at.asker, part->request_at.source); // a time of the one frame clock: as it was handed
            }
            for (uint32_t virtual_index = 0; virtual_index < part->virtuals.length; virtual_index++)
            {
                _virtual_t record = part->virtuals.data[virtual_index];
                _rebase_call(&record.element, &record.scope, offset, scope_offset);
                list_push_reserved(&frame->virtuals) = record;
            }
            for (uint32_t placed_index = 0; placed_index < part->placed.length; placed_index++)
            {
                _placed_t record = part->placed.data[placed_index];
                _rebase_call(&record.element, &record.scope, offset, scope_offset);
                list_push_reserved(&frame->placed) = record;
            }
            for (uint32_t anchor_index = 0; anchor_index < part->anchors.length; anchor_index++)
            {
                _placed_t record = part->anchors.data[anchor_index];
                _rebase_call(&record.element, &record.scope, offset, scope_offset);
                list_push_reserved(&frame->anchors) = record;
            }
            for (uint32_t floating_index = 0; floating_index < part->floatings.length; floating_index++)
            {
                _floating_t record = part->floatings.data[floating_index];
                record.element += offset;
                list_push_reserved(&frame->floatings) = record;
            }
            for (uint32_t diagnostic_index = 0; diagnostic_index < part->diagnostics.length; diagnostic_index++)
            {
                diagnostic_t diagnostic = part->diagnostics.data[diagnostic_index];
                if (diagnostic.element.index)
                {
                    diagnostic.element.index += offset;
                }
                list_push_reserved(&frame->diagnostics) = diagnostic;
            }
            if (part->operations.length)
            {
                list_push_reserved(&frame->part_operations) = {part->operations.data, part->operations.length};
            }
            _render_splice(frame, part, offset);

            if (current->last_child)
            {
                frame->elements.data[current->last_child].next_sibling = part_root;
            }
            else
            {
                current->first_child = part_root;
            }
            current->last_child = part_root;
            // The part's own last element, not the part's root: the root is a scope element,
            // and a scope element is never `last` (see _declare). A part that declared nothing
            // with a box leaves `last` where it was, as an empty box would.
            if (part->last && !(part->elements.data[part->last].flags & ELEMENT_SCOPE_ONLY))
            {
                frame->last = part->last + offset;
            }

            _frame_t *record = &state->frames[state->building_slot];
            PYCO_ASSERT(record->held_count < PYCO_COUNT_OF(record->held_arenas));
            record->held_arenas[record->held_count++] = part->arena_slot;
            lock(state->mutex);
            pool_release(&state->builders, part_handle.handle);
            unlock(state->mutex);
        }

        // ---- read-back ------------------------------------------------------------------

        // **The last whole frame**: its slot, which an abandoned frame leaves where it was - the tree the next
        // frame resolves against is the last one built whole, not the number before it.
        const _frame_t *_last_ended(const _context_t *state)
        {
            const _frame_t *frame = &state->frames[state->ended_slot];
            return frame->ended ? frame : nullptr;
        }

        _frame_t *_frame_now(_context_t *state) { return &state->frames[state->frame_open ? state->building_slot : state->ended_slot]; }

        uint32_t _abandon(_builder_t *builder, const char *what)
        {
            if (!builder->abandoned)
            {
                builder->abandoned = true;
                builder->refused++; // an abandoned frame is a refused one: nothing outlives it, nothing is swept
                builder->abandoned_depth = 0;
                if (builder->part)
                {
                    builder->abandoned_what = what; // said by its splice, once for the frame: a part is not a frame of its own
                    return 0;
                }
                set_error("ui: the room for %s was refused: the frame is abandoned, and the last one stands", what);
                _frame_ask(builder, 0.0f, FRAME_ASKED_REFUSED, "an abandoned frame"); // the next frame asks again
            }
            return 0;
        }

        uint64_t _seed_now(const _builder_t *builder)
        {
            if (!builder->abandoned)
            {
                return builder->open.length ? builder->open.data[builder->open.length - 1].seed : 0;
            }
            // The shadow's top, else the real chain's - one truth, read where it stands, so a container pushed after the
            // latch (a `_declare` latched by its own diagnostic) gives its children its seed - else, with no root, the
            // root's own.
            uint32_t kept = minimum(builder->abandoned_depth, ABANDONED_DEPTH);
            if (kept)
            {
                return builder->abandoned_seeds[kept - 1];
            }
            return builder->open.length ? builder->open.data[builder->open.length - 1].seed : builder->abandoned_base;
        }

        bool _seed_known(const _builder_t *builder) { return !builder->abandoned || builder->abandoned_depth <= ABANDONED_DEPTH; }

        void _abandoned_open(_builder_t *builder, uint64_t seed)
        {
            if (builder->abandoned_depth < ABANDONED_DEPTH)
            {
                builder->abandoned_seeds[builder->abandoned_depth] = seed;
            }
            builder->abandoned_depth++;
        }

        void _abandoned_close(_builder_t *builder)
        {
            if (builder->abandoned_depth)
            {
                builder->abandoned_depth--;
                return;
            }
            // Past the shadow: a container opened before the latch closes, and the ids after it fold its parent's seed.
            if (builder->open.length > 1)
            {
                list_pop(&builder->open);
            }
        }

        const _element_t *_elements(builder_t handle, uint32_t *count)
        {
            _builder_t *builder = _builder(handle);
            *count = builder ? builder->elements.length : 0;
            return builder ? builder->elements.data : nullptr;
        }

        const box_t *_boxes(builder_t handle, uint32_t *count)
        {
            _builder_t *builder = _builder(handle);
            *count = builder ? builder->boxes.length : 0;
            return builder ? builder->boxes.data : nullptr;
        }

        const scope_t *_scopes(builder_t handle, uint32_t *count)
        {
            _builder_t *builder = _builder(handle);
            *count = builder ? builder->scopes.length : 0;
            return builder ? builder->scopes.data : nullptr;
        }

        const _element_t *_frame_elements(context_t context, uint32_t *count)
        {
            const _context_t *state = _context(context);
            const _frame_t *frame = state ? _last_ended(state) : nullptr;
            *count = frame ? frame->element_count : 0;
            return frame ? frame->elements : nullptr;
        }

        const uint32_t *_frame_preorder(context_t context, uint32_t *count)
        {
            const _context_t *state = _context(context);
            const _frame_t *frame = state ? _last_ended(state) : nullptr;
            *count = frame ? frame->walk_count : 0;
            return frame ? frame->preorder : nullptr;
        }

        const uint32_t *_frame_reverse(context_t context, uint32_t *count)
        {
            const _context_t *state = _context(context);
            const _frame_t *frame = state ? _last_ended(state) : nullptr;
            *count = frame ? frame->walk_count : 0;
            return frame ? frame->reverse : nullptr;
        }

        const scope_t *_frame_scopes(context_t context, uint32_t *count)
        {
            const _context_t *state = _context(context);
            const _frame_t *frame = state ? _last_ended(state) : nullptr;
            *count = frame ? frame->scope_count : 0;
            return frame ? frame->scopes : nullptr;
        }

        const diagnostic_t *diagnostics(context_t context, uint32_t *count)
        {
            const _context_t *state = _context(context);
            const _frame_t *frame = state ? _last_ended(state) : nullptr;
            *count = frame ? frame->diagnostic_count : 0;
            return frame ? frame->diagnostics : nullptr;
        }

        const _primitive_t *_frame_primitives(context_t context, uint32_t *count)
        {
            const _context_t *state = _context(context);
            const _frame_t *frame = state ? _last_ended(state) : nullptr;
            *count = frame ? frame->primitive_count : 0;
            return frame ? frame->primitives : nullptr;
        }

        shapes::_shape_counts_t _mask_counts(context_t context)
        {
            _context_t *state = _context(context);
            return state ? state->mask_counts : shapes::_shape_counts_t{};
        }

        uint64_t _masks_made(context_t context)
        {
            const _context_t *state = _context(context);
            return state ? state->masks_made : 0;
        }

        const _gradient_entry_t *_frame_gradients(context_t context, uint32_t *count)
        {
            const _context_t *state = _context(context);
            const _frame_t *frame = state ? _last_ended(state) : nullptr;
            *count = frame ? frame->gradient_count : 0;
            return frame ? frame->gradients : nullptr;
        }

        const _clip_t *_frame_clips(context_t context, uint32_t *count)
        {
            const _context_t *state = _context(context);
            const _frame_t *frame = state ? _last_ended(state) : nullptr;
            *count = frame ? frame->clip_count : 0;
            return frame ? frame->clips : nullptr;
        }

        const _transform_t *_frame_transforms(context_t context, uint32_t *count)
        {
            const _context_t *state = _context(context);
            const _frame_t *frame = state ? _last_ended(state) : nullptr;
            *count = frame ? frame->transform_count : 0;
            return frame ? frame->transforms : nullptr;
        }

        const _text_leaf_t *_frame_texts(context_t context, uint32_t *count)
        {
            _context_t *state = _context(context);
            const _frame_t *frame = state ? _last_ended(state) : nullptr;
            *count = frame ? frame->text_count : 0;
            return frame ? frame->texts : nullptr;
        }

        const _image_slot_t *_frame_images(context_t context, uint32_t *count)
        {
            const _context_t *state = _context(context);
            const _frame_t *frame = state ? _last_ended(state) : nullptr;
            *count = frame ? frame->image_count : 0;
            return frame ? frame->images : nullptr;
        }

        // ---- lifecycle ------------------------------------------------------------------

        // gpu needs a graphics context (and the window, when there is one, claimed by it);
        // software needs a window nobody else presents to, or none at all. automatic is gpu
        // when a graphics context was given.
        static bool _resolve_backend(const description_t &description, backend_t *backend)
        {
            bool has_graphics = false;
#if !defined(PYCO_NO_GRAPHICS)
            has_graphics = graphics::is_valid(description.graphics);
#endif
            *backend = description.backend;
            if (*backend == backend_t::automatic)
            {
                *backend = has_graphics ? backend_t::gpu : backend_t::software;
            }
            bool has_window = handle_is_valid(description.window.handle);
            if (*backend == backend_t::gpu)
            {
#if !defined(PYCO_NO_GRAPHICS)
                if (!has_graphics)
                {
                    set_error("ui: create: the gpu backend needs a graphics context");
                    return false;
                }
                if (has_window && !handle_equals(graphics::_claimed_by(description.window).handle, description.graphics.handle))
                {
                    set_error("ui: create: the gpu backend needs the window claimed by its graphics context");
                    return false;
                }
#else
                set_error("ui: create: the gpu backend needs the graphics module (PYCO_GRAPHICS is off)");
                return false;
#endif
            }
            else if (has_window)
            {
#if !defined(PYCO_NO_GRAPHICS)
                if (handle_is_valid(graphics::_claimed_by(description.window).handle))
                {
                    set_error("ui: create: the software backend cannot present to a window a graphics context has claimed");
                    return false;
                }
#endif
                if (pyco::ui::_owns_window(description.window))
                {
                    set_error("ui: create: another software context already presents to this window");
                    return false;
                }
            }
            return true;
        }

        // The scale the next frame will solve with, resolved the way `begin` resolves it: what the
        // description or set_scale asked for, else the window's, else 1. **`state->scale` is not
        // the answer here** - create() leaves it at 1 until the first frame has run, so a skin
        // registered and asked for at start-up would come back at a pixel scale of 1 on a display
        // where every frame after it draws at 2. Shared, because every paint the context makes in
        // points - a sprite, the checkerboard - is made at this one number, and two doors onto it
        // may not disagree.
        float32_t _context_scale(const _context_t *state)
        {
            if (state->requested_scale > 0.0f)
            {
                return state->requested_scale;
            }
            if (handle_is_valid(state->window.handle))
            {
                float32_t window_scale = application::dpi_scale(state->window);
                if (window_scale > 0.0f)
                {
                    return window_scale;
                }
            }
            return state->scale > 0.0f ? state->scale : 1.0f;
        }

        // A member's seed: 0 for the group's maker - whose ids are what a context in no group has
        // always had - and for every other member a salt folded with its order of joining, which
        // the group never hands out twice.
        constexpr uint64_t _MEMBER_SEED_SALT = 0x9e3779b97f4a7c15ull; // any constant other than 0 would do
        static uint64_t _member_seed(uint32_t member)
        {
            return member ? hash_combine(_MEMBER_SEED_SALT, (uint64_t)member) : 0;
        }

        uint64_t _round_floor(const _context_t *state)
        {
            uint64_t floor = UINT64_MAX;
            for (uint32_t slot = 0; registry.contexts.items && slot < registry.contexts.capacity; slot++)
            {
                const _context_t *member = &registry.contexts.items[slot];
                if (member->active && member != state && member->share == state->share)
                {
                    floor = minimum(floor, member->last_end);
                }
            }
            return floor;
        }

        _context_t *_heir(const _context_t *state)
        {
            _context_t *heir = nullptr;
            for (uint32_t slot = 0; registry.contexts.items && slot < registry.contexts.capacity; slot++)
            {
                _context_t *member = &registry.contexts.items[slot];
                if (member->active && member != state && member->share == state->share && (!heir || member->member < heir->member))
                {
                    heir = member;
                }
            }
            return heir;
        }

        static_assert(MAXIMUM_CONTEXTS <= 32, "a group's members are a bit a context in one uint32_t (_group_mask, _drag_ended_t::readers)");
        uint32_t _group_mask(const _share_t *share)
        {
            uint32_t mask = 0;
            for (uint32_t slot = 0; registry.contexts.items && slot < registry.contexts.capacity; slot++)
            {
                const _context_t *member = &registry.contexts.items[slot];
                if (member->active && member->share == share)
                {
                    mask |= 1u << (member->context_id - 1);
                }
            }
            return mask;
        }

        uint32_t _group_windows(const _share_t *share, application::window_t *windows, uint32_t capacity)
        {
            uint32_t count = 0;
            for (uint32_t slot = 0; registry.contexts.items && slot < registry.contexts.capacity && count < capacity; slot++)
            {
                const _context_t *member = &registry.contexts.items[slot];
                if (member->active && member->share == share && handle_is_valid(member->window.handle))
                {
                    windows[count++] = member->window;
                }
            }
            return count;
        }

        _context_t *_group_member(const _share_t *share, uint32_t member)
        {
            for (uint32_t slot = 0; registry.contexts.items && slot < registry.contexts.capacity; slot++)
            {
                _context_t *candidate = &registry.contexts.items[slot];
                if (candidate->active && candidate->share == share && candidate->member == member)
                {
                    return candidate;
                }
            }
            return nullptr;
        }

        uint32_t _group_members(const _share_t *share, _context_t **members, uint32_t capacity)
        {
            uint32_t count = 0;
            for (uint32_t slot = 0; registry.contexts.items && slot < registry.contexts.capacity && count < capacity; slot++)
            {
                _context_t *candidate = &registry.contexts.items[slot];
                if (candidate->active && candidate->share == share)
                {
                    members[count++] = candidate;
                }
            }
            return count;
        }

        // **What another member's next frame reads has moved**: the group's drag
        // began, or ended, in this member's resolve or at its `end` - each other member's snapshot
        // now shows it in flight or ended, and the one that began it has an outcome to tell. One
        // frame of a group is open at a time, so every other member is between its frames here.
        void _group_ask(const _context_t *state, const char *asker)
        {
            for (uint32_t slot = 0; registry.contexts.items && slot < registry.contexts.capacity; slot++)
            {
                _context_t *other = &registry.contexts.items[slot];
                if (other->active && other->share == state->share && other != state)
                {
                    _ask_between_frames(other, asker);
                }
            }
        }

        // **A setting of the group's that changes what is drawn asks its own frame**:
        // of every live member, this one too - a member whose frame is open asks it of that frame's record, landing at
        // its `end`, and one between frames as `_group_ask` asks.
        void _share_ask(const _context_t *state, const char *asker)
        {
            for (uint32_t slot = 0; registry.contexts.items && slot < registry.contexts.capacity; slot++)
            {
                _context_t *member = &registry.contexts.items[slot];
                if (!member->active || member->share != state->share)
                {
                    continue;
                }
                if (member->frame_open)
                {
                    _frame_ask(member, 0.0f, FRAME_ASKED_LANDED, asker);
                }
                else
                {
                    _ask_between_frames(member, asker);
                }
            }
        }

        void _ask_between_frames(_context_t *state, const char *asker)
        {
            // What its last frame left is what `next_frame` reads and what application was handed:
            // this frame is asked for now, as the frame before had asked for it.
            _frame_ask(&state->asked, state->time, FRAME_ASKED_LANDED, asker, {});
            _frame_ask(&state->asked_less_solved, state->time, FRAME_ASKED_LANDED, asker, {});
            _frame_ask(&state->asked_less_inspector, state->time, FRAME_ASKED_LANDED, asker, {});
            if (state->hooked && !application::_window_unseen(state->window))
            {
                application::request_frame(0.0);
            }
        }

        // The context leaves its group, handing what it owns in the store to the oldest member
        // that stays (_store_hand_over); the last to leave frees it - the store with every entry's
        // hook run once, the registries, and the text context where the group made it.
        static void _share_leave(_context_t *state)
        {
            _share_t *share = state->share;
            if (!share)
            {
                return; // a context whose create failed before it had one
            }
            _store_hand_over(state, _heir(state));
            state->share = nullptr;
            lock(share->mutex);
            uint32_t staying = --share->members;
            if (share->open == state->context_id)
            {
                share->open = 0; // destroyed with its frame open
            }
            unlock(share->mutex);
            if (staying > 0)
            {
                return;
            }
            _store_free(share);
            _styles_free(share);
            list_free(&share->endings); // (each member gave back what it read as it went: `_drag_forget` at its destroy)
            if (share->owns_text)
            {
                pyco::text::destroy(share->text);
            }
            pyco::destroy(share->mutex);
            free(share->allocator, share, sizeof(_share_t));
        }

        context_t create(const description_t &description)
        {
            allocator_t *allocator = description.allocator ? description.allocator : allocator_default();
            backend_t backend = backend_t::software;
            if (!_resolve_backend(description, &backend))
            {
                return {};
            }
            // **A group's**: asked before anything is made, so a refusal leaves
            // nothing behind. A face is a handle of one text context, and the registries hold faces,
            // so a context drawing with another text context could not draw the group's skin.
            _context_t *group = nullptr;
            if (handle_is_valid(description.share.handle))
            {
                group = _context(description.share);
                if (!group)
                {
                    set_error("ui: create: `share` names no context");
                    return {};
                }
                if (pyco::text::is_valid(description.text) && description.text.handle.value != group->share->text.handle.value)
                {
                    set_error("ui: create: a context shares the text context of the one it shares, and was given another");
                    return {};
                }
            }
            if (!registry.contexts.items)
            {
                pool_init(&registry.contexts, allocator_default(), handle_type_t::ui_context, MAXIMUM_CONTEXTS);
            }
            handle_t handle = pool_alloc(&registry.contexts);
            if (!handle_is_valid(handle))
            {
                set_error("ui: create: too many contexts (MAXIMUM_CONTEXTS = %u)", MAXIMUM_CONTEXTS);
                return {};
            }
            _context_t *state = pool_get(&registry.contexts, handle);
            state->self = {handle};
            state->context_id = handle_index(handle) + 1;
            state->allocator = allocator;
            state->mutex = mutex_create();
            pool_init(&state->builders, allocator, handle_type_t::ui_builder, BUILDER_POOL_SIZE, state->context_id);
            for (uint32_t frame_index = 0; frame_index < 2; frame_index++)
            {
                arena_init(&state->frames[frame_index].arena, allocator, FRAME_ARENA_BLOCK_SIZE);
            }
            for (uint32_t slot = 0; slot < ARENA_POOL_SIZE; slot++)
            {
                arena_init(&state->arenas[slot], allocator, SUBTREE_ARENA_BLOCK_SIZE);
                state->free_arenas[slot] = ARENA_POOL_SIZE - 1 - slot; // so slot 0 is handed out first
            }
            state->free_arena_count = ARENA_POOL_SIZE;
            state->window = description.window;
            application::_menu_role_hook_set(_menu_role_taken); // the ui's answer for Edit's roles, the process's: set again at every making
            state->backend = backend;
#if !defined(PYCO_NO_GRAPHICS)
            state->graphics = description.graphics;
#endif
            state->size = {description.size.x > 0.0f ? description.size.x : DEFAULT_ROOT_WIDTH, description.size.y > 0.0f ? description.size.y : DEFAULT_ROOT_HEIGHT};
            state->requested_scale = description.scale > 0.0f ? description.scale : 0.0f;
            state->scale = 1.0f;
            state->scrollbar_width = DEFAULT_SCROLLBAR_WIDTH;
            if (group)
            {
                state->share = group->share;
                lock(state->share->mutex);
                state->member = state->share->joined++;
                state->share->members++;
                unlock(state->share->mutex);
                state->seed = _member_seed(state->member);
            }
            else
            {
                state->share = allocate_struct<_share_t>(allocator);
                *state->share = {};
                state->share->allocator = allocator;
                state->share->members = 1;
                state->share->joined = 1;
                state->share->mutex = mutex_create();
                state->share->requested_preset = description.theme;
                state->share->requested_theme = theme_tokens(description.theme);
                state->share->motion_scale = 1.0f;
                _store_init(state->share);
                _styles_init(state->share);
                if (pyco::text::is_valid(description.text))
                {
                    state->share->text = description.text;
                }
                else
                {
                    state->share->text = pyco::text::create({.allocator = allocator});
                    state->share->owns_text = true;
                }
            }
            lock(state->share->mutex);
            state->theme = state->share->requested_theme; // the group's, which for a context in no group is its description's
            state->theme_preset = state->share->requested_preset;
            state->theme_applied = state->share->theme_version;
            unlock(state->share->mutex);
            map_init(&state->logged, allocator);
            state->active = true;
            state->scroll_kind = register_state({handle}, "scroll", sizeof(_scroll_state_t), alignof(_scroll_state_t), state_lifetime_t::persistent);
            _motion_init(state);
            state->text = state->share->text;
            pyco::text::_consumer(state->text, true);
            state->default_font = description.font;
            state->jobs = description.jobs;
            state->no_blur_on_click_outside = description.no_blur_on_click_outside;
            // gamepad_navigation implies spatial_navigation: a pad with nothing to walk is a pad
            // that does nothing, so the two cannot be set apart.
            state->spatial_navigation_requested = description.spatial_navigation;
            state->gamepad_navigation = description.gamepad_navigation;
            state->spatial_navigation = description.spatial_navigation || description.gamepad_navigation;
            state->no_cursor_changes = description.no_cursor_changes;
            _input_init(state);
            _inspector_init(state, description);
            bool ready = pyco::text::is_valid(state->text);
            if (ready)
            {
                state->default_face = pyco::text::builtin_face(state->text, description.font);
                ready = handle_is_valid(state->default_face.handle);
            }
            ready = ready && _checkerboard_init(state);
            if (ready)
            {
#if !defined(PYCO_NO_GRAPHICS)
                ready = backend == backend_t::gpu ? _gpu_init(state) : _software_init(state);
#else
                ready = _software_init(state);
#endif
            }
            if (!ready)
            {
                state->active = false;
                destroy({handle});
                return {};
            }
            log_debug("ui: core context %u created (%s backend)", state->context_id, backend == backend_t::gpu ? "gpu" : "software");
            // **A context owes its first frame**: `next_frame` says so until its first
            // `end`, and a loop that is up is asked for the turn it is drawn in - a hidden window has no
            // event to bring one, and a window made outside every frame has nothing else to ask.
            if (state->hooked && !application::_window_unseen(state->window))
            {
                application::request_frame(0.0);
            }
            return {handle};
        }

        void destroy(context_t context)
        {
            _context_t *state = pool_get(&registry.contexts, context.handle);
            if (!state)
            {
                return;
            }
            PYCO_ASSERT(is_main_thread());
#if !defined(PYCO_NO_GRAPHICS)
            _gpu_free(state);
#endif
            _software_free(state);
            _checkerboard_free(state);
            _input_free(state);
            _leader_free(state);
            _text_frame_release(state);
            pyco::text::_consumer(state->text, false); // before the group's last member may destroy the text context
            for (uint32_t frame_index = 0; frame_index < 2; frame_index++)
            {
                arena_free(&state->frames[frame_index].arena);
            }
            for (uint32_t slot = 0; slot < ARENA_POOL_SIZE; slot++)
            {
                arena_free(&state->arenas[slot]);
            }
            pool_free(&state->builders);
            _motion_free(state);
            _share_leave(state);
            map_free(&state->logged);
            pyco::destroy(state->mutex);
            log_debug("ui: core context %u destroyed", state->context_id);
            pool_release(&registry.contexts, context.handle); // zeroes the slot: active is false again
        }

        bool is_valid(context_t context)
        {
            return _context(context) != nullptr;
        }

        backend_t backend(context_t context)
        {
            _context_t *state = _context(context);
            return state ? state->backend : backend_t::software;
        }

        pyco::text::context_t text_context(context_t context)
        {
            _context_t *state = _context(context);
            return state ? state->text : pyco::text::context_t{};
        }

        void _text_frame_release(_context_t *state)
        {
            if (state->text_frame_held)
            {
                pyco::text::end_frame(state->text);
                state->text_frame_held = false;
            }
        }

        float32_t _default_font_size(const theme_t &theme)
        {
            if (theme.font_size > 0.0f)
            {
                return theme.font_size;
            }
            return DEFAULT_FONT_SIZE; // no built-in face is a pixel font, so none of them wants a size of its own
        }

        void set_theme(context_t context, const theme_t &theme)
        {
            _context_t *state = _context(context);
            if (!state)
            {
                set_error("ui: set_theme: invalid context");
                return;
            }
            // **A font size that is no size is the theme's unset**: 0 means the default face's natural size,
            // and a size not finite is none - said, and read as that, never handed to the text as it is.
            theme_t taken = theme;
            if (!isfinite(taken.font_size))
            {
                set_error("ui: set_theme: a font size of %g is no size: the default face's natural size stands", (double)taken.font_size);
                taken.font_size = 0.0f;
            }
            // The group's, under its mutex: a part begun between two frames copies the request
            // under it (begin_subtree), and each member's begin applies it under it.
            lock(state->share->mutex);
            state->share->requested_theme = taken;
            state->share->theme_version++;
            // A block of tokens is not a preset, so nothing resets the app's own tokens to
            // follow it - including a reset a preset asked for and the next begin has not
            // fired yet, which would otherwise land on top of what theme_load just read.
            state->share->theme_reset_pending = false;
            unlock(state->share->mutex);
            // The named styles a file bound to the tokens follow them now, as a sheet registered again
            // moves its sprites: the records are the group's, and so is this request.
            _styles_resolve_tokens(state, taken);
        }

        void set_theme(context_t context, theme_preset_t preset)
        {
            _context_t *state = _context(context);
            if (!state)
            {
                set_error("ui: set_theme: invalid context");
                return;
            }
            theme_t tokens = theme_tokens(preset);
            lock(state->share->mutex); // as above
            state->share->requested_preset = preset;
            state->share->requested_theme = tokens;
            state->share->theme_version++;
            state->share->theme_reset_pending = true; // an app's own tokens follow a preset, at the first begin the preset lands in
            unlock(state->share->mutex);
            _styles_resolve_tokens(state, tokens); // as above
        }

        theme_t theme(context_t context)
        {
            _context_t *state = _context(context);
            if (!state)
            {
                return theme_tokens(theme_preset_t::default_theme);
            }
            // What was set, applied or not: the group's request is always the newest tokens there
            // are, a member's frame copy being that request as its last begin found it.
            lock(state->share->mutex);
            theme_t tokens = state->share->requested_theme;
            unlock(state->share->mutex);
            return tokens;
        }

        void set_scale(context_t context, float32_t scale)
        {
            _context_t *state = _context(context);
            if (!state)
            {
                set_error("ui: set_scale: invalid context");
                return;
            }
            state->requested_scale = scale > 0.0f ? scale : 0.0f;
        }

        state_kind_t _scroll_kind(context_t context)
        {
            _context_t *state = _context(context);
            return state ? state->scroll_kind : state_kind_t{};
        }

        // Declared in `ui` because graphics::claim asks it - the two modules refuse each other's
        // window through this one question and neither knows anything else about the other.
        bool _owns_window(application::window_t window)
        {
            if (!registry.contexts.items || !handle_is_valid(window.handle))
            {
                return false;
            }
            for (uint32_t slot = 0; slot < registry.contexts.capacity; slot++)
            {
                const _context_t *state = &registry.contexts.items[slot];
                if (state->active && state->backend == backend_t::software && handle_equals(state->window.handle, window.handle))
                {
                    return true;
                }
            }
            return false;
        }

#if !defined(PYCO_NO_GRAPHICS)
        void _window_not_drawn(application::window_t window)
        {
            if (!registry.contexts.items || !handle_is_valid(window.handle))
            {
                return;
            }
            for (uint32_t slot = 0; slot < registry.contexts.capacity; slot++)
            {
                _context_t *state = &registry.contexts.items[slot];
                if (state->active && handle_equals(state->window.handle, window.handle))
                {
                    _text_frame_release(state);
                }
            }
        }
#endif
    } // namespace ui
} // namespace pyco
