// pyco_base/src/nodes/aspects.cpp - an aspect is a set of columns compacted to the nodes whose type
// opted in, with an owner back-map, the join to each row's type row, and an order.
// Storage and order only: nothing here sweeps the rows, a client fetches typed
// pointers from the view once and writes its own loop.
//
// The order. An ordered aspect is in order or marked. In order, `parents` is right for every row
// and the kind's rule holds; marked, the rows are packed and each node's row is known, and nothing
// is claimed of `parents` or the order until the next view repacks. Every path below may give up at
// any point by marking the aspect - that is what makes each of them simple to get right:
// - parent_first is kept: a create appends a row with no parent; a node given a new parent has its
//   `parents` written by the walk the hierarchy already makes, parents first, and a row whose
//   parent's row is now after it is appended again; a removal fills its hole so the rule holds.
//   The upkeep since the last view - rows moved, and the parents rewritten below a moved row - is
//   counted, and past half the rows plus ORDER_REPAIR_SLACK the aspect is marked: between two views
//   it never costs more than about the repack it replaces. A reparent's own `parents` write is the
//   walk's and counts nothing, so a build that is in order stays so whatever its size.
// - subtree is rebuilt: a create appends (a new root is last in pre-order), and any other change of
//   shape under one of its rows marks it, for one walk of the whole tree at the next view.
// One function moves a row - `_move_row`, every column, the side arrays, the owner's row and the
// join - and the swap of a removal, the repairs and nothing else call it; the repack applies its
// permutation with the same bookkeeping.

#include "internal.h"

namespace pyco
{
    namespace nodes
    {
        // The repack's columns: one scratch block a repack, each column gathered into it and swapped in where the widths
        // match, against fresh arrays a column (both measured at 100 100 rows).
        constexpr bool REPACK_THROUGH_SCRATCH = true; // 2881 against 3422 us at 100 100 transform rows

        uint32_t _aspect_position(const _type_t *type, uint32_t aspect)
        {
            for (uint32_t position = 0; position < type->aspect_count; position++)
            {
                if (type->aspects[position] == aspect)
                {
                    return position;
                }
            }
            return NO_INDEX;
        }

        static void _ensure_aspect_rows(_tree_t *state, _aspect_t *aspect, uint32_t needed)
        {
            if (needed <= aspect->capacity)
            {
                return;
            }
            uint32_t new_capacity = aspect->capacity == 0 ? 256 : aspect->capacity * 2;
            while (new_capacity < needed)
            {
                new_capacity *= 2;
            }
            allocator_t *allocator = state->allocator;
            size_t old_count = aspect->capacity;
            size_t new_count = new_capacity;
            _columns_ensure(allocator, aspect->columns, aspect->facts, aspect->column_count, aspect->count, aspect->capacity, new_capacity);
            aspect->row_handle = (node_t *)_grow(allocator, aspect->row_handle, old_count * sizeof(node_t), new_count * sizeof(node_t), alignof(node_t));
            aspect->row_slot = (uint32_t *)_grow(allocator, aspect->row_slot, old_count * sizeof(uint32_t), new_count * sizeof(uint32_t), alignof(uint32_t));
            aspect->parents = (uint32_t *)_grow(allocator, aspect->parents, old_count * sizeof(uint32_t), new_count * sizeof(uint32_t), alignof(uint32_t));
            aspect->ancestry_ticks = (uint32_t *)_grow(allocator, aspect->ancestry_ticks, old_count * sizeof(uint32_t), new_count * sizeof(uint32_t), alignof(uint32_t));
            aspect->owner_types = (type_t *)_grow(allocator, aspect->owner_types, old_count * sizeof(type_t), new_count * sizeof(type_t), alignof(type_t));
            aspect->owner_rows = (uint32_t *)_grow(allocator, aspect->owner_rows, old_count * sizeof(uint32_t), new_count * sizeof(uint32_t), alignof(uint32_t));
            aspect->enabled = (uint8_t *)_grow(allocator, aspect->enabled, old_count, new_count, 1);
            if (aspect->order == aspect_order_t::subtree)
            {
                aspect->subtree_ends = (uint32_t *)_grow(allocator, aspect->subtree_ends, old_count * sizeof(uint32_t), new_count * sizeof(uint32_t), alignof(uint32_t));
            }
            aspect->capacity = new_capacity;
        }

        // ---- the one mover, and what the order's upkeep is made of ------------------------------------------------------

        // Row `from` to the free place `to`: every column, the side arrays, the owner's row in its slot and in its type's
        // join, and the aspect's rows_version. What names `from` in `parents` is the caller's.
        static void _move_row(_tree_t *state, uint32_t aspect_index, uint32_t from, uint32_t to)
        {
            _aspect_t *aspect = &state->aspects[aspect_index];
            _columns_copy_row(aspect->columns, aspect->column_count, to, aspect->columns, from);
            aspect->row_slot[to] = aspect->row_slot[from];
            aspect->row_handle[to] = aspect->row_handle[from];
            aspect->parents[to] = aspect->parents[from];
            aspect->ancestry_ticks[to] = aspect->ancestry_ticks[from];
            aspect->owner_types[to] = aspect->owner_types[from];
            aspect->owner_rows[to] = aspect->owner_rows[from];
            aspect->enabled[to] = aspect->enabled[from];
            if (aspect->subtree_ends)
            {
                aspect->subtree_ends[to] = aspect->subtree_ends[from];
            }
            _slot_t *owner = &state->slots[aspect->row_slot[to]];
            _type_t *pool = &state->types[owner->type];
            uint32_t position = _aspect_position(pool, aspect_index);
            owner->aspect_row[position] = to;
            pool->aspect_rows[position][aspect->owner_rows[to]] = to;
            aspect->rows_version++;
        }

