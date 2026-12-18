// pyco_base/src/nodes/transform.cpp - the transform aspects and their propagation: the first clients of
// an ordered aspect, written on the aspect the way an app's would be. An aspect
// stores a local, its composed matrix, the world matrix, a state byte and a per-update mark; an
// update sweeps the rows with the parent always behind the cursor, recomposing a node whose local
// changed - or whose ancestry tick is after its last reading - and every node under one that moved,
// and lists the movers. With nothing changed since that reading it returns at once.
// Two aspects on the one loop: "transform" (a TRS in space, matrix4_t) and
// "transform2" (a TRS in the plane, the shapes module's 2 x 3 affine).

#include "internal.h"

namespace pyco
{
    namespace nodes
    {
        // ---- what differs between space and the plane ---------------------------------------------------------

        static matrix4_t _compose(const transform_t &local) { return matrix4_compose(local.position, local.rotation, local.scale); }

        // the scale, then the rotation, then the translation: x' = R (S x) + P
        static shapes::transform_t _compose(const transform2_t &local)
        {
            float32_t cosine = cosf(local.rotation);
            float32_t sine = sinf(local.rotation);
            return {cosine * local.scale.x, sine * local.scale.x, -sine * local.scale.y, cosine * local.scale.y, local.position.x, local.position.y};
        }

        static matrix4_t _world(const matrix4_t &parent_world, const matrix4_t &local) { return matrix4_multiply_affine(parent_world, local); }

        static shapes::transform_t _world(const shapes::transform_t &parent_world, const shapes::transform_t &local)
        {
            return shapes::transform_multiply(local, parent_world); // the local first, then the parent's world
        }

        // ---- registration ------------------------------------------------------------------------------------

