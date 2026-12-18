// pyco_base/src/nodes/hierarchy.cpp - the intrusive sibling lists (a parent's children, and the
// root list the tree itself owns), attach and detach with the cycle guard, reorder, the walks,
// and clone and destroy of a subtree.

#include "internal.h"

namespace pyco
{
    namespace nodes
    {
        void _stack_init(_stack_t *stack, allocator_t *allocator)
        {
            stack->items = stack->storage;
            stack->count = 0;
            stack->capacity = PYCO_COUNT_OF(stack->storage);
            stack->allocator = allocator;
        }

        void _stack_push(_stack_t *stack, uint32_t value)
        {
            if (stack->count >= stack->capacity)
            {
                uint32_t new_capacity = stack->capacity * 2;
                uint32_t *grown = allocate_array<uint32_t>(stack->allocator, new_capacity);
                memcpy(grown, stack->items, (size_t)stack->count * sizeof(uint32_t));
                if (stack->items != stack->storage)
                {
                    free(stack->allocator, stack->items, (size_t)stack->capacity * sizeof(uint32_t));
                }
                stack->items = grown;
                stack->capacity = new_capacity;
            }
            stack->items[stack->count++] = value;
        }

        void _stack_free(_stack_t *stack)
        {
            if (stack->items != stack->storage)
            {
                free(stack->allocator, stack->items, (size_t)stack->capacity * sizeof(uint32_t));
            }
            stack->items = stack->storage;
            stack->count = 0;
        }

        static uint32_t *_list_first(_tree_t *state, uint32_t parent)
        {
            return parent == NO_INDEX ? &state->first_root : &state->slots[parent].first_child;
        }

        static uint32_t *_list_last(_tree_t *state, uint32_t parent)
        {
            return parent == NO_INDEX ? &state->last_root : &state->slots[parent].last_child;
        }

        static uint32_t *_list_count(_tree_t *state, uint32_t parent)
        {
            return parent == NO_INDEX ? &state->root_count : &state->slots[parent].child_count;
        }

        void _unlink(_tree_t *state, uint32_t child_index)
        {
            _slot_t *child = &state->slots[child_index];
            uint32_t *first = _list_first(state, child->parent);
            uint32_t *last = _list_last(state, child->parent);
            if (child->previous_sibling != NO_INDEX)
            {
                state->slots[child->previous_sibling].next_sibling = child->next_sibling;
            }
            else
            {
                *first = child->next_sibling;
            }
            if (child->next_sibling != NO_INDEX)
            {
                state->slots[child->next_sibling].previous_sibling = child->previous_sibling;
            }
            else
            {
                *last = child->previous_sibling;
            }
            child->previous_sibling = NO_INDEX;
            child->next_sibling = NO_INDEX;
            (*_list_count(state, child->parent))--;
        }

        void _append(_tree_t *state, uint32_t child_index, uint32_t parent_index)
        {
            _slot_t *child = &state->slots[child_index];
            uint32_t *first = _list_first(state, parent_index);
            uint32_t *last = _list_last(state, parent_index);
            child->parent = parent_index;
            child->depth = parent_index == NO_INDEX ? 0 : state->slots[parent_index].depth + 1;
            (*_list_count(state, parent_index))++;
            child->previous_sibling = *last;
            child->next_sibling = NO_INDEX;
            if (*last != NO_INDEX)
            {
                state->slots[*last].next_sibling = child_index;
            }
            else
            {
                *first = child_index;
            }
            *last = child_index;
        }

        void _structure_changed(_tree_t *state, uint32_t root)
        {
            _stack_t stack;
            _stack_init(&stack, state->allocator);
            _stack_push(&stack, root);
            while (stack.count > 0)
            {
                uint32_t index = stack.items[--stack.count];
                _slot_t *slot = &state->slots[index];
                slot->depth = slot->parent == NO_INDEX ? 0 : state->slots[slot->parent].depth + 1; // parents first, so the parent's is settled
                if (state->types[slot->type].aspect_count != 0)
                {
                    _aspects_reparented(state, index); // parents first, so each node's nearest ancestor row is final
                }
                _enabled_refresh(state, index); // the flag from above, from the parent settled before it
                for (uint32_t child = slot->first_child; child != NO_INDEX; child = state->slots[child].next_sibling)
                {
                    _stack_push(&stack, child);
                }
            }
            _stack_free(&stack);
        }

        void attach(tree_t *tree, node_t child, node_t parent_node)
        {
            _tree_t *state = _state(tree);
            if (state && !_unlocked(state, "attach"))
            {
                return;
            }
            if (!_slot(tree, child) || !_slot(tree, parent_node))
            {
                set_error("nodes: attach: no such node");
                return;
            }
            uint32_t child_index = handle_index(child.handle);
            uint32_t parent_index = handle_index(parent_node.handle);
            if (state->slots[child_index].parent == parent_index)
            {
                return; // already there, in its place among its siblings: a move is move_before / move_after
            }
            // the cycle guard: the parent is the child itself or inside its subtree - O(depth)
            for (uint32_t ancestor = parent_index; ancestor != NO_INDEX; ancestor = state->slots[ancestor].parent)
            {
                if (ancestor == child_index)
                {
                    set_error("nodes: attach: cycle refused");
                    return;
                }
            }
            uint32_t old_scope = state->unique_count > 0 ? _scope_index(state, child_index) : NO_INDEX;
            _unlink(state, child_index);
            _append(state, child_index, parent_index);
            state->slots[child_index].version++;
            state->structure_version++;
            _unique_rescope(state, child_index, old_scope);
            _structure_changed(state, child_index);
        }