        static uint32_t _repair_limit(const _aspect_t *aspect) { return aspect->count / 2 + ORDER_REPAIR_SLACK; }

        // the row of the nearest ancestor carrying the aspect, following the parent chain through
        // nodes that do not carry it - those are transparent to a client's propagation
        static uint32_t _nearest_row(_tree_t *state, uint32_t aspect_index, uint32_t owner)
        {
            for (uint32_t parent_index = state->slots[owner].parent; _index_alive(state, parent_index); parent_index = state->slots[parent_index].parent)
            {
                _slot_t *parent_slot = &state->slots[parent_index];
                uint32_t position = _aspect_position(&state->types[parent_slot->type], aspect_index);
                if (position != NO_INDEX)
                {
                    return parent_slot->aspect_row[position];
                }
            }
            return NO_INDEX;
        }

        // The node's nearest descendants carrying the aspect - through the hierarchy, past those that do not - name
        // `row` as their parent; how many were written.
        static uint32_t _rewrite_below(_tree_t *state, uint32_t aspect_index, uint32_t slot_index, uint32_t row)
        {
            _aspect_t *aspect = &state->aspects[aspect_index];
            uint32_t written = 0;
            _stack_t stack;
            _stack_init(&stack, state->allocator);
            for (uint32_t child = state->slots[slot_index].first_child; child != NO_INDEX; child = state->slots[child].next_sibling)
            {
                _stack_push(&stack, child);
            }
            while (stack.count > 0)
            {
                uint32_t index = stack.items[--stack.count];
                _slot_t *slot = &state->slots[index];
                uint32_t position = _aspect_position(&state->types[slot->type], aspect_index);
                if (position != NO_INDEX)
                {
                    aspect->parents[slot->aspect_row[position]] = row;
                    written++;
                    continue;
                }
                for (uint32_t child = slot->first_child; child != NO_INDEX; child = state->slots[child].next_sibling)
                {
                    _stack_push(&stack, child);
                }
            }
            _stack_free(&stack);
            return written;
        }

        // The row at `hole` leaves. For parent_first in order the hole is filled so the rule holds: the last row has no
        // row after it, so nothing of the aspect under it; its ancestors after the hole form a chain, the topmost moves
        // into the hole, each next one into the place the one above left, the last row into the last place left, and the
        // rows naming a chain row above the last are rewritten. No row names `hole` when this is called - destroy
        // re-homes the node's children first - and nothing reads what names the last: for an append-again's, the last is
        // the node appended, inside `_structure_changed`'s walk, and its descendants are visited after it, each given its
        // parent's row then (a rewrite of them here was a walk of the subtree spent for nothing).
        static void _remove_row(_tree_t *state, uint32_t aspect_index, uint32_t hole)
        {
            _aspect_t *aspect = &state->aspects[aspect_index];
            uint32_t last = aspect->count - 1;
            if (aspect->order == aspect_order_t::subtree)
            {
                aspect->order_dirty = true; // a removal moves every subtree's end after it
            }
            if (hole == last)
            {
                aspect->count--;
                aspect->rows_version++;
                return;
            }
            if (aspect->order == aspect_order_t::parent_first && !aspect->order_dirty)
            {
                _stack_t chain; // bottom up: the last row, then its ancestors after the hole
                _stack_init(&chain, state->allocator);
                _stack_push(&chain, last);
                for (uint32_t parent_row = aspect->parents[last]; parent_row != NO_INDEX && parent_row > hole; parent_row = aspect->parents[parent_row])
                {
                    _stack_push(&chain, parent_row);
                }
                if (aspect->repair_spent + chain.count <= _repair_limit(aspect))
                {
                    uint32_t place = hole;
                    for (uint32_t link = chain.count; link > 0;)
                    {
                        link--;
                        uint32_t from = chain.items[link];
                        _move_row(state, aspect_index, from, place);
                        chain.items[link] = place; // where it is now
                        place = from;
                    }
                    aspect->count--; // the place left last is the last row's
                    uint32_t spent = chain.count;
                    for (uint32_t link = 1; link < chain.count; link++) // link 0 is the last row: nothing names it
                    {
                        uint32_t row = chain.items[link];
                        spent += _rewrite_below(state, aspect_index, aspect->row_slot[row], row);
                    }
                    aspect->repair_spent += spent;
                    aspect->repairs++;
                    aspect->rows_moved += chain.count;
                    if (aspect->repair_spent > _repair_limit(aspect))
                    {
                        aspect->order_dirty = true;
                    }
                    _stack_free(&chain);
                    return;
                }
                _stack_free(&chain);
                aspect->order_dirty = true; // the budget: this removal finishes as a plain swap, and the next view repacks
            }
            _move_row(state, aspect_index, last, hole);
            aspect->count--;
        }

        // ---- rows entering and leaving ------------------------------------------------------------------------------