        // The aspect, which describes its own columns: the local a structure of its parts, the matrices
        // by their kind and read-only, the state and the mark transient - runtime state a saver skips.
        static aspect_t _register(tree_t *tree, _transform_state_t *kind, bool plane)
        {
            if (kind->aspect != 0)
            {
                return {kind->aspect};
            }
            transform_t identity = transform_identity();
            matrix4_t identity_matrix = matrix4_identity();
            transform2_t identity2 = transform2_identity();
            shapes::transform_t identity_matrix2 = shapes::transform_identity();
            uint32_t local_size = plane ? (uint32_t)sizeof(transform2_t) : (uint32_t)sizeof(transform_t);
            uint32_t local_alignment = plane ? (uint32_t)alignof(transform2_t) : (uint32_t)alignof(transform_t);
            uint32_t matrix_size = plane ? (uint32_t)sizeof(shapes::transform_t) : (uint32_t)sizeof(matrix4_t);
            uint32_t matrix_alignment = plane ? (uint32_t)alignof(shapes::transform_t) : (uint32_t)alignof(matrix4_t);
            const void *local_default = plane ? (const void *)&identity2 : (const void *)&identity;
            const void *matrix_default = plane ? (const void *)&identity_matrix2 : (const void *)&identity_matrix;
            value_kind_t matrix_kind = plane ? value_kind_t::transform2x3 : value_kind_t::matrix4;
            aspect_builder_t builder = begin_aspect(tree, plane ? "transform2" : "transform", aspect_order_t::parent_first);
            uint8_t dirty = TRANSFORM_DIRTY;
            kind->local = add_column(&builder, "local", local_size, local_alignment, value_kind_t::structure, local_default);
            kind->local_matrix = add_column(&builder, "local_matrix", matrix_size, matrix_alignment, matrix_kind, matrix_default);
            kind->world_matrix = add_column(&builder, "world_matrix", matrix_size, matrix_alignment, matrix_kind, matrix_default);
            kind->state = add_column(&builder, "state", 1, 1, value_kind_t::uint8, &dirty);
            kind->moved = add_column(&builder, "moved", 1, 1, value_kind_t::uint8, nullptr);
            // the members say their steps: a tool's notch where the field's own would be a thousandth - a
            // plane's position in whole units, a space's in tenths, a scale in tenths, a rotation in degrees
            column_description_t position_said = {};
            position_said.description = plane ? "in the parent's plane" : "in the parent's space";
            position_said.step = plane ? 1.0 : 0.1;
            column_description_t rotation_said = {};
            rotation_said.step = 1.0; // degrees: a plane's angle is COLUMN_ANGLE, a quaternion is always shown as angles
            column_description_t scale_said = {};
            scale_said.description = "along each axis; 1 is the parent's";
            scale_said.step = 0.1;
            if (plane)
            {
                rotation_said.description = "about the plane's normal, in radians, shown in degrees";
                rotation_said.flags = COLUMN_ANGLE;
                add_member(&builder, kind->local, "position", offsetof(transform2_t, position), sizeof(vector2_t), value_kind_t::vector2, position_said);
                add_member(&builder, kind->local, "rotation", offsetof(transform2_t, rotation), sizeof(float32_t), value_kind_t::float32, rotation_said);
                add_member(&builder, kind->local, "scale", offsetof(transform2_t, scale), sizeof(vector2_t), value_kind_t::vector2, scale_said);
            }
            else
            {
                rotation_said.description = "a quaternion, shown as angles about x, y and z in degrees";
                add_member(&builder, kind->local, "position", offsetof(transform_t, position), sizeof(vector3_t), value_kind_t::vector3, position_said);
                add_member(&builder, kind->local, "rotation", offsetof(transform_t, rotation), sizeof(quaternion_t), value_kind_t::quaternion, rotation_said);
                add_member(&builder, kind->local, "scale", offsetof(transform_t, scale), sizeof(vector3_t), value_kind_t::vector3, scale_said);
            }
            column_description_t local_said = {};
            local_said.description = plane ? "the pose in the parent's plane: position, rotation in radians, scale" : "the pose in the parent's space: position, rotation, scale";
            set_column_description(&builder, kind->local, local_said);
            column_description_t matrix_said = {};
            matrix_said.flags = COLUMN_READ_ONLY;
            matrix_said.description = "the local composed";
            set_column_description(&builder, kind->local_matrix, matrix_said);
            matrix_said.description = "the world, after the last update";
            set_column_description(&builder, kind->world_matrix, matrix_said);
            column_description_t state_said = {};
            state_said.flags = COLUMN_TRANSIENT | COLUMN_READ_ONLY; // a hand that clears TRANSFORM_DIRTY breaks the update
            state_said.description = "TRANSFORM_DIRTY and TRANSFORM_STATIC";
            set_column_description(&builder, kind->state, state_said);
            state_said.description = "moved by the last update";
            set_column_description(&builder, kind->moved, state_said);
            aspect_t aspect = end_aspect(&builder);
            if (aspect.index == 0)
            {
                *kind = {}; // refused (an aspect of that name is the app's): nothing is half-registered
                return {};
            }
            kind->aspect = aspect.index;
            list_init(&kind->changed, tree->_state->allocator);
            list_init(&kind->changed_rows, tree->_state->allocator);
            return aspect;
        }

        aspect_t transform_aspect(tree_t *tree)
        {
            _tree_t *state = _state(tree);
            if (!state)
            {
                set_error("nodes: transform_aspect: the tree is not initialised");
                return {};
            }
            return _register(tree, &state->transform, false);
        }

        aspect_t transform2_aspect(tree_t *tree)
        {
            _tree_t *state = _state(tree);
            if (!state)
            {
                set_error("nodes: transform2_aspect: the tree is not initialised");
                return {};
            }
            return _register(tree, &state->transform2, true);
        }

        static void _kind_free(_transform_state_t *kind)
        {
            if (kind->aspect != 0)
            {
                list_free(&kind->changed);
                list_free(&kind->changed_rows);
            }
            *kind = {};
        }

        void _transform_free(_tree_t *state)
        {
            _kind_free(&state->transform);
            _kind_free(&state->transform2);
        }

        void _transforms_cleared(_tree_t *state)
        {
            _transform_state_t *kinds[] = {&state->transform, &state->transform2};
            for (uint32_t which = 0; which < PYCO_COUNT_OF(kinds); which++)
            {
                if (kinds[which]->aspect != 0)
                {
                    list_clear(&kinds[which]->changed);
                    list_clear(&kinds[which]->changed_rows);
                }
            }
        }

        void add_transform(type_builder_t *builder) { add_aspect(builder, transform_aspect(builder->_tree)); }

        void add_static_transform(type_builder_t *builder)
        {
            add_aspect(builder, transform_aspect(builder->_tree));
            builder->_static_transform = true;
        }