        void detach(tree_t *tree, node_t child)
        {
            _tree_t *state = _state(tree);
            if (state && !_unlocked(state, "detach"))
            {
                return;
            }
            if (!_slot(tree, child))
            {
                set_error("nodes: detach: no such node");
                return;
            }
            uint32_t child_index = handle_index(child.handle);
            if (state->slots[child_index].parent == NO_INDEX)
            {
                return; // a root already, in its place
            }
            uint32_t old_scope = state->unique_count > 0 ? _scope_index(state, child_index) : NO_INDEX;
            _unlink(state, child_index);
            _append(state, child_index, NO_INDEX);
            state->slots[child_index].version++;
            state->structure_version++;
            _unique_rescope(state, child_index, old_scope);
            _structure_changed(state, child_index);
        }

        static node_t _link(tree_t *tree, node_t node, uint32_t _slot_t::*link)
        {
            _slot_t *slot = _slot(tree, node);
            if (!slot)
            {
                return {};
            }
            uint32_t target = slot->*link;
            if (!_index_alive(tree->_state, target))
            {
                return {};
            }
            return _handle_at(tree->_state, target);
        }

        node_t parent(tree_t *tree, node_t node) { return _link(tree, node, &_slot_t::parent); }
        node_t first_child(tree_t *tree, node_t node) { return _link(tree, node, &_slot_t::first_child); }
        node_t last_child(tree_t *tree, node_t node) { return _link(tree, node, &_slot_t::last_child); }
        node_t next_sibling(tree_t *tree, node_t node) { return _link(tree, node, &_slot_t::next_sibling); }
        node_t previous_sibling(tree_t *tree, node_t node) { return _link(tree, node, &_slot_t::previous_sibling); }

        node_t first_root(tree_t *tree)
        {
            _tree_t *state = _state(tree);
            if (!state || !_index_alive(state, state->first_root))
            {
                return {};
            }
            return _handle_at(state, state->first_root);
        }

        uint32_t child_count(tree_t *tree, node_t node)
        {
            _slot_t *slot = _slot(tree, node);
            return slot ? slot->child_count : 0;
        }

        uint32_t depth(tree_t *tree, node_t node)
        {
            _slot_t *slot = _slot(tree, node);
            return slot ? slot->depth : 0;
        }

        uint32_t root_count(tree_t *tree)
        {
            _tree_t *state = _state(tree);
            return state ? state->root_count : 0;
        }

        static bool _siblings(tree_t *tree, node_t node, node_t sibling, const char *what)
        {
            _slot_t *moved = _slot(tree, node);
            _slot_t *anchor = _slot(tree, sibling);
            if (!moved || !anchor || equals(node, sibling))
            {
                set_error("nodes: %s: no such node", what);
                return false;
            }
            if (moved->parent != anchor->parent)
            {
                set_error("nodes: %s: the nodes are not siblings", what);
                return false;
            }
            return true;
        }

        void move_before(tree_t *tree, node_t node, node_t sibling)
        {
            if (_state(tree) && !_unlocked(_state(tree), "move_before"))
            {
                return;
            }
            if (!_siblings(tree, node, sibling, "move_before"))
            {
                return;
            }
            _tree_t *state = tree->_state;
            uint32_t node_index = handle_index(node.handle);
            uint32_t sibling_index = handle_index(sibling.handle);
            uint32_t parent_index = state->slots[node_index].parent;
            _unlink(state, node_index); // the parent stays set; spliced back in before the anchor
            (*_list_count(state, parent_index))++;
            _slot_t *moved = &state->slots[node_index];
            _slot_t *anchor = &state->slots[sibling_index];
            moved->next_sibling = sibling_index;
            moved->previous_sibling = anchor->previous_sibling;
            if (anchor->previous_sibling != NO_INDEX)
            {
                state->slots[anchor->previous_sibling].next_sibling = node_index;
            }
            else
            {
                *_list_first(state, parent_index) = node_index;
            }
            anchor->previous_sibling = node_index;
            moved->version++;
            state->structure_version++;
            _aspects_sibling_moved(state, node_index); // no parent changes, so parent_first holds; a subtree order does not
        }

        void move_after(tree_t *tree, node_t node, node_t sibling)
        {
            if (_state(tree) && !_unlocked(_state(tree), "move_after"))
            {
                return;
            }
            if (!_siblings(tree, node, sibling, "move_after"))
            {
                return;
            }
            _tree_t *state = tree->_state;
            uint32_t node_index = handle_index(node.handle);
            uint32_t sibling_index = handle_index(sibling.handle);
            uint32_t parent_index = state->slots[node_index].parent;
            _unlink(state, node_index);
            (*_list_count(state, parent_index))++;
            _slot_t *moved = &state->slots[node_index];
            _slot_t *anchor = &state->slots[sibling_index];
            moved->previous_sibling = sibling_index;
            moved->next_sibling = anchor->next_sibling;
            if (anchor->next_sibling != NO_INDEX)
            {
                state->slots[anchor->next_sibling].previous_sibling = node_index;
            }
            else
            {
                *_list_last(state, parent_index) = node_index;
            }
            anchor->next_sibling = node_index;
            moved->version++;
            state->structure_version++;
            _aspects_sibling_moved(state, node_index);
        }

        static void *_first_column(_tree_t *state, uint32_t index)
        {
            _slot_t *slot = &state->slots[index];
            _type_t *pool = &state->types[slot->type];
            if (pool->column_count == 0 || pool->columns[0].size == 0)
            {
                return nullptr;
            }
            return _row(&pool->columns[0], slot->row);
        }

        // ---- walks ------------------------------------------------------------