        void _aspects_attach(_tree_t *state, uint32_t slot_index)
        {
            _slot_t *slot = &state->slots[slot_index];
            _type_t *pool = &state->types[slot->type];
            for (uint32_t position = 0; position < pool->aspect_count; position++)
            {
                _aspect_t *aspect = &state->aspects[pool->aspects[position]];
                _ensure_aspect_rows(state, aspect, aspect->count + 1);
                // a create's node is the last root: a row with no parent at the end is in order for every kind
                uint32_t row = aspect->count++;
                aspect->row_slot[row] = slot_index;
                aspect->row_handle[row] = _handle_at(state, slot_index);
                aspect->parents[row] = NO_INDEX;
                aspect->ancestry_ticks[row] = _stamp(state);
                aspect->owner_types[row] = {slot->type};
                aspect->owner_rows[row] = slot->row;
                aspect->enabled[row] = _enabled_here(slot->flags) ? 1 : 0;
                if (aspect->subtree_ends)
                {
                    aspect->subtree_ends[row] = row + 1;
                }
                _columns_stamp(aspect->columns, aspect->column_count, row);
                slot->aspect_row[position] = row;
                pool->aspect_rows[position][slot->row] = row;
                aspect->rows_version++;
            }
        }

        void _aspects_detach(_tree_t *state, uint32_t slot_index)
        {
            _slot_t *slot = &state->slots[slot_index];
            _type_t *pool = &state->types[slot->type];
            for (uint32_t position = 0; position < pool->aspect_count; position++)
            {
                _remove_row(state, pool->aspects[position], slot->aspect_row[position]);
                slot->aspect_row[position] = NO_INDEX;
            }
        }

        void _aspects_type_row_moved(_tree_t *state, uint32_t slot_index)
        {
            _slot_t *slot = &state->slots[slot_index];
            _type_t *pool = &state->types[slot->type];
            for (uint32_t position = 0; position < pool->aspect_count; position++)
            {
                state->aspects[pool->aspects[position]].owner_rows[slot->aspect_row[position]] = slot->row;
                pool->aspect_rows[position][slot->row] = slot->aspect_row[position];
            }
        }

        void _aspects_reparented(_tree_t *state, uint32_t slot_index)
        {
            _type_t *pool = &state->types[state->slots[slot_index].type];
            for (uint32_t position = 0; position < pool->aspect_count; position++)
            {
                uint32_t aspect_index = pool->aspects[position];
                _aspect_t *aspect = &state->aspects[aspect_index];
                uint32_t row = state->slots[slot_index].aspect_row[position];
                aspect->ancestry_ticks[row] = _stamp(state);
                if (aspect->order == aspect_order_t::none || aspect->order_dirty)
                {
                    continue;
                }
                if (aspect->order == aspect_order_t::subtree)
                {
                    aspect->order_dirty = true;
                    continue;
                }
                uint32_t parent_row = _nearest_row(state, aspect_index, slot_index);
                aspect->parents[row] = parent_row; // a write the walk makes anyway: not upkeep, so not counted
                if (parent_row == NO_INDEX || parent_row < row)
                {
                    continue;
                }
                // its parent's row is after it: appended again, and the old row removed - so its descendants, met later
                // in the walk, find their parent before them or are appended again in turn
                if (aspect->repair_spent + 1 > _repair_limit(aspect))
                {
                    aspect->order_dirty = true;
                    continue;
                }
                _ensure_aspect_rows(state, aspect, aspect->count + 1);
                uint32_t again = aspect->count++;
                _move_row(state, aspect_index, row, again);
                aspect->repair_spent++;
                aspect->rows_moved++;
                _remove_row(state, aspect_index, row);
            }
        }

        void _aspects_sibling_moved(_tree_t *state, uint32_t slot_index)
        {
            if (state->subtree_aspects == 0)
            {
                return;
            }
            _stack_t stack;
            _stack_init(&stack, state->allocator);
            _stack_push(&stack, slot_index);
            while (stack.count > 0)
            {
                uint32_t index = stack.items[--stack.count];
                _type_t *pool = &state->types[state->slots[index].type];
                for (uint32_t position = 0; position < pool->aspect_count; position++)
                {
                    _aspect_t *aspect = &state->aspects[pool->aspects[position]];
                    if (aspect->order == aspect_order_t::subtree)
                    {
                        aspect->order_dirty = true;
                    }
                }
                for (uint32_t child = state->slots[index].first_child; child != NO_INDEX; child = state->slots[child].next_sibling)
                {
                    _stack_push(&stack, child);
                }
            }
            _stack_free(&stack);
        }

        uint64_t _aspect_bytes(const _aspect_t *aspect, uint32_t rows)
        {
            uint64_t per_row = sizeof(node_t) + 6 * sizeof(uint32_t) + 1; // handle, slot, parent, tick, owner type, owner row, enabled
            per_row += aspect->subtree_ends ? sizeof(uint32_t) : 0;
            for (uint32_t column_index = 0; column_index < aspect->column_count; column_index++)
            {
                per_row += aspect->columns[column_index].size;
            }
            return per_row * rows;
        }

        void _aspects_clear(_tree_t *state)
        {
            for (uint32_t aspect_index = 1; aspect_index < state->aspect_count; aspect_index++)
            {
                _aspect_t *aspect = &state->aspects[aspect_index];
                aspect->count = 0;
                aspect->rows_version++;
                aspect->order_dirty = false; // no rows: in order
                aspect->repair_spent = 0;
            }
        }