        void add_transform2(type_builder_t *builder) { add_aspect(builder, transform2_aspect(builder->_tree)); }

        // ---- a node's row ----------------------------------------------------------------------------------

        // the space's or the plane's state; null for a tree not initialised
        static _transform_state_t *_kind(tree_t *tree, bool plane)
        {
            _tree_t *state = _state(tree);
            return state ? (plane ? &state->transform2 : &state->transform) : nullptr;
        }

        // the row of a live node; NO_INDEX without the aspect
        static uint32_t _transform_row(tree_t *tree, node_t node, _transform_state_t *kind, _slot_t **out_slot)
        {
            _slot_t *slot = _slot(tree, node);
            if (!slot || kind->aspect == 0)
            {
                return NO_INDEX;
            }
            uint32_t position = _aspect_position(&tree->_state->types[slot->type], kind->aspect);
            if (position == NO_INDEX)
            {
                return NO_INDEX;
            }
            *out_slot = slot;
            return slot->aspect_row[position];
        }

        static _column_t *_transform_column(_tree_t *state, const _transform_state_t *kind, column_t column) { return &state->aspects[kind->aspect].columns[column.index - 1]; }

        // the columns a read door answers
        enum class _part_t : uint32_t
        {
            local = 0,
            world_matrix,
            state,
            moved,
        };

        static column_t _part_column(const _transform_state_t *kind, _part_t part)
        {
            switch (part)
            {
            case _part_t::local:
                return kind->local;
            case _part_t::world_matrix:
                return kind->world_matrix;
            case _part_t::state:
                return kind->state;
            case _part_t::moved:
                return kind->moved;
            }
            return kind->local;
        }

        // a column's bytes of a node's row; null without the aspect
        static uint8_t *_transform_bytes(tree_t *tree, node_t node, bool plane, _part_t part)
        {
            _transform_state_t *kind = _kind(tree, plane);
            _slot_t *slot = nullptr;
            uint32_t row = kind ? _transform_row(tree, node, kind, &slot) : NO_INDEX;
            return row == NO_INDEX ? nullptr : _row(_transform_column(tree->_state, kind, _part_column(kind, part)), row);
        }

        // the mutable door: the versions moved and the row marked to recompose, unless it is static
        static uint8_t *_local_door(tree_t *tree, node_t node, bool plane)
        {
            _transform_state_t *kind = _kind(tree, plane);
            _slot_t *slot = nullptr;
            uint32_t row = kind ? _transform_row(tree, node, kind, &slot) : NO_INDEX;
            if (row == NO_INDEX)
            {
                return nullptr;
            }
            _tree_t *state = tree->_state;
            slot->version++;
            state->types[slot->type].version++;
            uint8_t *row_state = _row(_transform_column(state, kind, kind->state), row);
            if (!(*row_state & TRANSFORM_STATIC)) // a static one bakes once and never self-dirties
            {
                *row_state |= TRANSFORM_DIRTY;
            }
            _column_t *local = _transform_column(state, kind, kind->local);
            local->version++;
            return _row(local, row);
        }

        void _transform_after_create(_tree_t *state, uint32_t slot_index)
        {
            _slot_t *slot = &state->slots[slot_index];
            _type_t *pool = &state->types[slot->type];
            if (!pool->static_transform || state->transform.aspect == 0)
            {
                return;
            }
            uint32_t position = _aspect_position(pool, state->transform.aspect);
            if (position != NO_INDEX)
            {
                *_row(_transform_column(state, &state->transform, state->transform.state), slot->aspect_row[position]) |= TRANSFORM_STATIC;
            }
        }

        transform_t *transform(tree_t *tree, node_t node) { return (transform_t *)_local_door(tree, node, false); }

        const transform_t *transform_const(tree_t *tree, node_t node) { return (const transform_t *)_transform_bytes(tree, node, false, _part_t::local); }

        const matrix4_t *world_matrix(tree_t *tree, node_t node) { return (const matrix4_t *)_transform_bytes(tree, node, false, _part_t::world_matrix); }

        transform2_t *transform2(tree_t *tree, node_t node) { return (transform2_t *)_local_door(tree, node, true); }