        // the node after `index` in pre-order that is not under it: up through the parents to a next sibling, never
        // past `root_index` (NO_INDEX: the forest, whose roots are siblings)
        static node_t _next_up(_tree_t *state, uint32_t root_index, uint32_t index)
        {
            while (index != root_index && index != NO_INDEX)
            {
                if (state->slots[index].next_sibling != NO_INDEX)
                {
                    return _handle_at(state, state->slots[index].next_sibling);
                }
                index = state->slots[index].parent;
            }
            return {};
        }

        // the walk's root: a live node, or {} for the forest; false for a handle that names nothing
        static bool _walk_root(tree_t *tree, node_t root, uint32_t *out_index)
        {
            if (!handle_is_valid(root.handle))
            {
                *out_index = NO_INDEX;
                return _state(tree) != nullptr;
            }
            *out_index = handle_index(root.handle);
            return _slot(tree, root) != nullptr;
        }

        node_t next_in_subtree(tree_t *tree, node_t root, node_t node)
        {
            uint32_t root_index;
            _slot_t *slot = _slot(tree, node);
            if (!slot || !_walk_root(tree, root, &root_index))
            {
                return {};
            }
            if (slot->first_child != NO_INDEX)
            {
                return _handle_at(tree->_state, slot->first_child);
            }
            return _next_up(tree->_state, root_index, handle_index(node.handle));
        }

        node_t next_skipping_children(tree_t *tree, node_t root, node_t node)
        {
            uint32_t root_index;
            if (!_slot(tree, node) || !_walk_root(tree, root, &root_index))
            {
                return {};
            }
            return _next_up(tree->_state, root_index, handle_index(node.handle));
        }

        static node_t _deepest_first(_tree_t *state, uint32_t index)
        {
            while (state->slots[index].first_child != NO_INDEX)
            {
                index = state->slots[index].first_child;
            }
            return _handle_at(state, index);
        }

        node_t first_children_first(tree_t *tree, node_t root)
        {
            uint32_t root_index;
            if (!_walk_root(tree, root, &root_index))
            {
                return {};
            }
            uint32_t start = root_index != NO_INDEX ? root_index : tree->_state->first_root;
            return start == NO_INDEX ? node_t{} : _deepest_first(tree->_state, start);
        }

        node_t next_children_first(tree_t *tree, node_t root, node_t node)
        {
            uint32_t root_index;
            _slot_t *slot = _slot(tree, node);
            if (!slot || !_walk_root(tree, root, &root_index) || handle_index(node.handle) == root_index)
            {
                return {}; // the root is last
            }
            _tree_t *state = tree->_state;
            if (slot->next_sibling != NO_INDEX)
            {
                return _deepest_first(state, slot->next_sibling);
            }
            return slot->parent == NO_INDEX ? node_t{} : _handle_at(state, slot->parent);
        }

        void visit(tree_t *tree, node_t root, visit_function_t function, void *user_data, visit_order_t order)
        {
            _tree_t *state = _state(tree);
            uint32_t root_index;
            if (!state || !_walk_root(tree, root, &root_index))
            {
                return;
            }
            if (order == visit_order_t::children_first)
            {
                // the order taken whole before the first call: a callback may create, which moves nothing here, or
                // destroy, and a node it destroyed is skipped by its generation; a node it adds is not walked
                list_t<node_t> order_taken;
                list_init(&order_taken, state->allocator);
                for (node_t node = first_children_first(tree, root); valid(tree, node); node = next_children_first(tree, root, node))
                {
                    list_push(&order_taken, node);
                }
                for (uint32_t position = 0; position < order_taken.length; position++)
                {
                    uint32_t index = handle_index(order_taken.data[position].handle);
                    if (!valid(tree, order_taken.data[position]))
                    {
                        continue;
                    }
                    if (function(order_taken.data[position], _first_column(state, index), user_data) == visit_result_t::stop)
                    {
                        break;
                    }
                }
                list_free(&order_taken);
                return;
            }
            // a node is visited, then its children pushed last to first so the stack pops them in
            // authored order: parents before children, siblings in order
            _stack_t stack;
            _stack_init(&stack, state->allocator);
            if (root_index != NO_INDEX)
            {
                _stack_push(&stack, root_index);
            }
            else
            {
                for (uint32_t top = state->last_root; top != NO_INDEX; top = state->slots[top].previous_sibling)
                {
                    _stack_push(&stack, top);
                }
            }
            while (stack.count > 0)
            {
                uint32_t index = stack.items[--stack.count];
                uint32_t generation = state->slots[index].generation;
                if (!(state->slots[index].flags & SLOT_ALIVE))
                {
                    continue; // destroyed by a callback before its turn
                }
                visit_result_t result = function(_handle_at(state, index), _first_column(state, index), user_data);
                if (result == visit_result_t::stop)
                {
                    break;
                }
                // the callback may have created nodes, which moves the slot array, or destroyed this
                // one, whose children are roots now and not its: the slot is read again after it
                _slot_t *slot = &state->slots[index];
                if (!(slot->flags & SLOT_ALIVE) || slot->generation != generation || result == visit_result_t::skip_children)
                {
                    continue;
                }
                for (uint32_t child = slot->last_child; child != NO_INDEX; child = state->slots[child].previous_sibling)
                {
                    _stack_push(&stack, child);
                }
            }
            _stack_free(&stack);
        }

        // ---- questions ------------------------------------------------------

        node_t child_of_type(tree_t *tree, node_t parent_node, type_t type)
        {
            uint32_t parent_index;
            if (!_walk_root(tree, parent_node, &parent_index) || type.index == 0)
            {
                return {};
            }
            _tree_t *state = tree->_state;
            for (uint32_t child = *_list_first(state, parent_index); child != NO_INDEX; child = state->slots[child].next_sibling)
            {
                if (state->slots[child].type == type.index)
                {
                    return _handle_at(state, child);
                }
            }
            return {};
        }