        void _aspects_trim(_tree_t *state)
        {
            allocator_t *allocator = state->allocator;
            for (uint32_t aspect_index = 1; aspect_index < state->aspect_count; aspect_index++)
            {
                _aspect_t *aspect = &state->aspects[aspect_index];
                if (aspect->capacity == aspect->count)
                {
                    continue;
                }
                size_t old_count = aspect->capacity;
                size_t new_count = aspect->count;
                if (new_count == 0)
                {
                    _columns_release_data(allocator, aspect->columns, aspect->column_count, aspect->capacity);
                }
                else
                {
                    _columns_ensure(allocator, aspect->columns, aspect->facts, aspect->column_count, aspect->count, aspect->capacity, aspect->count);
                }
                // each side array to its rows, or to nothing; _grow copies what fits
                void **arrays[7] = {(void **)&aspect->row_handle, (void **)&aspect->row_slot, (void **)&aspect->parents, (void **)&aspect->ancestry_ticks, (void **)&aspect->owner_types, (void **)&aspect->owner_rows, (void **)&aspect->enabled};
                size_t widths[7] = {sizeof(node_t), sizeof(uint32_t), sizeof(uint32_t), sizeof(uint32_t), sizeof(type_t), sizeof(uint32_t), 1};
                for (uint32_t array = 0; array < 7; array++)
                {
                    if (new_count == 0)
                    {
                        free(allocator, *arrays[array], old_count * widths[array]);
                        *arrays[array] = nullptr;
                    }
                    else
                    {
                        *arrays[array] = _grow(allocator, *arrays[array], old_count * widths[array], new_count * widths[array], widths[array] < 4 ? 1 : widths[array]);
                    }
                }
                if (aspect->subtree_ends)
                {
                    if (new_count == 0)
                    {
                        free(allocator, aspect->subtree_ends, old_count * sizeof(uint32_t));
                        aspect->subtree_ends = nullptr;
                    }
                    else
                    {
                        aspect->subtree_ends = (uint32_t *)_grow(allocator, aspect->subtree_ends, old_count * sizeof(uint32_t), new_count * sizeof(uint32_t), alignof(uint32_t));
                    }
                }
                aspect->capacity = aspect->count;
            }
        }

        void _aspects_free(_tree_t *state)
        {
            allocator_t *allocator = state->allocator;
            for (uint32_t aspect_index = 1; aspect_index < state->aspect_count; aspect_index++)
            {
                _aspect_t *aspect = &state->aspects[aspect_index];
                size_t capacity = aspect->capacity;
                _columns_free(allocator, aspect->columns, aspect->column_count, aspect->capacity);
                free(allocator, aspect->row_handle, capacity * sizeof(node_t));
                free(allocator, aspect->row_slot, capacity * sizeof(uint32_t));
                free(allocator, aspect->parents, capacity * sizeof(uint32_t));
                free(allocator, aspect->ancestry_ticks, capacity * sizeof(uint32_t));
                free(allocator, aspect->owner_types, capacity * sizeof(type_t));
                free(allocator, aspect->owner_rows, capacity * sizeof(uint32_t));
                free(allocator, aspect->enabled, capacity);
                free(allocator, aspect->subtree_ends, aspect->subtree_ends ? capacity * sizeof(uint32_t) : 0);
                _reflection_free(allocator, aspect->reflection);
            }
            free(allocator, state->aspects, (size_t)state->aspect_capacity * sizeof(_aspect_t));
            state->aspects = nullptr;
            state->aspect_count = 0;
            state->aspect_capacity = 0;
        }

        // ---- registration -------------------------------------------------------------------

        aspect_builder_t begin_aspect(tree_t *tree, const char *name, aspect_order_t order)
        {
            aspect_builder_t builder = {};
            builder._tree = tree;
            _copy_clamped(builder._name, MAXIMUM_NAME_LENGTH, name);
            builder._order = order;
            builder._ticket = _take_ticket(_state(tree));
            return builder;
        }

        column_t add_column(aspect_builder_t *builder, const char *name, uint32_t size, uint32_t alignment, value_kind_t kind, const void *default_value)
        {
            return _stage_column(builder->_columns, &builder->_column_count, builder->_defaults, &builder->_defaults_used, builder->_ticket, name, size, alignment, kind, default_value);
        }

        void add_member(aspect_builder_t *builder, column_t column, const char *name, uint32_t offset, uint32_t size, value_kind_t kind, const column_description_t &description)
        {
            _stage_member(builder->_members, &builder->_member_count, builder->_columns, builder->_column_count, builder->_ticket, column, name, offset, size, kind, description);
        }

        void set_column_description(aspect_builder_t *builder, column_t column, const column_description_t &description)
        {
            _stage_description(builder->_descriptions, &builder->_described, builder->_column_count, builder->_ticket, column, description);
        }

        aspect_t end_aspect(aspect_builder_t *builder)
        {
            _tree_t *state = _state(builder->_tree);
            if (!state)
            {
                set_error("nodes: end_aspect: the tree is not initialised");
                return {};
            }
            if (!_structural(state, "end_aspect"))
            {
                return {};
            }
            if (find_aspect(builder->_tree, builder->_name).index != 0)
            {
                set_error("nodes: end_aspect: an aspect named '%s' is already registered", builder->_name);
                return {};
            }
            if (builder->_ticket == 0 || builder->_ticket >= state->tickets.length || state->tickets.data[builder->_ticket] != 0)
            {
                set_error("nodes: end_aspect: '%s' was not begun on this tree, or was ended already", builder->_name);
                return {};
            }
            if (state->aspect_count >= state->aspect_capacity)
            {
                uint32_t new_capacity = state->aspect_capacity * 2;
                state->aspects = (_aspect_t *)_grow(state->allocator, state->aspects, (size_t)state->aspect_capacity * sizeof(_aspect_t), (size_t)new_capacity * sizeof(_aspect_t), alignof(_aspect_t));
                state->aspect_capacity = new_capacity;
            }
            uint32_t index = state->aspect_count++;
            _aspect_t *aspect = &state->aspects[index];
            memset((void *)aspect, 0, sizeof(_aspect_t));
            memcpy(aspect->name, builder->_name, MAXIMUM_NAME_LENGTH);
            aspect->ticket = builder->_ticket;
            state->tickets.data[builder->_ticket] = index | TICKET_ASPECT;
            aspect->column_count = builder->_column_count;
            _columns_from_staging(state->allocator, aspect->columns, aspect->facts, builder->_columns, builder->_column_count, builder->_defaults);
            aspect->reflection = _reflection_build(state->allocator, builder->_members, builder->_member_count, builder->_descriptions, builder->_described, builder->_column_count);
            aspect->order = builder->_order;
            if (aspect->order == aspect_order_t::subtree)
            {
                state->subtree_aspects++;
            }
            return {index};
        }