        const transform2_t *transform2_const(tree_t *tree, node_t node) { return (const transform2_t *)_transform_bytes(tree, node, true, _part_t::local); }

        const shapes::transform_t *world_matrix2(tree_t *tree, node_t node) { return (const shapes::transform_t *)_transform_bytes(tree, node, true, _part_t::world_matrix); }

        bool transform_changed(tree_t *tree, node_t node)
        {
            const uint8_t *moved = _transform_bytes(tree, node, false, _part_t::moved);
            return moved && *moved != 0;
        }

        bool transform2_changed(tree_t *tree, node_t node)
        {
            const uint8_t *moved = _transform_bytes(tree, node, true, _part_t::moved);
            return moved && *moved != 0;
        }

        // ---- the pose up the chain --------------------------------------------------------------------------

        static vector3_t _divided(vector3_t value, vector3_t by) { return {value.x / by.x, value.y / by.y, value.z / by.z}; }

        static bool _flat(vector3_t scale) { return scale.x == 0.0f || scale.y == 0.0f || scale.z == 0.0f; }

        // the inverse of a rotation, unit or not
        static quaternion_t _inverse(quaternion_t rotation)
        {
            float32_t length_squared = rotation.x * rotation.x + rotation.y * rotation.y + rotation.z * rotation.z + rotation.w * rotation.w;
            return {-rotation.x / length_squared, -rotation.y / length_squared, -rotation.z / length_squared, rotation.w / length_squared};
        }

        // `below` seen from the ancestor `above`: the position through its scale, rotation and translation, the rotations
        // multiplied, the scales multiplied
        static transform_t _under(const transform_t &above, const transform_t &below)
        {
            return {quaternion_rotate(above.rotation, above.scale * below.position) + above.position, quaternion_multiply(above.rotation, below.rotation), above.scale * below.scale};
        }

        bool world_pose(tree_t *tree, node_t node, vector3_t *out_position, quaternion_t *out_rotation)
        {
            transform_t world;
            bool carried = world_transform(tree, node, &world);
            if (out_position)
            {
                *out_position = carried ? world.position : vector3_t{0, 0, 0};
            }
            if (out_rotation)
            {
                *out_rotation = carried ? world.rotation : quaternion_identity();
            }
            return carried;
        }

        bool world_transform(tree_t *tree, node_t node, transform_t *out)
        {
            const transform_t *local = transform_const(tree, node);
            if (!local)
            {
                return false;
            }
            transform_t world = *local;
            for (node_t cursor = parent(tree, node); valid(tree, cursor); cursor = parent(tree, cursor))
            {
                const transform_t *ancestor = transform_const(tree, cursor);
                if (ancestor)
                {
                    world = _under(*ancestor, world);
                }
            }
            if (out)
            {
                *out = world;
            }
            return true;
        }

        // the first ancestor at or above `from` with a scale of 0 on an axis, {} for none
        static node_t _flat_above(tree_t *tree, node_t from)
        {
            for (node_t cursor = from; valid(tree, cursor); cursor = parent(tree, cursor))
            {
                const transform_t *ancestor = transform_const(tree, cursor);
                if (ancestor && _flat(ancestor->scale))
                {
                    return cursor;
                }
            }
            return {};
        }

        bool set_world_transform(tree_t *tree, node_t node, const transform_t &world)
        {
            if (!transform_const(tree, node))
            {
                set_error("nodes: set_world_transform: the node has no transform");
                return false;
            }
            if (valid(tree, _flat_above(tree, parent(tree, node))))
            {
                set_error("nodes: set_world_transform: an ancestor has a scale of 0, so no local gives that pose");
                return false;
            }
            // the ancestors with a transform, nearest first, by slot - the module's stack, on the tree's allocator, so any
            // thread that owns the tree may ask: undone from the topmost down, as they were applied from the nearest up
            _tree_t *state = tree->_state;
            _stack_t chain;
            _stack_init(&chain, state->allocator);
            for (node_t cursor = parent(tree, node); valid(tree, cursor); cursor = parent(tree, cursor))
            {
                if (transform_const(tree, cursor))
                {
                    _stack_push(&chain, handle_index(cursor.handle));
                }
            }
            transform_t local = world;
            quaternion_t rotation_above = quaternion_identity();
            vector3_t scale_above = {1, 1, 1};
            for (uint32_t position = chain.count; position > 0; position--)
            {
                const transform_t &ancestor = *transform_const(tree, _handle_at(state, chain.items[position - 1]));
                local.position = _divided(quaternion_rotate(_inverse(ancestor.rotation), local.position - ancestor.position), ancestor.scale);
                rotation_above = quaternion_multiply(rotation_above, ancestor.rotation);
                scale_above = scale_above * ancestor.scale;
            }
            _stack_free(&chain);
            local.rotation = quaternion_multiply(_inverse(rotation_above), world.rotation);
            local.scale = _divided(world.scale, scale_above);
            *transform(tree, node) = local;
            return true;
        }