        node_t ancestor_of_type(tree_t *tree, node_t node, type_t type)
        {
            _slot_t *slot = _slot(tree, node);
            if (!slot || type.index == 0)
            {
                return {};
            }
            _tree_t *state = tree->_state;
            for (uint32_t index = slot->parent; index != NO_INDEX; index = state->slots[index].parent)
            {
                if (state->slots[index].type == type.index)
                {
                    return _handle_at(state, index);
                }
            }
            return {};
        }

        bool is_ancestor(tree_t *tree, node_t ancestor, node_t node)
        {
            _slot_t *above = _slot(tree, ancestor);
            _slot_t *below = _slot(tree, node);
            if (!above || !below || above->depth >= below->depth)
            {
                return false; // a node is not its own ancestor, and nothing at or below its depth is
            }
            _tree_t *state = tree->_state;
            uint32_t index = handle_index(node.handle);
            for (uint32_t steps = below->depth - above->depth; steps > 0; steps--)
            {
                index = state->slots[index].parent;
            }
            return index == handle_index(ancestor.handle);
        }

        uint32_t sibling_index(tree_t *tree, node_t node)
        {
            _slot_t *slot = _slot(tree, node);
            if (!slot)
            {
                return 0;
            }
            uint32_t place = 0;
            for (uint32_t before = slot->previous_sibling; before != NO_INDEX; before = tree->_state->slots[before].previous_sibling)
            {
                place++;
            }
            return place;
        }

        node_t root_of(tree_t *tree, node_t node)
        {
            _slot_t *slot = _slot(tree, node);
            if (!slot)
            {
                return {};
            }
            _tree_t *state = tree->_state;
            uint32_t index = handle_index(node.handle);
            while (state->slots[index].parent != NO_INDEX)
            {
                index = state->slots[index].parent;
            }
            return _handle_at(state, index);
        }

        // ---- attach at a place ------------------------------------------------

        // links an unlinked child into `parent_index`'s list before `before` (NO_INDEX: at the end)
        static void _insert_before(_tree_t *state, uint32_t child_index, uint32_t parent_index, uint32_t before)
        {
            if (before == NO_INDEX)
            {
                _append(state, child_index, parent_index);
                return;
            }
            _slot_t *child = &state->slots[child_index];
            _slot_t *anchor = &state->slots[before];
            child->parent = parent_index;
            child->depth = parent_index == NO_INDEX ? 0 : state->slots[parent_index].depth + 1;
            (*_list_count(state, parent_index))++;
            child->next_sibling = before;
            child->previous_sibling = anchor->previous_sibling;
            if (anchor->previous_sibling != NO_INDEX)
            {
                state->slots[anchor->previous_sibling].next_sibling = child_index;
            }
            else
            {
                *_list_first(state, parent_index) = child_index;
            }
            anchor->previous_sibling = child_index;
        }

        // the one placing of attach_before and attach_at: `before` in `parent_index`'s list, or NO_INDEX for its end
        static void _place(_tree_t *state, uint32_t child_index, uint32_t parent_index, uint32_t before)
        {
            _slot_t *child = &state->slots[child_index];
            if (child->parent == parent_index)
            {
                // among its own siblings: no parent changes, so a move - nothing re-scoped, no ancestry stamped
                _unlink(state, child_index);
                _insert_before(state, child_index, parent_index, before);
                state->slots[child_index].version++;
                state->structure_version++;
                _aspects_sibling_moved(state, child_index);
                return;
            }
            uint32_t old_scope = state->unique_count > 0 ? _scope_index(state, child_index) : NO_INDEX;
            _unlink(state, child_index);
            _insert_before(state, child_index, parent_index, before);
            state->slots[child_index].version++;
            state->structure_version++;
            _unique_rescope(state, child_index, old_scope);
            _structure_changed(state, child_index);
        }

        static bool _cycle(_tree_t *state, uint32_t child_index, uint32_t parent_index)
        {
            for (uint32_t ancestor = parent_index; ancestor != NO_INDEX; ancestor = state->slots[ancestor].parent)
            {
                if (ancestor == child_index)
                {
                    return true;
                }
            }
            return false;
        }

        void attach_before(tree_t *tree, node_t child, node_t sibling)
        {
            if (_state(tree) && !_unlocked(_state(tree), "attach_before"))
            {
                return;
            }
            _slot_t *moved = _slot(tree, child);
            _slot_t *anchor = _slot(tree, sibling);
            if (!moved || !anchor || equals(child, sibling))
            {
                set_error("nodes: attach_before: no such node");
                return;
            }
            _tree_t *state = tree->_state;
            uint32_t child_index = handle_index(child.handle);
            uint32_t sibling_index_value = handle_index(sibling.handle);
            uint32_t parent_index = anchor->parent;
            if (_cycle(state, child_index, parent_index))
            {
                set_error("nodes: attach_before: cycle refused");
                return;
            }
            if (moved->parent == parent_index && moved->next_sibling == sibling_index_value)
            {
                return; // already there
            }
            _place(state, child_index, parent_index, sibling_index_value);
        }

        void attach_at(tree_t *tree, node_t child, node_t parent_node, uint32_t index)
        {
            if (_state(tree) && !_unlocked(_state(tree), "attach_at"))
            {
                return;
            }
            _slot_t *moved = _slot(tree, child);
            uint32_t parent_index;
            if (!moved || !_walk_root(tree, parent_node, &parent_index))
            {
                set_error("nodes: attach_at: no such node");
                return;
            }
            _tree_t *state = tree->_state;
            uint32_t child_index = handle_index(child.handle);
            if (_cycle(state, child_index, parent_index))
            {
                set_error("nodes: attach_at: cycle refused");
                return;
            }
            // the node at `index` in the list as it will be without the child: the child goes before it
            uint32_t before = *_list_first(state, parent_index);
            uint32_t place = 0;
            while (before != NO_INDEX && (before == child_index || place < index))
            {
                if (before != child_index)
                {
                    place++;
                }
                before = state->slots[before].next_sibling;
            }
            if (moved->parent == parent_index && moved->next_sibling == before)
            {
                return; // already there
            }
            _place(state, child_index, parent_index, before);
        }