        aspect_t find_aspect(tree_t *tree, const char *name)
        {
            _tree_t *state = _state(tree);
            if (!state || !name)
            {
                return {};
            }
            for (uint32_t index = 1; index < state->aspect_count; index++)
            {
                if (strcmp(state->aspects[index].name, name) == 0)
                {
                    return {index};
                }
            }
            return {};
        }

        uint32_t aspect_count(tree_t *tree)
        {
            _tree_t *state = _state(tree);
            return state ? state->aspect_count - 1 : 0;
        }

        const char *aspect_name(tree_t *tree, aspect_t aspect)
        {
            _tree_t *state = _state(tree);
            _aspect_t *found = state ? _aspect_at(state, aspect.index) : nullptr;
            return found ? found->name : "";
        }

        aspect_order_t aspect_order(tree_t *tree, aspect_t aspect)
        {
            _tree_t *state = _state(tree);
            _aspect_t *found = state ? _aspect_at(state, aspect.index) : nullptr;
            return found ? found->order : aspect_order_t::none;
        }

        // the aspect, when the column is one of its: null for no such aspect, {} (silently), or a column of another
        // registration (set_error)
        static _aspect_t *_aspect_column(_tree_t *state, aspect_t aspect, column_t column, const char *call)
        {
            _aspect_t *found = state ? _aspect_at(state, aspect.index) : nullptr;
            if (!found || !_column_of(state, column, found->ticket, found->column_count, call))
            {
                return nullptr;
            }
            return found;
        }

        uint32_t aspect_column_count(tree_t *tree, aspect_t aspect)
        {
            _tree_t *state = _state(tree);
            _aspect_t *found = state ? _aspect_at(state, aspect.index) : nullptr;
            return found ? found->column_count : 0;
        }

        column_t column_at(tree_t *tree, aspect_t aspect, uint32_t index)
        {
            _tree_t *state = _state(tree);
            _aspect_t *found = state ? _aspect_at(state, aspect.index) : nullptr;
            if (!found || index >= found->column_count)
            {
                return {};
            }
            return {index + 1, found->ticket};
        }

        column_t find_aspect_column(tree_t *tree, aspect_t aspect, const char *name)
        {
            _tree_t *state = _state(tree);
            _aspect_t *found = state ? _aspect_at(state, aspect.index) : nullptr;
            if (!found || !name)
            {
                return {};
            }
            for (uint32_t column_index = 0; column_index < found->column_count; column_index++)
            {
                if (strcmp(found->facts[column_index].name, name) == 0)
                {
                    return {column_index + 1, found->ticket};
                }
            }
            return {};
        }

        const char *aspect_column_name(tree_t *tree, aspect_t aspect, column_t column)
        {
            _aspect_t *found = _aspect_column(_state(tree), aspect, column, "aspect_column_name");
            return found ? found->facts[column.index - 1].name : "";
        }

        uint32_t aspect_column_size(tree_t *tree, aspect_t aspect, column_t column)
        {
            _aspect_t *found = _aspect_column(_state(tree), aspect, column, "aspect_column_size");
            return found ? found->columns[column.index - 1].size : 0;
        }

        value_kind_t aspect_column_kind(tree_t *tree, aspect_t aspect, column_t column)
        {
            _aspect_t *found = _aspect_column(_state(tree), aspect, column, "aspect_column_kind");
            return found ? found->facts[column.index - 1].kind : value_kind_t::raw;
        }

        // ---- rows ---------------------------------------------------------------------------

        void reserve(tree_t *tree, aspect_t aspect, uint32_t count)
        {
            _tree_t *state = _state(tree);
            _aspect_t *found = state ? _aspect_at(state, aspect.index) : nullptr;
            if (!found)
            {
                set_error("nodes: reserve: no such aspect");
                return;
            }
            if (!_structural(state, "reserve"))
            {
                return;
            }
            if (count > 0)
            {
                _ensure_aspect_rows(state, found, count);
            }
        }

        bool has_aspect(tree_t *tree, node_t node, aspect_t aspect)
        {
            return aspect_row(tree, node, aspect) != NO_ROW;
        }

        uint32_t aspect_row(tree_t *tree, node_t node, aspect_t aspect)
        {
            _slot_t *slot = _slot(tree, node);
            if (!slot || aspect.index == 0)
            {
                return NO_ROW;
            }
            uint32_t position = _aspect_position(&tree->_state->types[slot->type], aspect.index);
            return position == NO_INDEX ? NO_ROW : slot->aspect_row[position];
        }

