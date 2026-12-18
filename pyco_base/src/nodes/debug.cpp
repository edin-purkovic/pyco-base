// pyco_base/src/nodes/debug.cpp - what checks a tree: `validate`, every invariant the
// other files keep, asked from outside them. A tool's and a test's call, never a frame's: it walks
// every slot, every row and the whole hierarchy, and allocates scratch for the walk.

#include "internal.h"
#include <stdarg.h>

namespace pyco
{
    namespace nodes
    {
        struct _check_t
        {
            char *out;
            uint32_t out_size;
        };

        // the first broken invariant, in a sentence: false, always, so a check reads `return _broken(...)`
        static bool _broken(_check_t *check, const char *format, ...) PYCO_PRINTF_LIKE(2, 3);
        static bool _broken(_check_t *check, const char *format, ...)
        {
            if (check->out && check->out_size > 0)
            {
                va_list arguments;
                va_start(arguments, format);
                vsnprintf(check->out, check->out_size, format, arguments);
                va_end(arguments);
            }
            return false;
        }

        static bool _alive(_tree_t *state, uint32_t index) { return _index_alive(state, index); }

        static uint32_t _expected_nearest(_tree_t *state, uint32_t aspect_index, uint32_t owner)
        {
            for (uint32_t parent_index = state->slots[owner].parent; parent_index != NO_INDEX; parent_index = state->slots[parent_index].parent)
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

        // the slots: free list, back-maps, links and what the slot keeps of them
        static bool _check_slots(_tree_t *state, _check_t *check, uint8_t *seen)
        {
            uint32_t alive = 0;
            for (uint32_t index = 0; index < state->slot_count; index++)
            {
                alive += _alive(state, index) ? 1 : 0;
            }
            if (alive + state->free_count != state->slot_count)
            {
                return _broken(check, "%u live slots and %u free make %u, not the %u slots", alive, state->free_count, alive + state->free_count, state->slot_count);
            }
            for (uint32_t free_index = 0; free_index < state->free_count; free_index++)
            {
                uint32_t index = state->free_indices[free_index];
                if (index >= state->slot_count || _alive(state, index) || seen[index])
                {
                    return _broken(check, "the free list's entry %u (slot %u) is past the slots, alive, or listed twice", free_index, index);
                }
                seen[index] = 1;
            }
            uint32_t unique_flagged = 0;
            for (uint32_t index = 0; index < state->slot_count; index++)
            {
                if (!_alive(state, index))
                {
                    continue;
                }
                _slot_t *slot = &state->slots[index];
                node_t handle = _handle_at(state, index);
                if (slot->generation == 0)
                {
                    return _broken(check, "slot %u is alive with generation 0", index);
                }
                if (slot->type == 0 || slot->type >= state->type_count)
                {
                    return _broken(check, "slot %u names type %u, of %u", index, slot->type, state->type_count - 1);
                }
                _type_t *pool = &state->types[slot->type];
                if (slot->row >= pool->count || pool->row_slot[slot->row] != index || !equals(pool->row_handle[slot->row], handle))
                {
                    return _broken(check, "slot %u's row %u of type '%s' (%u rows) does not map back to it", index, slot->row, pool->name, pool->count);
                }
                for (uint32_t position = 0; position < MAXIMUM_ASPECTS_PER_NODE; position++)
                {
                    uint32_t row = slot->aspect_row[position];
                    if (position >= pool->aspect_count)
                    {
                        if (row != NO_INDEX)
                        {
                            return _broken(check, "slot %u has an aspect row at position %u its type '%s' has no aspect at", index, position, pool->name);
                        }
                        continue;
                    }
                    _aspect_t *aspect = &state->aspects[pool->aspects[position]];
                    if (row >= aspect->count || aspect->row_slot[row] != index || !equals(aspect->row_handle[row], handle))
                    {
                        return _broken(check, "slot %u's row %u of aspect '%s' (%u rows) does not map back to it", index, row, aspect->name, aspect->count);
                    }
                    if (aspect->owner_types[row].index != slot->type || aspect->owner_rows[row] != slot->row || pool->aspect_rows[position][slot->row] != row)
                    {
                        return _broken(check, "the join of slot %u's row %u of aspect '%s' is wrong: owner type %u row %u, the type's aspect row %u", index, row, aspect->name, aspect->owner_types[row].index, aspect->owner_rows[row], pool->aspect_rows[position][slot->row]);
                    }
                }
                // the links
                uint32_t parent_index = slot->parent;
                if (parent_index != NO_INDEX && !_alive(state, parent_index))
                {
                    return _broken(check, "slot %u's parent %u is not alive", index, parent_index);
                }
                uint32_t first = parent_index == NO_INDEX ? state->first_root : state->slots[parent_index].first_child;
                uint32_t last = parent_index == NO_INDEX ? state->last_root : state->slots[parent_index].last_child;
                if (slot->previous_sibling == NO_INDEX ? first != index : (!_alive(state, slot->previous_sibling) || state->slots[slot->previous_sibling].next_sibling != index || state->slots[slot->previous_sibling].parent != parent_index))
                {
                    return _broken(check, "slot %u's previous sibling %u does not lead back to it under one parent", index, slot->previous_sibling);
                }
                if (slot->next_sibling == NO_INDEX ? last != index : (!_alive(state, slot->next_sibling) || state->slots[slot->next_sibling].previous_sibling != index || state->slots[slot->next_sibling].parent != parent_index))
                {
                    return _broken(check, "slot %u's next sibling %u does not lead back to it under one parent", index, slot->next_sibling);
                }
                uint32_t children = 0;
                for (uint32_t child = slot->first_child; child != NO_INDEX; child = state->slots[child].next_sibling)
                {
                    if (!_alive(state, child) || state->slots[child].parent != index || children > state->slot_count)
                    {
                        return _broken(check, "slot %u's child list reaches %u, which is dead or not its child", index, child);
                    }
                    children++;
                }
                if (children != slot->child_count)
                {
                    return _broken(check, "slot %u keeps a child count of %u and has %u children", index, slot->child_count, children);
                }
                bool above = parent_index != NO_INDEX && !_enabled_here(state->slots[parent_index].flags);
                if (((slot->flags & SLOT_DISABLED_ABOVE) != 0) != above)
                {
                    return _broken(check, "slot %u says it is %sdisabled from above, and its parent says otherwise", index, above ? "not " : "");
                }
                uint8_t answer = _enabled_here(slot->flags) ? 1 : 0;
                if (pool->enabled[slot->row] != answer)
                {
                    return _broken(check, "slot %u's row %u of type '%s' says enabled %u where the flags say %u", index, slot->row, pool->name, pool->enabled[slot->row], answer);
                }
                for (uint32_t position = 0; position < pool->aspect_count; position++)
                {
                    _aspect_t *aspect = &state->aspects[pool->aspects[position]];
                    if (aspect->enabled[slot->aspect_row[position]] != answer)
                    {
                        return _broken(check, "slot %u's row %u of aspect '%s' says enabled %u where the flags say %u", index, slot->aspect_row[position], aspect->name, aspect->enabled[slot->aspect_row[position]], answer);
                    }
                }
                uint32_t depth = parent_index == NO_INDEX ? 0 : state->slots[parent_index].depth + 1;
                if (slot->depth != depth)
                {
                    return _broken(check, "slot %u keeps depth %u, and its parent's says %u", index, slot->depth, depth);
                }
                if (slot->name != NO_INDEX && (slot->name >= state->strings.count || !state->strings.entries[slot->name]))
                {
                    return _broken(check, "slot %u names string %u, which is past the %u or given back", index, slot->name, state->strings.count);
                }
                if (slot->flags & SLOT_UNIQUE)
                {
                    unique_flagged++;
                    node_t *claimed = slot->name == NO_INDEX ? nullptr : map_get(&state->unique_names, ((uint64_t)_scope_index(state, index) << 32) | slot->name);
                    if (!claimed || !equals(*claimed, handle))
                    {
                        return _broken(check, "slot %u is flagged unique and its scope's table does not hold it under its name", index);
                    }
                }
            }
            if (unique_flagged != state->unique_count)
            {
                return _broken(check, "%u slots are flagged unique and the tree counts %u", unique_flagged, state->unique_count);
            }
            // the roots, and no cycle: a walk from the roots reaches every live node once
            uint32_t roots = 0;
            for (uint32_t root = state->first_root; root != NO_INDEX; root = state->slots[root].next_sibling)
            {
                if (!_alive(state, root) || state->slots[root].parent != NO_INDEX || roots > state->slot_count)
                {
                    return _broken(check, "the root list reaches slot %u, which is dead or has a parent", root);
                }
                roots++;
            }
            if (roots != state->root_count)
            {
                return _broken(check, "the tree keeps a root count of %u and has %u roots", state->root_count, roots);
            }
            uint32_t reached = 0;
            for (uint32_t root = state->first_root; root != NO_INDEX; root = state->slots[root].next_sibling)
            {
                uint32_t node = root;
                while (node != NO_INDEX)
                {
                    if (++reached > alive)
                    {
                        return _broken(check, "a walk from the roots reaches more than the %u live nodes: a cycle", alive);
                    }
                    if (state->slots[node].first_child != NO_INDEX)
                    {
                        node = state->slots[node].first_child;
                        continue;
                    }
                    while (node != root && state->slots[node].next_sibling == NO_INDEX)
                    {
                        node = state->slots[node].parent;
                    }
                    node = node == root ? NO_INDEX : state->slots[node].next_sibling;
                }
            }
            if (reached != alive)
            {
                return _broken(check, "a walk from the roots reaches %u of the %u live nodes", reached, alive);
            }
            return true;
        }

        // every entry's carriers counted again, a given-back entry's id on the free list once, and each entry found by
        // its own text through the buckets
        static bool _check_names(_tree_t *state, _check_t *check)
        {
            _string_table_t *table = &state->strings;
            uint32_t *counted = table->count > 0 ? allocate_array<uint32_t>(state->allocator, table->count) : nullptr;
            bool holds = true;
            for (uint32_t index = 0; index < state->slot_count && holds; index++)
            {
                if (_alive(state, index) && state->slots[index].name != NO_INDEX)
                {
                    counted[state->slots[index].name]++;
                }
            }
            uint32_t live = 0;
            for (uint32_t id = 0; id < table->count && holds; id++)
            {
                if (!table->entries[id])
                {
                    continue;
                }
                live++;
                if (counted[id] != table->carriers[id])
                {
                    holds = _broken(check, "name '%s' is carried by %u nodes and counts %u", table->entries[id], counted[id], table->carriers[id]);
                }
                else if (counted[id] == 0 && !table->pinned[id])
                {
                    holds = _broken(check, "name '%s' is carried by no node and not interned, yet held", table->entries[id]);
                }
                else if (_lookup(state, table->entries[id]) != id)
                {
                    holds = _broken(check, "name '%s' is not found through the buckets", table->entries[id]);
                }
            }
            if (holds && live != table->live)
            {
                holds = _broken(check, "%u names are held and the table counts %u", live, table->live);
            }
            if (holds && live + table->free_count != table->count)
            {
                holds = _broken(check, "%u names held and %u ids free make %u, not the %u handed out", live, table->free_count, live + table->free_count, table->count);
            }
            for (uint32_t free_index = 0; free_index < table->free_count && holds; free_index++)
            {
                uint32_t id = table->free_ids[free_index];
                if (id >= table->count || table->entries[id])
                {
                    holds = _broken(check, "the free name id %u is past the ids or held", id);
                }
            }
            free(state->allocator, counted, (size_t)table->count * sizeof(uint32_t));
            return holds;
        }

        static bool _check_pools(_tree_t *state, _check_t *check)
        {
            for (uint32_t type_index = 1; type_index < state->type_count; type_index++)
            {
                _type_t *pool = &state->types[type_index];
                for (uint32_t row = 0; row < pool->count; row++)
                {
                    uint32_t index = pool->row_slot[row];
                    if (!_alive(state, index) || state->slots[index].type != type_index || state->slots[index].row != row)
                    {
                        return _broken(check, "type '%s''s row %u names slot %u, which is dead or not that row", pool->name, row, index);
                    }
                }
            }
            return true;
        }

        static bool _check_aspects(_tree_t *state, _check_t *check, uint32_t *scratch)
        {
            for (uint32_t aspect_index = 1; aspect_index < state->aspect_count; aspect_index++)
            {
                _aspect_t *aspect = &state->aspects[aspect_index];
                for (uint32_t row = 0; row < aspect->count; row++)
                {
                    uint32_t index = aspect->row_slot[row];
                    uint32_t position = _alive(state, index) ? _aspect_position(&state->types[state->slots[index].type], aspect_index) : NO_INDEX;
                    if (position == NO_INDEX || state->slots[index].aspect_row[position] != row)
                    {
                        return _broken(check, "aspect '%s''s row %u names slot %u, which is dead, does not carry it, or keeps another row", aspect->name, row, index);
                    }
                }
                if (aspect->order == aspect_order_t::none || aspect->order_dirty)
                {
                    continue; // nothing claimed of the order
                }
                for (uint32_t row = 0; row < aspect->count; row++)
                {
                    uint32_t expected = _expected_nearest(state, aspect_index, aspect->row_slot[row]);
                    if (aspect->parents[row] != expected)
                    {
                        return _broken(check, "aspect '%s' is in order and row %u's parent is %u where the hierarchy says %u", aspect->name, row, aspect->parents[row], expected);
                    }
                    if (expected != NO_INDEX && expected >= row)
                    {
                        return _broken(check, "aspect '%s' is in order and row %u's parent row %u is not before it", aspect->name, row, expected);
                    }
                }
                if (aspect->order != aspect_order_t::subtree)
                {
                    continue;
                }
                // pre-order of the whole forest, siblings in authored order: the rows met are 0, 1, 2 ...
                uint32_t next = 0;
                for (uint32_t root = state->first_root; root != NO_INDEX; root = state->slots[root].next_sibling)
                {
                    uint32_t node = root;
                    while (node != NO_INDEX)
                    {
                        uint32_t position = _aspect_position(&state->types[state->slots[node].type], aspect_index);
                        if (position != NO_INDEX)
                        {
                            if (state->slots[node].aspect_row[position] != next)
                            {
                                return _broken(check, "aspect '%s' is in subtree order and slot %u holds row %u where pre-order puts row %u", aspect->name, node, state->slots[node].aspect_row[position], next);
                            }
                            next++;
                        }
                        if (state->slots[node].first_child != NO_INDEX)
                        {
                            node = state->slots[node].first_child;
                            continue;
                        }
                        while (node != root && state->slots[node].next_sibling == NO_INDEX)
                        {
                            node = state->slots[node].parent;
                        }
                        node = node == root ? NO_INDEX : state->slots[node].next_sibling;
                    }
                }
                for (uint32_t row = 0; row < aspect->count; row++)
                {
                    scratch[row] = row + 1;
                }
                for (uint32_t row = aspect->count; row > 0;)
                {
                    row--;
                    uint32_t parent_row = aspect->parents[row];
                    if (parent_row != NO_INDEX && scratch[row] > scratch[parent_row])
                    {
                        scratch[parent_row] = scratch[row];
                    }
                }
                for (uint32_t row = 0; row < aspect->count; row++)
                {
                    if (aspect->subtree_ends[row] != scratch[row])
                    {
                        return _broken(check, "aspect '%s''s row %u ends its subtree at %u, where its descendants end at %u", aspect->name, row, aspect->subtree_ends[row], scratch[row]);
                    }
                }
            }
            return true;
        }

        bool validate(tree_t *tree, char *out_problem, uint32_t out_size)
        {
            _check_t check = {out_problem, out_size};
            if (out_problem && out_size > 0)
            {
                out_problem[0] = '\0';
            }
            _tree_t *state = _state(tree);
            if (!state)
            {
                return true; // = {} holds nothing, so breaks nothing
            }
            uint32_t widest = state->slot_count;
            for (uint32_t aspect_index = 1; aspect_index < state->aspect_count; aspect_index++)
            {
                widest = state->aspects[aspect_index].count > widest ? state->aspects[aspect_index].count : widest;
            }
            uint32_t scratch_count = widest > 0 ? widest : 1;
            uint32_t *scratch = allocate_array<uint32_t>(state->allocator, scratch_count); // zeroed
            bool holds = _check_slots(state, &check, (uint8_t *)scratch) && _check_pools(state, &check) && _check_aspects(state, &check, scratch) && _check_names(state, &check);
            free(state->allocator, scratch, (size_t)scratch_count * sizeof(uint32_t));
            return holds;
        }

        // ---- a handle's story ----------------------------------------------------------------

        struct _story_t
        {
            handle_state_t state;
            uint32_t index;
            uint32_t ago;       // stale: the deaths since this handle's node
            const char *reason; // foreign: why, a format taking the index and one number
            uint32_t number;
        };

        // where a generation lies in a slot's sequence: the steps from its first, the values running 1 .. the mask
        static uint32_t _generation_position(uint32_t generation, uint32_t first) { return (generation + HANDLE_GENERATION_MASK - first) % HANDLE_GENERATION_MASK; }

        static _story_t _story(_tree_t *state, node_t node)
        {
            _story_t story = {};
            if (!state || !handle_is_valid(node.handle))
            {
                return story;
            }
            story.state = handle_state_t::foreign;
            story.index = handle_index(node.handle);
            if (handle_type(node.handle) == handle_type_t::pending_node)
            {
                story.reason = "a pending node of a commands buffer, its #%u, the buffer's serial %u";
                story.number = handle_generation(node.handle);
                return story;
            }
            if (handle_type(node.handle) != handle_type_t::node)
            {
                story.reason = "not a node handle (slot %u, handle type %u)";
                story.number = (uint32_t)handle_type(node.handle);
                return story;
            }
            if (story.index >= state->slot_count)
            {
                story.reason = "slot %u is past the tree's %u";
                story.number = state->slot_count;
                return story;
            }
            const _slot_t *slot = &state->slots[story.index];
            uint32_t generation = handle_generation(node.handle);
            uint32_t first = _first_generation(state->seed, story.index);
            uint32_t asked = _generation_position(generation, first);
            uint32_t now = _generation_position(slot->generation, first);
            if (generation != 0 && generation == slot->generation && (slot->flags & SLOT_ALIVE))
            {
                story.state = handle_state_t::live;
                return story;
            }
            if (generation != 0 && asked < now)
            {
                story.state = handle_state_t::stale;
                story.ago = now - asked;
                return story;
            }
            story.reason = "slot %u never had generation %u";
            story.number = generation;
            return story;
        }

        handle_state_t handle_state(tree_t *tree, node_t node) { return _story(_state(tree), node).state; }

        // text appended to a fixed buffer, cut to fit and always terminated
        struct _line_t
        {
            char *out;
            uint32_t size;
            uint32_t length;
        };

        static void _say(_line_t *line, const char *format, ...) PYCO_PRINTF_LIKE(2, 3);
        static void _say(_line_t *line, const char *format, ...)
        {
            if (!line->out || line->size == 0 || line->length + 1 >= line->size)
            {
                return;
            }
            va_list arguments;
            va_start(arguments, format);
            int32_t written = vsnprintf(line->out + line->length, line->size - line->length, format, arguments);
            va_end(arguments);
            if (written > 0)
            {
                line->length = minimum(line->length + (uint32_t)written, line->size - 1);
            }
        }

        // a node as a line names it: "its name" or #slot
        static void _say_node(_line_t *line, _tree_t *state, uint32_t index)
        {
            uint32_t name = state->slots[index].name;
            if (name != NO_INDEX)
            {
                _say(line, "\"%s\"", state->strings.entries[name]);
            }
            else
            {
                _say(line, "#%u", index);
            }
        }

        // the path from its scope down to it, each step a name or #slot
        static void _say_path(_line_t *line, tree_t *tree, uint32_t index)
        {
            _tree_t *state = tree->_state;
            uint32_t scope = handle_index(scope_of(tree, _handle_at(state, index)).handle);
            _stack_t steps;
            _stack_init(&steps, state->allocator);
            for (uint32_t cursor = index; cursor != NO_INDEX; cursor = state->slots[cursor].parent)
            {
                _stack_push(&steps, cursor);
                if (cursor == scope)
                {
                    break;
                }
            }
            for (uint32_t step = steps.count; step > 0; step--)
            {
                uint32_t at = steps.items[step - 1];
                uint32_t name = state->slots[at].name;
                if (name != NO_INDEX)
                {
                    _say(line, "%s%s", step == steps.count ? "" : "/", state->strings.entries[name]);
                }
                else
                {
                    _say(line, "%s#%u", step == steps.count ? "" : "/", at);
                }
            }
            _stack_free(&steps);
        }

        uint32_t describe(tree_t *tree, node_t node, char *out, uint32_t out_size)
        {
            _line_t line = {out, out_size, 0};
            if (out && out_size > 0)
            {
                out[0] = '\0';
            }
            _tree_t *state = _state(tree);
            _story_t story = _story(state, node);
            switch (story.state)
            {
            case handle_state_t::none:
                _say(&line, "none");
                break;
            case handle_state_t::foreign:
                _say(&line, "foreign: ");
                _say(&line, story.reason, story.index, story.number);
                break;
            case handle_state_t::stale:
            {
                const _slot_t *slot = &state->slots[story.index];
                _say(&line, "#%u stale: died %u generation%s ago; the slot ", story.index, story.ago, story.ago == 1 ? "" : "s");
                if (slot->flags & SLOT_ALIVE)
                {
                    _say(&line, "now holds ");
                    _say_node(&line, state, story.index);
                    _say(&line, " '%s'", state->types[slot->type].name);
                }
                else
                {
                    _say(&line, "is free");
                }
                break;
            }
            case handle_state_t::live:
            {
                const _slot_t *slot = &state->slots[story.index];
                const _type_t *pool = &state->types[slot->type];
                _say(&line, "#%u ", story.index);
                if (slot->name != NO_INDEX)
                {
                    _say(&line, "\"%s\" ", state->strings.entries[slot->name]);
                }
                _say(&line, "'%s' at ", pool->name);
                _say_path(&line, tree, story.index);
                _say(&line, "; parent ");
                if (slot->parent == NO_INDEX)
                {
                    _say(&line, "none");
                }
                else
                {
                    _say_node(&line, state, slot->parent);
                }
                _say(&line, "; %u child%s; depth %u; rows: %s %u", slot->child_count, slot->child_count == 1 ? "" : "ren", slot->depth, pool->name, slot->row);
                for (uint32_t position = 0; position < pool->aspect_count; position++)
                {
                    _say(&line, ", %s %u", state->aspects[pool->aspects[position]].name, slot->aspect_row[position]);
                }
                break;
            }
            }
            return line.length;
        }

        // ---- the print ------------------------------------------------------------------------------------

        // text appended to a list, kept terminated past its length
        static void _print(list_t<char> *out, const char *format, ...) PYCO_PRINTF_LIKE(2, 3);
        static void _print(list_t<char> *out, const char *format, ...)
        {
            char buffer[512];
            va_list arguments;
            va_start(arguments, format);
            int32_t written = vsnprintf(buffer, sizeof(buffer), format, arguments);
            va_end(arguments);
            uint32_t length = written < 0 ? 0 : minimum((uint32_t)written, (uint32_t)sizeof(buffer) - 1);
            if (!list_reserve_more(out, length + 1))
            {
                return;
            }
            memcpy(out->data + out->length, buffer, length);
            out->length += length;
            out->data[out->length] = '\0';
        }

        // a value by its kind; a kind the print does not spell out, by its size
        static void _print_value(list_t<char> *out, value_kind_t kind, const uint8_t *bytes, uint32_t size)
        {
            if (size < value_kind_size(kind)) // nothing checks a kind against its size: never a byte past the value
            {
                _print(out, "%u bytes", size);
                return;
            }
            float32_t floats[16] = {};
            memcpy(floats, bytes, minimum(size, (uint32_t)sizeof(floats)));
            switch (kind)
            {
            case value_kind_t::boolean:
                _print(out, "%s", bytes[0] ? "true" : "false");
                return;
            case value_kind_t::int8:
                _print(out, "%d", (int32_t)(int8_t)bytes[0]);
                return;
            case value_kind_t::uint8:
                _print(out, "%u", (uint32_t)bytes[0]);
                return;
            case value_kind_t::int16:
            case value_kind_t::uint16:
            {
                uint16_t value;
                memcpy(&value, bytes, sizeof(value));
                _print(out, kind == value_kind_t::int16 ? "%d" : "%u", kind == value_kind_t::int16 ? (int32_t)(int16_t)value : (int32_t)value);
                return;
            }
            case value_kind_t::int32:
            case value_kind_t::uint32:
            {
                uint32_t value;
                memcpy(&value, bytes, sizeof(value));
                _print(out, kind == value_kind_t::int32 ? "%d" : "%u", value);
                return;
            }
            case value_kind_t::int64:
            case value_kind_t::uint64:
            case value_kind_t::handle:
            {
                uint64_t value;
                memcpy(&value, bytes, sizeof(value));
                _print(out, kind == value_kind_t::int64 ? "%lld" : (kind == value_kind_t::uint64 ? "%llu" : "0x%llx"), (unsigned long long)value);
                return;
            }
            case value_kind_t::float32:
                _print(out, "%g", (float64_t)floats[0]);
                return;
            case value_kind_t::float64:
            {
                float64_t value;
                memcpy(&value, bytes, sizeof(value));
                _print(out, "%g", value);
                return;
            }
            case value_kind_t::vector2:
                _print(out, "(%g, %g)", (float64_t)floats[0], (float64_t)floats[1]);
                return;
            case value_kind_t::vector3:
                _print(out, "(%g, %g, %g)", (float64_t)floats[0], (float64_t)floats[1], (float64_t)floats[2]);
                return;
            case value_kind_t::vector4:
            case value_kind_t::quaternion:
            case value_kind_t::color:
                _print(out, "(%g, %g, %g, %g)", (float64_t)floats[0], (float64_t)floats[1], (float64_t)floats[2], (float64_t)floats[3]);
                return;
            case value_kind_t::matrix4:
                _print(out, "matrix4, translation (%g, %g, %g)", (float64_t)floats[12], (float64_t)floats[13], (float64_t)floats[14]);
                return;
            case value_kind_t::transform2x3:
                _print(out, "(%g %g %g %g %g %g)", (float64_t)floats[0], (float64_t)floats[1], (float64_t)floats[2], (float64_t)floats[3], (float64_t)floats[4], (float64_t)floats[5]);
                return;
            case value_kind_t::string:
                _print(out, "\"%.*s\"", (int32_t)strnlen((const char *)bytes, size), (const char *)bytes);
                return;
            case value_kind_t::node_reference:
            {
                node_t value;
                memcpy(&value, bytes, sizeof(value));
                if (!handle_is_valid(value.handle))
                {
                    _print(out, "none");
                }
                else
                {
                    _print(out, "#%u", handle_index(value.handle));
                }
                return;
            }
            case value_kind_t::raw:
            case value_kind_t::structure:
                _print(out, "%u bytes", size);
                return;
            }
        }

        // a column's lines: its value, or each member's under a structure that names its members
        static void _print_column(list_t<char> *out, uint32_t indent, const char *prefix, const _column_t *column, const _column_facts_t *facts, const _reflection_t *reflection, uint32_t column_index, uint32_t row)
        {
            const uint8_t *bytes = column->data + (size_t)row * column->size;
            uint32_t members = reflection ? reflection->member_counts[column_index] : 0;
            if (members == 0)
            {
                _print(out, "%*s%s%s: ", indent, "", prefix, facts->name);
                _print_value(out, facts->kind, bytes, column->size);
                _print(out, "\n");
                return;
            }
            _print(out, "%*s%s%s:\n", indent, "", prefix, facts->name);
            for (uint32_t member_index = 0; member_index < members; member_index++)
            {
                const _member_t *member = &reflection->members[reflection->member_first[column_index] + member_index];
                _print(out, "%*s%s: ", indent + 2, "", member->name);
                _print_value(out, member->kind, bytes + member->offset, member->size);
                _print(out, "\n");
            }
        }

        static void _print_node(list_t<char> *out, tree_t *tree, uint32_t index, uint32_t depth, bool columns)
        {
            _tree_t *state = tree->_state;
            const _slot_t *slot = &state->slots[index];
            const _type_t *pool = &state->types[slot->type];
            _print(out, "%*s", depth * 2, "");
            if (slot->name != NO_INDEX)
            {
                _print(out, "%s", state->strings.entries[slot->name]);
            }
            else
            {
                _print(out, "#%u", index);
            }
            _print(out, " '%s'", pool->name);
            if (slot->flags & SLOT_DISABLED)
            {
                _print(out, " disabled");
            }
            if (slot->flags & SLOT_SCOPE)
            {
                _print(out, " scope");
            }
            if (slot->flags & SLOT_UNIQUE)
            {
                _print(out, " unique");
            }
            if (slot->user_flags != 0)
            {
                _print(out, " user 0x%02x", slot->user_flags);
            }
            _print(out, "\n");
            if (!columns)
            {
                return;
            }
            for (uint32_t column_index = 0; column_index < pool->column_count; column_index++)
            {
                _print_column(out, depth * 2 + 2, "", &pool->columns[column_index], &pool->facts[column_index], pool->reflection, column_index, slot->row);
            }
            for (uint32_t position = 0; position < pool->aspect_count; position++)
            {
                const _aspect_t *aspect = &state->aspects[pool->aspects[position]];
                char prefix[MAXIMUM_NAME_LENGTH + 2];
                snprintf(prefix, sizeof(prefix), "%s.", aspect->name);
                for (uint32_t column_index = 0; column_index < aspect->column_count; column_index++)
                {
                    _print_column(out, depth * 2 + 2, prefix, &aspect->columns[column_index], &aspect->facts[column_index], aspect->reflection, column_index, slot->aspect_row[position]);
                }
            }
        }

        void dump(tree_t *tree, node_t root, list_t<char> *out, const dump_options_t &options)
        {
            _tree_t *state = _state(tree);
            if (!state || !out || (handle_is_valid(root.handle) && !valid(tree, root)))
            {
                return; // {} is the whole tree; a root that is not a live node prints nothing
            }
            uint32_t root_index = handle_index(root.handle);
            uint32_t base = valid(tree, root) ? state->slots[root_index].depth : 0;
            uint32_t printed = 0;
            node_t node = valid(tree, root) ? root : first_root(tree);
            while (valid(tree, node))
            {
                uint32_t index = handle_index(node.handle);
                const _slot_t *slot = &state->slots[index];
                if (options.maximum_nodes != 0 && printed == options.maximum_nodes)
                {
                    _print(out, "... cut at %u nodes\n", options.maximum_nodes);
                    return;
                }
                uint32_t depth = slot->depth - base;
                _print_node(out, tree, index, depth, options.columns);
                printed++;
                if (options.maximum_depth != 0 && depth == options.maximum_depth && slot->child_count > 0)
                {
                    _print(out, "%*s... %u child%s cut at depth %u\n", (depth + 1) * 2, "", slot->child_count, slot->child_count == 1 ? "" : "ren", options.maximum_depth);
                    node = next_skipping_children(tree, root, node);
                }
                else
                {
                    node = next_in_subtree(tree, root, node);
                }
            }
        }
    } // namespace nodes
} // namespace pyco