        // ---- subtrees -----------------------------------------------------------------------

        struct _gather_entry_t
        {
            uint32_t index;
            uint32_t parent_position;
        };

        uint32_t _gather(_tree_t *state, uint32_t root, uint32_t **out_nodes, uint32_t **out_parent_positions, uint32_t *out_capacity)
        {
            allocator_t *allocator = state->allocator;
            uint32_t capacity = 64;
            uint32_t *nodes = allocate_array<uint32_t>(allocator, capacity);
            uint32_t *parent_positions = out_parent_positions ? allocate_array<uint32_t>(allocator, capacity) : nullptr;
            uint32_t count = 0;
            uint32_t stack_capacity = 64;
            _gather_entry_t *stack = allocate_array<_gather_entry_t>(allocator, stack_capacity);
            uint32_t top = 0;
            stack[top++] = {root, NO_INDEX};
            while (top > 0)
            {
                _gather_entry_t entry = stack[--top];
                if (count >= capacity)
                {
                    uint32_t new_capacity = capacity * 2;
                    nodes = (uint32_t *)_grow(allocator, nodes, (size_t)capacity * sizeof(uint32_t), (size_t)new_capacity * sizeof(uint32_t), alignof(uint32_t));
                    if (parent_positions)
                    {
                        parent_positions = (uint32_t *)_grow(allocator, parent_positions, (size_t)capacity * sizeof(uint32_t), (size_t)new_capacity * sizeof(uint32_t), alignof(uint32_t));
                    }
                    capacity = new_capacity;
                }
                uint32_t position = count;
                nodes[count] = entry.index;
                if (parent_positions)
                {
                    parent_positions[count] = entry.parent_position;
                }
                count++;
                for (uint32_t child = state->slots[entry.index].last_child; child != NO_INDEX; child = state->slots[child].previous_sibling)
                {
                    if (top >= stack_capacity)
                    {
                        uint32_t new_capacity = stack_capacity * 2;
                        stack = (_gather_entry_t *)_grow(allocator, stack, (size_t)stack_capacity * sizeof(_gather_entry_t), (size_t)new_capacity * sizeof(_gather_entry_t), alignof(_gather_entry_t));
                        stack_capacity = new_capacity;
                    }
                    stack[top++] = {child, position};
                }
            }
            free(allocator, stack, (size_t)stack_capacity * sizeof(_gather_entry_t));
            *out_nodes = nodes;
            if (out_parent_positions)
            {
                *out_parent_positions = parent_positions;
            }
            *out_capacity = capacity;
            return count;
        }

        void _gather_free(_tree_t *state, uint32_t capacity, uint32_t *nodes, uint32_t *parent_positions)
        {
            free(state->allocator, nodes, (size_t)capacity * sizeof(uint32_t));
            free(state->allocator, parent_positions, (size_t)capacity * sizeof(uint32_t));
        }

        void destroy_subtree(tree_t *tree, node_t root)
        {
            _tree_t *state = _state(tree);
            if (!_slot(tree, root) || !_structural(state, "destroy_subtree"))
            {
                return;
            }
            // gathered while the links are intact, destroyed leaves first: every node is childless
            // when it dies, so nothing is re-homed and nothing walks over nodes about to go. The
            // handles are taken before the first death, so a node a release hook has already
            // destroyed - and the slot a hook's create may have recycled - is skipped by its generation
            uint32_t *nodes;
            uint32_t capacity;
            uint32_t count = _gather(state, handle_index(root.handle), &nodes, nullptr, &capacity);
            node_t *handles = allocate_array<node_t>(state->allocator, count);
            for (uint32_t position = 0; position < count; position++)
            {
                handles[position] = _handle_at(state, nodes[position]);
            }
            for (uint32_t position = count; position > 0;)
            {
                position--;
                destroy(tree, handles[position]);
            }
            free(state->allocator, handles, (size_t)count * sizeof(node_t));
            _gather_free(state, capacity, nodes, nullptr);
        }

        // ---- what a source type becomes -----------------------------------------

        constexpr uint8_t NO_SOURCE = 0xff; // a destination column or aspect nothing of the source's comes to
        static_assert(MAXIMUM_COLUMNS < NO_SOURCE && MAXIMUM_ASPECTS_PER_NODE < NO_SOURCE, "a column's and an aspect's place fit a byte");

        // A source type's map onto its destination's in a clone across trees, worked out once a type the subtree holds:
        // for each destination column the source column it is copied from, and the same for the aspects by position
        // and their columns; and what a node of the type leaves behind and takes the default for. A clone in one tree
        // makes none: every type, column and aspect is itself.
        struct _type_match_t
        {
            uint32_t source_type;
            uint32_t type; // the destination's
            uint8_t column_from[MAXIMUM_COLUMNS];
            uint8_t aspect_from[MAXIMUM_ASPECTS_PER_NODE];
            uint8_t aspect_column_from[MAXIMUM_ASPECTS_PER_NODE][MAXIMUM_COLUMNS];
            clone_report_t lost; // a node's worth: nodes stays 0
        };