        void *aspect_field(tree_t *tree, node_t node, aspect_t aspect, column_t column)
        {
            _slot_t *slot = _slot(tree, node);
            if (!slot)
            {
                return nullptr;
            }
            _tree_t *state = tree->_state;
            _aspect_t *found = _aspect_column(state, aspect, column, "aspect_field");
            uint32_t position = found ? _aspect_position(&state->types[slot->type], aspect.index) : NO_INDEX;
            if (position == NO_INDEX)
            {
                return nullptr;
            }
            slot->version++;
            state->types[slot->type].version++;
            found->columns[column.index - 1].version++;
            return _row(&found->columns[column.index - 1], slot->aspect_row[position]);
        }

        const void *aspect_field_const(tree_t *tree, node_t node, aspect_t aspect, column_t column)
        {
            _slot_t *slot = _slot(tree, node);
            if (!slot)
            {
                return nullptr;
            }
            _tree_t *state = tree->_state;
            _aspect_t *found = _aspect_column(state, aspect, column, "aspect_field_const");
            uint32_t position = found ? _aspect_position(&state->types[slot->type], aspect.index) : NO_INDEX;
            if (position == NO_INDEX)
            {
                return nullptr;
            }
            return _row(&found->columns[column.index - 1], slot->aspect_row[position]);
        }

        node_t aspect_owner(tree_t *tree, aspect_t aspect, uint32_t row)
        {
            _tree_t *state = _state(tree);
            _aspect_t *found = state ? _aspect_at(state, aspect.index) : nullptr;
            if (!found || row >= found->count)
            {
                return {};
            }
            return found->row_handle[row];
        }

        uint32_t count(tree_t *tree, aspect_t aspect)
        {
            _tree_t *state = _state(tree);
            _aspect_t *found = state ? _aspect_at(state, aspect.index) : nullptr;
            return found ? found->count : 0;
        }

        uint32_t rows_version(tree_t *tree, aspect_t aspect)
        {
            _tree_t *state = _state(tree);
            _aspect_t *found = state ? _aspect_at(state, aspect.index) : nullptr;
            return found ? found->rows_version : 0;
        }

        const uint32_t *aspect_rows(tree_t *tree, type_t type, aspect_t aspect)
        {
            _tree_t *state = _state(tree);
            _type_t *pool = state ? _type_at(state, type.index) : nullptr;
            uint32_t position = pool && aspect.index != 0 ? _aspect_position(pool, aspect.index) : NO_INDEX;
            return position == NO_INDEX ? nullptr : pool->aspect_rows[position];
        }

        aspect_statistics_t aspect_statistics(tree_t *tree, aspect_t aspect)
        {
            _tree_t *state = _state(tree);
            _aspect_t *found = state ? _aspect_at(state, aspect.index) : nullptr;
            if (!found)
            {
                return {};
            }
            return {found->count, found->capacity, found->repacks, found->repairs, found->rows_moved, _aspect_bytes(found, found->capacity)};
        }

        // ---- the repack ---------------------------------------------------------------------

        // depth of a row (no ancestor row = 0), memoised into `depths`, iterative
        static void _fill_depth(const uint32_t *parents, uint32_t *depths, uint32_t *chain, uint32_t start)
        {
            uint32_t chain_length = 0;
            uint32_t row = start;
            while (depths[row] == NO_INDEX)
            {
                chain[chain_length++] = row;
                uint32_t parent_row = parents[row];
                if (parent_row == NO_INDEX)
                {
                    depths[row] = 0;
                    break;
                }
                if (depths[parent_row] != NO_INDEX)
                {
                    depths[row] = depths[parent_row] + 1;
                    break;
                }
                row = parent_row;
            }
            // unwind: each row in the chain is one deeper than the one after it - from the chain's end, and nothing for a
            // chain of one or none, whatever the caller asked first
            for (uint32_t link = chain_length; link > 1;)
            {
                link--;
                depths[chain[link - 1]] = depths[chain[link]] + 1;
            }
        }