        void attach_in_place(tree_t *tree, node_t child, node_t parent_node)
        {
            if (_state(tree) && !_unlocked(_state(tree), "attach_in_place"))
            {
                return;
            }
            transform_t world;
            if (!world_transform(tree, child, &world))
            {
                if (handle_is_valid(parent_node.handle))
                {
                    attach(tree, child, parent_node); // no transform: there is no pose to keep
                }
                else
                {
                    detach(tree, child);
                }
                return;
            }
            node_t flat = handle_is_valid(parent_node.handle) && valid(tree, parent_node) ? _flat_above(tree, parent_node) : node_t{};
            if (valid(tree, flat))
            {
                set_error("nodes: attach_in_place: a scale of 0 at or above the parent, so no local keeps the pose: not attached");
                return;
            }
            if (handle_is_valid(parent_node.handle))
            {
                attach(tree, child, parent_node);
                if (!equals(parent(tree, child), parent_node))
                {
                    return; // refused, and said, by attach
                }
            }
            else
            {
                detach(tree, child);
            }
            set_world_transform(tree, child, world);
        }

        // ---- static ------------------------------------------------------------------------------------

        void set_static(tree_t *tree, node_t node, bool wanted)
        {
            _transform_state_t *kind = _kind(tree, false);
            _slot_t *slot = nullptr;
            uint32_t row = kind ? _transform_row(tree, node, kind, &slot) : NO_INDEX;
            if (row == NO_INDEX)
            {
                set_error("nodes: set_static: the node has no transform");
                return;
            }
            _tree_t *state = tree->_state;
            uint8_t *row_state = _row(_transform_column(state, kind, kind->state), row);
            bool currently = (*row_state & TRANSFORM_STATIC) != 0;
            if (currently == wanted)
            {
                return;
            }
            if (wanted)
            {
                *row_state |= TRANSFORM_STATIC;
            }
            else
            {
                // back to dynamic: recomposed once, so a mutation made while frozen takes effect
                *row_state &= (uint8_t)~TRANSFORM_STATIC;
                *row_state |= TRANSFORM_DIRTY;
            }
            _transform_column(state, kind, kind->state)->version++; // what the idle return reads
            slot->version++;
        }

        bool is_static(tree_t *tree, node_t node)
        {
            const uint8_t *row_state = _transform_bytes(tree, node, false, _part_t::state);
            return row_state && (*row_state & TRANSFORM_STATIC) != 0;
        }

        // ---- the sweep -------------------------------------------------------------------------------------