        // The matches of one clone: only the types its subtree holds, so its cost follows the subtree and not the types
        // the trees register. A prefab holds a few: they stay on the stack, searched in place; past that room the rest
        // go to the heap, found through a map by source type.
        constexpr uint32_t CLONE_MATCHES_IN_PLACE = 8;
        struct _type_matches_t
        {
            _type_match_t in_place[CLONE_MATCHES_IN_PLACE];
            uint32_t in_place_count;
            list_t<_type_match_t> more;
            map_t<uint32_t, uint32_t> more_by_type; // a source type's place in `more`
            _type_match_t *last;                    // the last one answered: a prefab's nodes come in runs of a type
        };

        static bool _same_column(const _column_t *columns, const _column_facts_t *facts, uint32_t index, const _column_t *other_columns, const _column_facts_t *other_facts, uint32_t other_index)
        {
            return strcmp(facts[index].name, other_facts[other_index].name) == 0 && columns[index].size == other_columns[other_index].size && facts[index].kind == other_facts[other_index].kind;
        }

        // one column set onto another by name, size and kind: `from` filled for the destination's, and what the source
        // had that went nowhere and what the destination has that nothing came to counted into `lost`
        static void _match_columns(const _column_t *source_columns, const _column_facts_t *source_facts, uint32_t source_count, const _column_t *columns, const _column_facts_t *facts, uint32_t count, uint8_t *from, clone_report_t *lost)
        {
            uint32_t carried = 0;
            for (uint32_t column_index = 0; column_index < count; column_index++)
            {
                from[column_index] = NO_SOURCE;
                for (uint32_t source_index = 0; source_index < source_count; source_index++)
                {
                    if (_same_column(columns, facts, column_index, source_columns, source_facts, source_index))
                    {
                        from[column_index] = (uint8_t)source_index;
                        carried++;
                        break;
                    }
                }
                lost->columns_defaulted += from[column_index] == NO_SOURCE ? 1 : 0;
            }
            lost->columns_dropped += source_count - carried;
        }

        // across trees only: `out` filled whole
        static bool _match_type(_tree_t *source, _tree_t *destination, uint32_t source_type, clone_match_t match, _type_match_t *out)
        {
            _type_t *pool = &source->types[source_type];
            *out = {};
            out->source_type = source_type;
            uint32_t found = _find_type(destination, pool->name);
            if (found == 0)
            {
                set_error("nodes: clone: the destination has no type '%s'", pool->name);
                return false;
            }
            _type_t *twin = &destination->types[found];
            out->type = found;
            _match_columns(pool->columns, pool->facts, pool->column_count, twin->columns, twin->facts, twin->column_count, out->column_from, &out->lost);
            uint32_t aspects_carried = 0;
            for (uint32_t position = 0; position < twin->aspect_count; position++)
            {
                _aspect_t *aspect = &destination->aspects[twin->aspects[position]];
                out->aspect_from[position] = NO_SOURCE;
                for (uint32_t source_position = 0; source_position < pool->aspect_count; source_position++)
                {
                    _aspect_t *source_aspect = &source->aspects[pool->aspects[source_position]];
                    if (strcmp(aspect->name, source_aspect->name) == 0)
                    {
                        out->aspect_from[position] = (uint8_t)source_position;
                        aspects_carried++;
                        _match_columns(source_aspect->columns, source_aspect->facts, source_aspect->column_count, aspect->columns, aspect->facts, aspect->column_count, out->aspect_column_from[position], &out->lost);
                        break;
                    }
                }
                out->lost.aspects_defaulted += out->aspect_from[position] == NO_SOURCE ? 1 : 0;
            }
            out->lost.aspects_dropped = pool->aspect_count - aspects_carried;
            if (match == clone_match_t::exact && (out->lost.columns_dropped || out->lost.columns_defaulted || out->lost.aspects_dropped || out->lost.aspects_defaulted))
            {
                // the rule of an exact clone: every column and aspect carried, in the same place
                set_error("nodes: clone: type '%s' differs between the trees", pool->name);
                return false;
            }
            if (match == clone_match_t::exact)
            {
                for (uint32_t column_index = 0; column_index < twin->column_count; column_index++)
                {
                    if (out->column_from[column_index] != column_index)
                    {
                        set_error("nodes: clone: column '%s.%s' differs between the trees", pool->name, twin->facts[column_index].name);
                        return false;
                    }
                }
                for (uint32_t position = 0; position < twin->aspect_count; position++)
                {
                    _aspect_t *aspect = &destination->aspects[twin->aspects[position]];
                    bool in_place = out->aspect_from[position] == position;
                    for (uint32_t column_index = 0; column_index < aspect->column_count && in_place; column_index++)
                    {
                        in_place = out->aspect_column_from[position][column_index] == column_index;
                    }
                    if (!in_place)
                    {
                        set_error("nodes: clone: aspect '%s' of type '%s' differs between the trees", aspect->name, pool->name);
                        return false;
                    }
                }
            }
            return true;
        }

        // a source type's match, null where none was made yet
        static _type_match_t *_find_match(_type_matches_t *matches, uint32_t source_type)
        {
            if (matches->last && matches->last->source_type == source_type)
            {
                return matches->last;
            }
            _type_match_t *found = nullptr;
            for (uint32_t place = 0; place < matches->in_place_count && !found; place++)
            {
                found = matches->in_place[place].source_type == source_type ? &matches->in_place[place] : nullptr;
            }
            if (!found && matches->more.allocator)
            {
                uint32_t *place = map_get(&matches->more_by_type, source_type);
                found = place ? &matches->more.data[*place] : nullptr;
            }
            matches->last = found ? found : matches->last;
            return found;
        }