        // The permutation `remap[old row] = new row` applied with the mover's bookkeeping: every column and side array at
        // its new place, each owner's row in its slot and in its type's join, `parents` from `parents_old` (old rows)
        // into new rows, and for subtree the ends from the new parents.
        static void _apply_permutation(_tree_t *state, uint32_t aspect_index, const uint32_t *remap, const uint32_t *parents_old)
        {
            _aspect_t *aspect = &state->aspects[aspect_index];
            allocator_t *allocator = state->allocator;
            uint32_t row_count = aspect->count;
            size_t capacity = aspect->capacity;
            if (REPACK_THROUGH_SCRATCH)
            {
                // one block as wide as the widest column: each column gathered into it, swapped in where the widths
                // match (the column's old array is the next block) and copied back where they do not
                size_t widest = 0;
                for (uint32_t column_index = 0; column_index < aspect->column_count; column_index++)
                {
                    widest = aspect->columns[column_index].size > widest ? aspect->columns[column_index].size : widest;
                }
                uint8_t *block = widest > 0 ? (uint8_t *)allocate(allocator, capacity * widest, 64) : nullptr;
                size_t block_width = widest;
                size_t block_alignment = 64; // what the block in hand is aligned to: a column's old array after a swap
                for (uint32_t column_index = 0; column_index < aspect->column_count; column_index++)
                {
                    _column_t *column = &aspect->columns[column_index];
                    if (column->size == 0)
                    {
                        continue;
                    }
                    for (uint32_t row = 0; row < row_count; row++)
                    {
                        memcpy(block + (size_t)remap[row] * column->size, _row(column, row), column->size);
                    }
                    size_t alignment = aspect->facts[column_index].alignment > DEFAULT_ALIGNMENT ? aspect->facts[column_index].alignment : DEFAULT_ALIGNMENT;
                    if (column->size == block_width && alignment <= block_alignment)
                    {
                        uint8_t *old = column->data;
                        column->data = block;
                        block = old;
                        block_alignment = alignment;
                    }
                    else
                    {
                        memcpy(column->data, block, (size_t)row_count * column->size);
                    }
                }
                free(allocator, block, capacity * block_width);
            }
            else
            {
                for (uint32_t column_index = 0; column_index < aspect->column_count; column_index++)
                {
                    _column_t *column = &aspect->columns[column_index];
                    if (column->size == 0)
                    {
                        continue;
                    }
                    size_t alignment = aspect->facts[column_index].alignment > DEFAULT_ALIGNMENT ? aspect->facts[column_index].alignment : DEFAULT_ALIGNMENT;
                    uint8_t *gathered = (uint8_t *)allocate(allocator, capacity * column->size, alignment);
                    for (uint32_t row = 0; row < row_count; row++)
                    {
                        memcpy(gathered + (size_t)remap[row] * column->size, _row(column, row), column->size);
                    }
                    free(allocator, column->data, capacity * column->size);
                    column->data = gathered;
                }
            }
            node_t *handles = allocate_array<node_t>(allocator, (uint32_t)capacity);
            uint32_t *slots = allocate_array<uint32_t>(allocator, (uint32_t)capacity);
            uint32_t *parents = allocate_array<uint32_t>(allocator, (uint32_t)capacity);
            uint32_t *ticks = allocate_array<uint32_t>(allocator, (uint32_t)capacity);
            type_t *owner_types = allocate_array<type_t>(allocator, (uint32_t)capacity);
            uint32_t *owner_rows = allocate_array<uint32_t>(allocator, (uint32_t)capacity);
            uint8_t *enabled = allocate_array<uint8_t>(allocator, (uint32_t)capacity);
            for (uint32_t row = 0; row < row_count; row++)
            {
                uint32_t to = remap[row];
                handles[to] = aspect->row_handle[row];
                slots[to] = aspect->row_slot[row];
                parents[to] = parents_old[row] == NO_INDEX ? NO_INDEX : remap[parents_old[row]];
                ticks[to] = aspect->ancestry_ticks[row];
                owner_types[to] = aspect->owner_types[row];
                owner_rows[to] = aspect->owner_rows[row];
                enabled[to] = aspect->enabled[row];
                _slot_t *owner = &state->slots[aspect->row_slot[row]];
                _type_t *pool = &state->types[owner->type];
                uint32_t position = _aspect_position(pool, aspect_index);
                owner->aspect_row[position] = to;
                pool->aspect_rows[position][aspect->owner_rows[row]] = to;
            }
            free(allocator, aspect->row_handle, capacity * sizeof(node_t));
            free(allocator, aspect->row_slot, capacity * sizeof(uint32_t));
            free(allocator, aspect->parents, capacity * sizeof(uint32_t));
            free(allocator, aspect->ancestry_ticks, capacity * sizeof(uint32_t));
            free(allocator, aspect->owner_types, capacity * sizeof(type_t));
            free(allocator, aspect->owner_rows, capacity * sizeof(uint32_t));
            free(allocator, aspect->enabled, capacity);
            aspect->row_handle = handles;
            aspect->row_slot = slots;
            aspect->parents = parents;
            aspect->ancestry_ticks = ticks;
            aspect->owner_types = owner_types;
            aspect->owner_rows = owner_rows;
            aspect->enabled = enabled;
            if (aspect->subtree_ends)
            {
                // pre-order: a row's descendants follow it at once, so its end is the latest end among them
                for (uint32_t row = 0; row < row_count; row++)
                {
                    aspect->subtree_ends[row] = row + 1;
                }
                for (uint32_t row = row_count; row > 0;)
                {
                    row--;
                    uint32_t parent_row = parents[row];
                    if (parent_row != NO_INDEX && aspect->subtree_ends[row] > aspect->subtree_ends[parent_row])
                    {
                        aspect->subtree_ends[parent_row] = aspect->subtree_ends[row];
                    }
                }
            }
            aspect->rows_version++;
        }

        // parent_first: every row's nearest ancestor, its depth, and a counting sort by depth - asking the hierarchy, so
        // it needs nothing of the old `parents`
        static void _repack_by_depth(_tree_t *state, uint32_t aspect_index)
        {
            _aspect_t *aspect = &state->aspects[aspect_index];
            allocator_t *allocator = state->allocator;
            uint32_t row_count = aspect->count;
            uint32_t *parents_old = allocate_array<uint32_t>(allocator, row_count);
            uint32_t *depths = allocate_array<uint32_t>(allocator, row_count);
            uint32_t *scratch = allocate_array<uint32_t>(allocator, row_count);
            for (uint32_t row = 0; row < row_count; row++)
            {
                parents_old[row] = _nearest_row(state, aspect_index, aspect->row_slot[row]);
                depths[row] = NO_INDEX;
            }
            uint32_t maximum_depth = 0;
            for (uint32_t row = 0; row < row_count; row++)
            {
                if (depths[row] == NO_INDEX)
                {
                    _fill_depth(parents_old, depths, scratch, row);
                }
                maximum_depth = depths[row] > maximum_depth ? depths[row] : maximum_depth;
            }
            uint32_t bucket_count = maximum_depth + 1;
            uint32_t *offsets = allocate_array<uint32_t>(allocator, bucket_count);
            uint32_t *remap = scratch; // the depths are final, so the chain scratch is free
            for (uint32_t row = 0; row < row_count; row++)
            {
                offsets[depths[row]]++;
            }
            uint32_t running = 0;
            for (uint32_t depth_index = 0; depth_index < bucket_count; depth_index++)
            {
                uint32_t bucket = offsets[depth_index];
                offsets[depth_index] = running;
                running += bucket;
            }
            for (uint32_t row = 0; row < row_count; row++)
            {
                remap[row] = offsets[depths[row]]++;
            }
            _apply_permutation(state, aspect_index, remap, parents_old);
            free(allocator, parents_old, (size_t)row_count * sizeof(uint32_t));
            free(allocator, depths, (size_t)row_count * sizeof(uint32_t));
            free(allocator, scratch, (size_t)row_count * sizeof(uint32_t));
            free(allocator, offsets, (size_t)bucket_count * sizeof(uint32_t));
        }