        template <typename local_t, typename matrix_t>
        static void _update(tree_t *tree, _transform_state_t *kind)
        {
            _tree_t *state = tree->_state;
            order_aspect(tree, {kind->aspect}); // ordered first; a repack moves rows_version
            _aspect_t *aspect = &state->aspects[kind->aspect];
            if (aspect->order_dirty)
            {
                return; // a repack owed inside a clone's hook, under its lock: refused, and said, by order_aspect
            }
            uint8_t *moved = aspect->columns[kind->moved.index - 1].data;
            uint32_t local_version = aspect->columns[kind->local.index - 1].version;
            uint32_t state_version = aspect->columns[kind->state.index - 1].version;
            // nothing written through a door or touched, no row added, removed or moved, and no stamp since the last
            // reading (a stamp after a reading steps the tick): nothing can have moved, so only the last update's marks go -
            // asked of the aspect itself, so the idle return builds no view
            if (kind->swept && local_version == kind->seen_local_version && state_version == kind->seen_state_version && aspect->rows_version == kind->seen_rows_version && state->tick == kind->seen_tick)
            {
                for (uint32_t index = 0; index < kind->changed_rows.length; index++)
                {
                    moved[kind->changed_rows.data[index]] = 0;
                }
                list_clear(&kind->changed);
                list_clear(&kind->changed_rows);
                return;
            }
            aspect_view_t rows = aspect_view(tree, {kind->aspect});
            uint32_t since = kind->swept ? kind->seen_tick : 0; // a first update sees every row
            local_t *locals = (local_t *)rows.columns[kind->local.index - 1];
            matrix_t *local_matrices = (matrix_t *)rows.columns[kind->local_matrix.index - 1];
            matrix_t *world_matrices = (matrix_t *)rows.columns[kind->world_matrix.index - 1];
            uint8_t *states = (uint8_t *)rows.columns[kind->state.index - 1];
            list_clear(&kind->changed);
            list_clear(&kind->changed_rows);
            list_reserve(&kind->changed, rows.count); // no growth inside the sweep
            list_reserve(&kind->changed_rows, rows.count);
            // parent first: a row's parent is at a lower row, so its `moved` was written before the row is reached
            for (uint32_t row = 0; row < rows.count; row++)
            {
                uint32_t parent_row = rows.parents[row];
                bool parent_moved = parent_row != NO_INDEX && moved[parent_row] != 0;
                bool self_dirty = (states[row] & TRANSFORM_DIRTY) != 0 || tick_after(rows.ancestry_ticks[row], since);
                if (self_dirty || parent_moved)
                {
                    if (self_dirty)
                    {
                        local_matrices[row] = _compose(locals[row]);
                        states[row] &= (uint8_t)~TRANSFORM_DIRTY;
                    }
                    world_matrices[row] = parent_row != NO_INDEX ? _world(world_matrices[parent_row], local_matrices[row]) : local_matrices[row];
                    moved[row] = 1;
                    list_push(&kind->changed, rows.handles[row]);
                    list_push(&kind->changed_rows, row);
                }
                else
                {
                    moved[row] = 0;
                }
            }
            kind->seen_local_version = local_version;
            kind->seen_state_version = state_version;
            kind->seen_rows_version = rows.rows_version;
            kind->seen_tick = change_tick(tree);
            kind->swept = true;
        }

        void update_transforms(tree_t *tree)
        {
            _transform_state_t *kind = _kind(tree, false);
            if (kind && kind->aspect != 0)
            {
                _update<transform_t, matrix4_t>(tree, kind);
            }
        }

        void update_transforms2(tree_t *tree)
        {
            _transform_state_t *kind = _kind(tree, true);
            if (kind && kind->aspect != 0)
            {
                _update<transform2_t, shapes::transform_t>(tree, kind);
            }
        }

        static const node_t *_changed(tree_t *tree, bool plane, uint32_t *out_count)
        {
            _transform_state_t *kind = _kind(tree, plane);
            bool any = kind && kind->aspect != 0;
            if (out_count)
            {
                *out_count = any ? kind->changed.length : 0;
            }
            return any ? kind->changed.data : nullptr;
        }

        const node_t *changed_transforms(tree_t *tree, uint32_t *out_count) { return _changed(tree, false, out_count); }

        const node_t *changed_transforms2(tree_t *tree, uint32_t *out_count) { return _changed(tree, true, out_count); }

        // ---- the bulk view -----------------------------------------------------------------------------------

        transform_view_t transform_view(tree_t *tree)
        {
            _transform_state_t *kind = _kind(tree, false);
            if (!kind || kind->aspect == 0)
            {
                return {};
            }
            aspect_view_t rows = aspect_view(tree, {kind->aspect});
            transform_view_t view = {};
            view.locals = (transform_t *)rows.columns[kind->local.index - 1];
            view.local_matrices = (const matrix4_t *)rows.columns[kind->local_matrix.index - 1];
            view.world_matrices = (const matrix4_t *)rows.columns[kind->world_matrix.index - 1];
            view.states = (uint8_t *)rows.columns[kind->state.index - 1];
            view.moved = (const uint8_t *)rows.columns[kind->moved.index - 1];
            view.handles = rows.handles;
            view.parents = rows.parents;
            view.count = rows.count;
            view.local = kind->local;
            return view;
        }
    } // namespace nodes
} // namespace pyco