        // room for a source type's match: in place while there is room, then on the heap; null where the heap refused
        static _type_match_t *_add_match(_type_matches_t *matches, allocator_t *allocator, uint32_t source_type)
        {
            if (matches->in_place_count < CLONE_MATCHES_IN_PLACE)
            {
                return &matches->in_place[matches->in_place_count++];
            }
            if (!matches->more.allocator)
            {
                list_init(&matches->more, allocator, CLONE_MATCHES_IN_PLACE);
                map_init(&matches->more_by_type, allocator, CLONE_MATCHES_IN_PLACE);
            }
            uint32_t place = matches->more.length;
            if (!list_push_zeroed(&matches->more) || !map_set(&matches->more_by_type, source_type, place))
            {
                set_error("nodes: clone: no room for the match of a %u-th type", matches->in_place_count + place + 1);
                return nullptr;
            }
            matches->last = nullptr; // `more` may have moved
            return &matches->more.data[place];
        }

        static void _matches_free(_type_matches_t *matches)
        {
            if (matches->more.allocator)
            {
                list_free(&matches->more);
                map_free(&matches->more_by_type);
            }
        }

        static void _remap_reference(node_t *reference, tree_t *from, map_t<uint32_t, uint32_t> *positions, const node_t *copies, bool cross)
        {
            if (!_slot(from, *reference))
            {
                return; // not a live node of the source: left as it is, whatever it is
            }
            uint32_t *position = map_get(positions, handle_index(reference->handle));
            if (position)
            {
                *reference = copies[*position];
            }
            else if (cross)
            {
                *reference = {}; // a handle of another tree means nothing here
            }
        }

        // the matched columns of one row copied from the source's row; the rest keep the default create stamped
        static void _copy_matched(_column_t *columns, uint32_t count, uint32_t row, const uint8_t *from, const _column_t *source_columns, uint32_t source_row)
        {
            for (uint32_t column_index = 0; column_index < count; column_index++)
            {
                const _column_t *source_column = from[column_index] == NO_SOURCE ? nullptr : &source_columns[from[column_index]];
                if (source_column && columns[column_index].size > 0)
                {
                    memcpy(_row(&columns[column_index], row), source_column->data + (size_t)source_row * source_column->size, columns[column_index].size);
                }
            }
        }