        // subtree: one walk of the whole tree from its roots, pre-order with siblings in authored order, each node
        // carrying the aspect given the next row and its nearest ancestor's
        static void _repack_by_walk(_tree_t *state, uint32_t aspect_index)
        {
            _aspect_t *aspect = &state->aspects[aspect_index];
            allocator_t *allocator = state->allocator;
            uint32_t row_count = aspect->count;
            uint32_t *remap = allocate_array<uint32_t>(allocator, row_count);
            uint32_t *parents_old = allocate_array<uint32_t>(allocator, row_count);
            uint32_t next = 0;
            _stack_t stack; // pairs: a slot, and the old row of its nearest ancestor carrying the aspect
            _stack_init(&stack, allocator);
            for (uint32_t root = state->last_root; root != NO_INDEX; root = state->slots[root].previous_sibling)
            {
                _stack_push(&stack, root);
                _stack_push(&stack, NO_INDEX);
            }
            while (stack.count > 0)
            {
                uint32_t nearest = stack.items[--stack.count];
                uint32_t index = stack.items[--stack.count];
                _slot_t *slot = &state->slots[index];
                uint32_t position = _aspect_position(&state->types[slot->type], aspect_index);
                if (position != NO_INDEX)
                {
                    uint32_t old_row = slot->aspect_row[position];
                    remap[old_row] = next++;
                    parents_old[old_row] = nearest;
                    nearest = old_row;
                }
                for (uint32_t child = slot->last_child; child != NO_INDEX; child = state->slots[child].previous_sibling)
                {
                    _stack_push(&stack, child);
                    _stack_push(&stack, nearest);
                }
            }
            _stack_free(&stack);
            PYCO_ASSERT(next == row_count); // every live node is in the forest
            _apply_permutation(state, aspect_index, remap, parents_old);
            free(allocator, remap, (size_t)row_count * sizeof(uint32_t));
            free(allocator, parents_old, (size_t)row_count * sizeof(uint32_t));
        }

        // the aspect put in order: repacked when marked, its repair budget given back
        void _order(_tree_t *state, uint32_t aspect_index)
        {
            _aspect_t *found = &state->aspects[aspect_index];
            if (found->order_dirty)
            {
                if (found->count > 0)
                {
                    if (found->order == aspect_order_t::subtree)
                    {
                        _repack_by_walk(state, aspect_index);
                    }
                    else
                    {
                        _repack_by_depth(state, aspect_index);
                    }
                    found->repacks++; // an aspect with no rows marked has nothing to repack
                }
                found->order_dirty = false;
            }
            if (found->repair_spent != 0) // a write only when there is one, so a settled aspect's view writes nothing
            {
                found->repair_spent = 0;
            }
        }

        void order_aspect(tree_t *tree, aspect_t aspect)
        {
            _tree_t *state = _state(tree);
            _aspect_t *found = state ? _aspect_at(state, aspect.index) : nullptr;
            if (!found)
            {
                return;
            }
            // The repack moves every row: a structural change, the owner's, refused under a lock. lock
            // settles every aspect first (109k2), so only a clone's own lock round its hooks meets this refusal.
            if (found->order_dirty && !_structural(state, "order_aspect"))
            {
                return;
            }
            _order(state, aspect.index);
        }

        aspect_view_t aspect_view(tree_t *tree, aspect_t aspect)
        {
            aspect_view_t result = {};
            _tree_t *state = _state(tree);
            _aspect_t *found = state ? _aspect_at(state, aspect.index) : nullptr;
            if (!found)
            {
                return result;
            }
            order_aspect(tree, aspect);
            if (found->order_dirty)
            {
                return result; // a repack owed inside a clone's hook, under its lock: no rows, said by order_aspect
            }
            for (uint32_t column_index = 0; column_index < found->column_count; column_index++)
            {
                result.columns[column_index] = found->columns[column_index].data;
                result.strides[column_index] = found->columns[column_index].size;
            }
            result.column_count = found->column_count;
            result.handles = found->row_handle;
            result.parents = found->order != aspect_order_t::none ? found->parents : nullptr;
            result.subtree_ends = found->subtree_ends;
            result.owner_types = found->owner_types;
            result.owner_rows = found->owner_rows;
            result.enabled = found->enabled;
            result.ancestry_ticks = found->ancestry_ticks;
            result.count = found->count;
            result.rows_version = found->rows_version;
            return result;
        }
    } // namespace nodes
} // namespace pyco