        static node_t _clone(tree_t *from, node_t root, tree_t *to, node_t parent_node, const clone_options_t &options)
        {
            _tree_t *source = _state(from);
            _tree_t *destination = _state(to);
            if (!source || !destination || !_slot(from, root) || !_structural(destination, "clone"))
            {
                return {};
            }
            bool cross = source != destination;
            uint32_t *sources;
            uint32_t *parent_positions;
            uint32_t gathered_capacity;
            uint32_t count = _gather(source, handle_index(root.handle), &sources, &parent_positions, &gathered_capacity);
            allocator_t *allocator = destination->allocator;

            // the types matched before anything is created, and a type that gives something back with nothing to say
            // what a copy holds refused, also before; in one tree every type is itself and nothing is matched
            _type_matches_t matches; // not `= {}`: the room in place is written only as it is taken, 1.6 KB a clone spared
            matches.in_place_count = 0;
            matches.more = {};
            matches.more_by_type = {};
            matches.last = nullptr;
            bool references = false;
            bool refused = false;
            for (uint32_t position = 0; position < count && !refused; position++)
            {
                uint32_t source_type = source->slots[sources[position]].type;
                uint32_t copy_type = source_type;
                if (cross)
                {
                    _type_match_t *match = _find_match(&matches, source_type);
                    if (match)
                    {
                        continue; // its type answered already
                    }
                    match = _add_match(&matches, allocator, source_type);
                    if (!match || !_match_type(source, destination, source_type, options.match, match))
                    {
                        refused = true;
                        break;
                    }
                    copy_type = match->type;
                }
                _type_t *copy_pool = &destination->types[copy_type];
                if (copy_pool->release && !copy_pool->clone_hook)
                {
                    set_error("nodes: clone: type '%s' gives something back when a node dies and says nothing of what a copy holds: set_clone", copy_pool->name);
                    refused = true;
                    break;
                }
                references = references || copy_pool->references;
            }
            if (refused)
            {
                _matches_free(&matches);
                _gather_free(source, gathered_capacity, sources, parent_positions);
                return {};
            }

            node_t *copies = allocate_array<node_t>(allocator, count);
            for (uint32_t position = 0; position < count; position++)
            {
                uint32_t source_index = sources[position];
                uint32_t source_type = source->slots[source_index].type;
                const _type_match_t *match = cross ? _find_match(&matches, source_type) : nullptr;
                node_t copy = create(to, type_t{match ? match->type : source_type}); // may grow the destination's arrays
                copies[position] = copy;
                _slot_t *source_slot = &source->slots[source_index]; // within one tree that growth moved the source's slots too
                _type_t *source_pool = &source->types[source_type];
                _slot_t *copy_slot = &destination->slots[handle_index(copy.handle)];
                _type_t *copy_pool = &destination->types[copy_slot->type];
                if (match)
                {
                    _copy_matched(copy_pool->columns, copy_pool->column_count, copy_slot->row, match->column_from, source_pool->columns, source_slot->row);
                }
                else
                {
                    _columns_copy_row(copy_pool->columns, copy_pool->column_count, copy_slot->row, source_pool->columns, source_slot->row);
                }
                for (uint32_t aspect_position = 0; aspect_position < copy_pool->aspect_count; aspect_position++)
                {
                    uint8_t source_position = match ? match->aspect_from[aspect_position] : (uint8_t)aspect_position;
                    if (source_position == NO_SOURCE)
                    {
                        continue; // an aspect the source's type had not: its defaults, as create stamped them
                    }
                    _aspect_t *source_aspect = &source->aspects[source_pool->aspects[source_position]];
                    _aspect_t *copy_aspect = &destination->aspects[copy_pool->aspects[aspect_position]];
                    uint32_t copy_row = copy_slot->aspect_row[aspect_position];
                    if (match)
                    {
                        _copy_matched(copy_aspect->columns, copy_aspect->column_count, copy_row, match->aspect_column_from[aspect_position], source_aspect->columns, source_slot->aspect_row[source_position]);
                    }
                    else
                    {
                        _columns_copy_row(copy_aspect->columns, copy_aspect->column_count, copy_row, source_aspect->columns, source_slot->aspect_row[source_position]);
                    }
                    copy_aspect->ancestry_ticks[copy_row] = _stamp(destination); // it is new here whatever the source's row said
                }
                copy_slot->name = source_slot->name == NO_INDEX ? NO_INDEX : (cross ? _intern(destination, source->strings.entries[source_slot->name]) : source_slot->name);
                _name_hold(destination, copy_slot->name);
                copy_slot->user_flags = source_slot->user_flags;
                copy_slot->flags = source_slot->flags & (uint8_t)~(SLOT_UNIQUE | SLOT_DISABLED_ABOVE); // alive as its source is; a claim is a map entry two nodes cannot share: re-offered once the tree is linked; what is above it, its links say
                if (!_enabled_here(copy_slot->flags))
                {
                    _enabled_rows(destination, handle_index(copy.handle), false); // created enabled; its own flag came with it
                }
                if (position == 0)
                {
                    if (_slot(to, parent_node))
                    {
                        attach(to, copy, parent_node); // the guarded path, once
                    }
                }
                else
                {
                    // a fresh node cannot be its own ancestor: the internal links, without the guard's O(depth) walk
                    // per node, and the walk for a node with no children yet - its rows' parents written, its tick
                    _unlink(destination, handle_index(copy.handle));
                    _append(destination, handle_index(copy.handle), handle_index(copies[parent_positions[position]].handle));
                    _structure_changed(destination, handle_index(copy.handle));
                }
            }
            // unique names, now that every copy knows its scope
            for (uint32_t position = 0; position < count; position++)
            {
                if (source->slots[sources[position]].flags & SLOT_UNIQUE)
                {
                    set_unique(to, copies[position], true);
                }
            }
            // references inside the subtree follow their targets onto the copies
            if (references)
            {
                map_t<uint32_t, uint32_t> positions;
                map_init(&positions, allocator, count);
                for (uint32_t position = 0; position < count; position++)
                {
                    map_set(&positions, sources[position], position);
                }
                for (uint32_t position = 0; position < count; position++)
                {
                    _slot_t *copy_slot = &destination->slots[handle_index(copies[position].handle)];
                    _type_t *pool = &destination->types[copy_slot->type];
                    if (!pool->references)
                    {
                        continue;
                    }
                    for (uint32_t column_index = 0; column_index < pool->column_count; column_index++)
                    {
                        _column_t *column = &pool->columns[column_index];
                        if (pool->facts[column_index].kind == value_kind_t::node_reference && column->size == sizeof(node_t))
                        {
                            _remap_reference((node_t *)_row(column, copy_slot->row), from, &positions, copies, cross);
                        }
                    }
                    for (uint32_t aspect_position = 0; aspect_position < pool->aspect_count; aspect_position++)
                    {
                        _aspect_t *aspect = &destination->aspects[pool->aspects[aspect_position]];
                        for (uint32_t column_index = 0; column_index < aspect->column_count; column_index++)
                        {
                            _column_t *column = &aspect->columns[column_index];
                            if (aspect->facts[column_index].kind == value_kind_t::node_reference && column->size == sizeof(node_t))
                            {
                                _remap_reference((node_t *)_row(column, copy_slot->aspect_row[aspect_position]), from, &positions, copies, cross);
                            }
                        }
                    }
                }
                map_free(&positions);
            }
            // the copy stands: each type's hook replaces, in the copy's pre-order, what must not be shared - under the lock,
            // since a hook changes no structure
            destination->lock_count++;
            for (uint32_t position = 0; position < count; position++)
            {
                _type_t *copy_pool = &destination->types[destination->slots[handle_index(copies[position].handle)].type];
                if (copy_pool->clone_hook)
                {
                    copy_pool->clone_hook(from, _handle_at(source, sources[position]), to, copies[position], copy_pool->clone_user_data);
                }
            }
            destination->lock_count--;
            if (options.report)
            {
                options.report->nodes += count;
                for (uint32_t position = 0; position < count && cross; position++) // in one tree nothing is lost
                {
                    const clone_report_t *lost = &_find_match(&matches, source->slots[sources[position]].type)->lost;
                    options.report->columns_dropped += lost->columns_dropped;
                    options.report->columns_defaulted += lost->columns_defaulted;
                    options.report->aspects_dropped += lost->aspects_dropped;
                    options.report->aspects_defaulted += lost->aspects_defaulted;
                }
            }
            node_t result = copies[0];
            free(allocator, copies, (size_t)count * sizeof(node_t));
            _matches_free(&matches);
            _gather_free(source, gathered_capacity, sources, parent_positions);
            return result;
        }

        node_t clone(tree_t *tree, node_t root, node_t parent_node)
        {
            return _clone(tree, root, tree, parent_node, {});
        }

        node_t clone(tree_t *from, node_t root, tree_t *to, node_t parent_node)
        {
            return _clone(from, root, to, parent_node, {});
        }

        node_t clone(tree_t *from, node_t root, tree_t *to, node_t parent_node, const clone_options_t &options)
        {
            return _clone(from, root, to, parent_node, options);
        }
    } // namespace nodes
} // namespace pyco
