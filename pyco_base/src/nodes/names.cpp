// pyco_base/src/nodes/names.cpp - the interned string table, names, scopes and unique names, and
// the one path grammar both ways.
//
// A unique name is unique within its scope - the nearest node flagged as a scope at or above it,
// else the topmost ancestor. The map behind it is kept by the mutations themselves (rename,
// reparent, destroy, clone) and never by a caller: FIRST registrant wins a contested name, and a
// loser is demoted to an ordinary node rather than refused, since a rename must never fail
// because of a lookup table.

#include "internal.h"

namespace pyco
{
    namespace nodes
    {
        // ---- the interned table ---------------------------------------------------------------

        static uint32_t _text_hash(const char *text)
        {
            return hash_fnv1a_32(text, strlen(text));
        }

        static uint32_t _lookup_hashed(_tree_t *state, const char *text, uint32_t hash)
        {
            _string_table_t *table = &state->strings;
            if (table->bucket_capacity == 0)
            {
                return NO_INDEX;
            }
            uint32_t mask = table->bucket_capacity - 1;
            for (uint32_t probe = hash & mask;; probe = (probe + 1) & mask)
            {
                uint32_t id = table->buckets[probe];
                if (id == NO_INDEX)
                {
                    return NO_INDEX;
                }
                if (table->hashes[id] == hash && strcmp(table->entries[id], text) == 0)
                {
                    return id;
                }
            }
        }

        uint32_t _lookup(_tree_t *state, const char *text)
        {
            return text ? _lookup_hashed(state, text, _text_hash(text)) : NO_INDEX;
        }

        static void _bucket_insert(_string_table_t *table, uint32_t id)
        {
            uint32_t mask = table->bucket_capacity - 1;
            uint32_t probe = table->hashes[id] & mask;
            while (table->buckets[probe] != NO_INDEX)
            {
                probe = (probe + 1) & mask;
            }
            table->buckets[probe] = id;
        }

        // the id's bucket emptied, and the run after it shifted back so every probe still finds what it looks for:
        // an entry moves into the hole when its home is not between the hole and it
        static void _bucket_remove(_string_table_t *table, uint32_t id)
        {
            uint32_t mask = table->bucket_capacity - 1;
            uint32_t hole = table->hashes[id] & mask;
            while (table->buckets[hole] != id)
            {
                hole = (hole + 1) & mask;
            }
            table->buckets[hole] = NO_INDEX;
            for (uint32_t probe = (hole + 1) & mask; table->buckets[probe] != NO_INDEX; probe = (probe + 1) & mask)
            {
                uint32_t home = table->hashes[table->buckets[probe]] & mask;
                bool stays = hole <= probe ? (home > hole && home <= probe) : (home > hole || home <= probe);
                if (!stays)
                {
                    table->buckets[hole] = table->buckets[probe];
                    table->buckets[probe] = NO_INDEX;
                    hole = probe;
                }
            }
        }

        static void _rehash(_tree_t *state, uint32_t new_bucket_capacity)
        {
            _string_table_t *table = &state->strings;
            free(state->allocator, table->buckets, (size_t)table->bucket_capacity * sizeof(uint32_t));
            table->buckets = new_bucket_capacity > 0 ? allocate_array<uint32_t>(state->allocator, new_bucket_capacity) : nullptr;
            table->bucket_capacity = new_bucket_capacity;
            for (uint32_t bucket = 0; bucket < new_bucket_capacity; bucket++)
            {
                table->buckets[bucket] = NO_INDEX;
            }
            for (uint32_t id = 0; id < table->count; id++)
            {
                if (table->entries[id])
                {
                    _bucket_insert(table, id);
                }
            }
        }

        static void _table_capacity(_tree_t *state, uint32_t new_capacity)
        {
            _string_table_t *table = &state->strings;
            allocator_t *allocator = state->allocator;
            size_t old_count = table->capacity;
            size_t new_count = new_capacity;
            if (new_capacity == 0) // nothing held: nothing kept
            {
                free(allocator, table->entries, old_count * sizeof(char *));
                free(allocator, table->hashes, old_count * sizeof(uint32_t));
                free(allocator, table->carriers, old_count * sizeof(uint32_t));
                free(allocator, table->pinned, old_count);
                table->entries = nullptr;
                table->hashes = nullptr;
                table->carriers = nullptr;
                table->pinned = nullptr;
                table->capacity = 0;
                return;
            }
            table->entries = (char **)_grow(allocator, table->entries, old_count * sizeof(char *), new_count * sizeof(char *), alignof(char *));
            table->hashes = (uint32_t *)_grow(allocator, table->hashes, old_count * sizeof(uint32_t), new_count * sizeof(uint32_t), alignof(uint32_t));
            table->carriers = (uint32_t *)_grow(allocator, table->carriers, old_count * sizeof(uint32_t), new_count * sizeof(uint32_t), alignof(uint32_t));
            table->pinned = (uint8_t *)_grow(allocator, table->pinned, old_count, new_count, 1);
            table->capacity = new_capacity;
        }

        uint32_t _intern(_tree_t *state, const char *text)
        {
            uint32_t hash = _text_hash(text);
            uint32_t existing = _lookup_hashed(state, text, hash);
            if (existing != NO_INDEX)
            {
                return existing;
            }
            _string_table_t *table = &state->strings;
            if ((table->live + 1) * 4 >= table->bucket_capacity * 3) // load under 75 %, so a probe stays short
            {
                _rehash(state, table->bucket_capacity == 0 ? 64 : table->bucket_capacity * 2);
            }
            uint32_t id;
            if (table->free_count > 0)
            {
                id = table->free_ids[--table->free_count];
            }
            else
            {
                if (table->count >= table->capacity)
                {
                    _table_capacity(state, table->capacity == 0 ? 64 : table->capacity * 2);
                }
                id = table->count++;
            }
            size_t length = strlen(text);
            char *copy = (char *)allocate(state->allocator, length + 1, 1);
            memcpy(copy, text, length + 1);
            table->entries[id] = copy;
            table->hashes[id] = hash;
            table->carriers[id] = 0;
            table->pinned[id] = 0;
            table->live++;
            _bucket_insert(table, id);
            return id;
        }

        void _name_hold(_tree_t *state, uint32_t id)
        {
            if (id != NO_INDEX)
            {
                state->strings.carriers[id]++;
            }
        }

        void _name_release(_tree_t *state, uint32_t id)
        {
            _string_table_t *table = &state->strings;
            if (id == NO_INDEX || --table->carriers[id] != 0 || table->pinned[id])
            {
                return;
            }
            _bucket_remove(table, id);
            free(state->allocator, table->entries[id], strlen(table->entries[id]) + 1);
            table->entries[id] = nullptr;
            table->live--;
            if (table->free_count >= table->free_capacity)
            {
                uint32_t new_capacity = table->free_capacity == 0 ? 64 : table->free_capacity * 2;
                table->free_ids = (uint32_t *)_grow(state->allocator, table->free_ids, (size_t)table->free_capacity * sizeof(uint32_t), (size_t)new_capacity * sizeof(uint32_t), alignof(uint32_t));
                table->free_capacity = new_capacity;
            }
            table->free_ids[table->free_count++] = id;
        }

        void _strings_trim(_tree_t *state)
        {
            _string_table_t *table = &state->strings;
            // the ids past the last one held go: the free list keeps only those below it
            uint32_t high = table->count;
            while (high > 0 && !table->entries[high - 1])
            {
                high--;
            }
            uint32_t kept = 0;
            for (uint32_t free_index = 0; free_index < table->free_count; free_index++)
            {
                if (table->free_ids[free_index] < high)
                {
                    table->free_ids[kept++] = table->free_ids[free_index];
                }
            }
            table->free_count = kept;
            table->count = high;
            _table_capacity(state, high);
            uint32_t *free_ids = kept > 0 ? allocate_array<uint32_t>(state->allocator, kept) : nullptr;
            if (kept > 0)
            {
                memcpy(free_ids, table->free_ids, (size_t)kept * sizeof(uint32_t));
            }
            free(state->allocator, table->free_ids, (size_t)table->free_capacity * sizeof(uint32_t));
            table->free_ids = free_ids;
            table->free_capacity = kept;
            uint32_t buckets = 0;
            while (buckets > 0 ? table->live * 4 >= buckets * 3 : table->live > 0) // the smallest power of two under 75 % load
            {
                buckets = buckets == 0 ? 64 : buckets * 2;
            }
            _rehash(state, buckets);
        }

        void _strings_clear(_tree_t *state)
        {
            _string_table_t *table = &state->strings;
            for (uint32_t id = 0; id < table->count; id++)
            {
                if (table->entries[id] && table->carriers[id] > 0)
                {
                    table->carriers[id] = 1;
                    _name_release(state, id); // the last carrier gone at once: given back unless intern'ed
                }
            }
        }

        uint64_t _strings_bytes(const _tree_t *state, bool reserved)
        {
            const _string_table_t *table = &state->strings;
            size_t per_id = sizeof(char *) + 2 * sizeof(uint32_t) + 1; // entry, hash, carriers, pinned
            uint64_t bytes = 0;
            for (uint32_t id = 0; id < table->count; id++)
            {
                bytes += table->entries[id] ? strlen(table->entries[id]) + 1 : 0;
            }
            if (reserved)
            {
                return bytes + (uint64_t)table->capacity * per_id + (uint64_t)table->free_capacity * sizeof(uint32_t) + (uint64_t)table->bucket_capacity * sizeof(uint32_t);
            }
            return bytes + (uint64_t)table->live * per_id;
        }

        void _strings_free(_tree_t *state)
        {
            _string_table_t *table = &state->strings;
            for (uint32_t id = 0; id < table->count; id++)
            {
                if (table->entries[id])
                {
                    free(state->allocator, table->entries[id], strlen(table->entries[id]) + 1);
                }
            }
            free(state->allocator, table->entries, (size_t)table->capacity * sizeof(char *));
            free(state->allocator, table->hashes, (size_t)table->capacity * sizeof(uint32_t));
            free(state->allocator, table->carriers, (size_t)table->capacity * sizeof(uint32_t));
            free(state->allocator, table->pinned, table->capacity);
            free(state->allocator, table->free_ids, (size_t)table->free_capacity * sizeof(uint32_t));
            free(state->allocator, table->buckets, (size_t)table->bucket_capacity * sizeof(uint32_t));
            *table = {};
        }

        // ---- scopes and unique names ------------------------------------------------------------

        static uint64_t _unique_key(uint32_t scope_index, uint32_t name_id)
        {
            return ((uint64_t)scope_index << 32) | (uint64_t)name_id;
        }

        uint32_t _scope_index(_tree_t *state, uint32_t index)
        {
            uint32_t walk = index;
            for (;;)
            {
                if (state->slots[walk].flags & SLOT_SCOPE)
                {
                    return walk;
                }
                uint32_t parent_index = state->slots[walk].parent;
                if (!_index_alive(state, parent_index))
                {
                    return walk;
                }
                walk = parent_index;
            }
        }

        // Claim the name for this node in its scope. False when a DIFFERENT live node holds it.
        static bool _unique_register(_tree_t *state, uint32_t index)
        {
            uint32_t name_id = state->slots[index].name;
            if (name_id == NO_INDEX)
            {
                return false;
            }
            uint64_t key = _unique_key(_scope_index(state, index), name_id);
            node_t *existing = map_get(&state->unique_names, key);
            // generation-exact: a stale entry whose slot was recycled is overwritten, not honoured
            if (existing && handle_index(existing->handle) != index && _index_alive(state, handle_index(existing->handle)) && state->slots[handle_index(existing->handle)].generation == handle_generation(existing->handle))
            {
                return false;
            }
            map_set(&state->unique_names, key, _handle_at(state, index));
            return true;
        }

        void _unique_unregister(_tree_t *state, uint32_t index, uint32_t name_id)
        {
            if (name_id == NO_INDEX)
            {
                return;
            }
            uint64_t key = _unique_key(_scope_index(state, index), name_id);
            node_t *existing = map_get(&state->unique_names, key);
            if (existing && handle_index(existing->handle) == index) // only this node's claim, never a winner's
            {
                map_remove(&state->unique_names, key);
            }
        }

        static void _unique_demote(_tree_t *state, uint32_t index, const char *reason)
        {
            const char *text = state->slots[index].name == NO_INDEX ? "<unnamed>" : state->strings.entries[state->slots[index].name];
            state->slots[index].flags &= (uint8_t)~SLOT_UNIQUE;
            state->unique_count--;
            set_error("nodes: '%s' is no longer unique: %s", text, reason);
        }

        void _unique_rescope(_tree_t *state, uint32_t index, uint32_t old_scope)
        {
            if (state->unique_count == 0 || !_index_alive(state, index))
            {
                return;
            }
            if (_scope_index(state, index) == old_scope)
            {
                return;
            }
            _stack_t stack;
            _stack_init(&stack, state->allocator);
            _stack_push(&stack, index);
            while (stack.count > 0)
            {
                uint32_t current = stack.items[--stack.count];
                if (current != index && (state->slots[current].flags & SLOT_SCOPE))
                {
                    continue; // its own scope, and its subtree's - untouched by the move
                }
                if (state->slots[current].flags & SLOT_UNIQUE)
                {
                    uint64_t old_key = _unique_key(old_scope, state->slots[current].name);
                    node_t *existing = map_get(&state->unique_names, old_key);
                    if (existing && handle_index(existing->handle) == current)
                    {
                        map_remove(&state->unique_names, old_key);
                    }
                    if (!_unique_register(state, current))
                    {
                        _unique_demote(state, current, "the name is already unique in the scope it moved into");
                    }
                }
                for (uint32_t child = state->slots[current].first_child; child != NO_INDEX; child = state->slots[child].next_sibling)
                {
                    _stack_push(&stack, child);
                }
            }
            _stack_free(&stack);
        }

        void set_scope(tree_t *tree, node_t node, bool scope)
        {
            _slot_t *slot = _slot(tree, node);
            if (!slot)
            {
                return;
            }
            _tree_t *state = tree->_state;
            uint32_t index = handle_index(node.handle);
            bool currently = (slot->flags & SLOT_SCOPE) != 0;
            if (currently == scope)
            {
                return;
            }
            // the flag IS the scope, so toggling it re-scopes this node and what was scoped with it
            uint32_t old_scope = state->unique_count > 0 ? _scope_index(state, index) : NO_INDEX;
            if (scope)
            {
                slot->flags |= SLOT_SCOPE;
            }
            else
            {
                slot->flags &= (uint8_t)~SLOT_SCOPE;
            }
            slot->version++;
            state->labels_version++; // a name or a flag: what an outline shows
            _unique_rescope(state, index, old_scope);
        }

        bool is_scope(tree_t *tree, node_t node)
        {
            _slot_t *slot = _slot(tree, node);
            return slot && (slot->flags & SLOT_SCOPE) != 0;
        }

        node_t scope_of(tree_t *tree, node_t node)
        {
            if (!_slot(tree, node))
            {
                return {};
            }
            return _handle_at(tree->_state, _scope_index(tree->_state, handle_index(node.handle)));
        }

        bool set_unique(tree_t *tree, node_t node, bool is_unique_wanted)
        {
            _slot_t *slot = _slot(tree, node);
            if (!slot)
            {
                return false;
            }
            _tree_t *state = tree->_state;
            uint32_t index = handle_index(node.handle);
            bool currently = (slot->flags & SLOT_UNIQUE) != 0;
            if (currently == is_unique_wanted)
            {
                return is_unique_wanted;
            }
            if (!is_unique_wanted)
            {
                _unique_unregister(state, index, slot->name);
                slot->flags &= (uint8_t)~SLOT_UNIQUE;
                state->unique_count--;
                slot->version++;
                state->labels_version++; // a name or a flag: what an outline shows
                return true;
            }
            if (slot->name == NO_INDEX)
            {
                set_error("nodes: set_unique: an unnamed node cannot be unique");
                return false;
            }
            if (!_unique_register(state, index))
            {
                set_error("nodes: set_unique: '%s' is already unique in this scope - the first registrant keeps it", state->strings.entries[slot->name]);
                return false;
            }
            slot->flags |= SLOT_UNIQUE;
            state->unique_count++;
            slot->version++;
            state->labels_version++; // a name or a flag: what an outline shows
            return true;
        }

        bool is_unique(tree_t *tree, node_t node)
        {
            _slot_t *slot = _slot(tree, node);
            return slot && (slot->flags & SLOT_UNIQUE) != 0;
        }

        node_t unique(tree_t *tree, node_t scope_node, const char *text)
        {
            if (!_slot(tree, scope_node) || !text)
            {
                return {};
            }
            _tree_t *state = tree->_state;
            uint32_t name_id = _lookup(state, text);
            if (name_id == NO_INDEX)
            {
                return {}; // never interned: no node can carry it
            }
            node_t *found = map_get(&state->unique_names, _unique_key(_scope_index(state, handle_index(scope_node.handle)), name_id));
            if (!found || !_slot(tree, *found))
            {
                return {};
            }
            return *found;
        }

        // ---- names --------------------------------------------------------------------------

        void set_name(tree_t *tree, node_t node, const char *text)
        {
            _slot_t *slot = _slot(tree, node);
            if (!slot)
            {
                return;
            }
            _tree_t *state = tree->_state;
            uint32_t index = handle_index(node.handle);
            // a unique node's entry is keyed on the name being replaced: dropped before, re-made after;
            // renaming INTO a taken name demotes this node, the rename itself always succeeds
            bool was_unique = (slot->flags & SLOT_UNIQUE) != 0;
            if (was_unique)
            {
                _unique_unregister(state, index, slot->name);
            }
            uint32_t old_name = slot->name;
            slot->name = text ? _intern(state, text) : NO_INDEX;
            _name_hold(state, slot->name); // held before the old one goes, so a rename to itself keeps it
            _name_release(state, old_name);
            slot->version++;
            state->labels_version++; // a name or a flag: what an outline shows
            if (was_unique && !_unique_register(state, index))
            {
                _unique_demote(state, index, slot->name == NO_INDEX ? "a node cleared of its name cannot stay unique" : "the new name is already unique in this scope");
            }
        }

        const char *name(tree_t *tree, node_t node)
        {
            _slot_t *slot = _slot(tree, node);
            if (!slot || slot->name == NO_INDEX)
            {
                return nullptr;
            }
            return tree->_state->strings.entries[slot->name];
        }

        const char *interned(tree_t *tree, const char *text)
        {
            _tree_t *state = _state(tree);
            if (!state || !text)
            {
                return nullptr;
            }
            uint32_t id = _lookup(state, text);
            return id == NO_INDEX ? nullptr : state->strings.entries[id];
        }

        const char *intern(tree_t *tree, const char *text)
        {
            _tree_t *state = _state(tree);
            if (!state || !text)
            {
                return nullptr;
            }
            uint32_t id = _intern(state, text);
            state->strings.pinned[id] = 1;
            return state->strings.entries[id];
        }

        node_t find(tree_t *tree, const char *text)
        {
            _tree_t *state = _state(tree);
            if (!state || !text)
            {
                return {};
            }
            uint32_t id = _lookup(state, text);
            if (id == NO_INDEX || state->strings.carriers[id] == 0)
            {
                return {}; // no node carries it: nothing to look through the slots for
            }
            for (uint32_t index = 0; index < state->slot_count; index++)
            {
                if ((state->slots[index].flags & SLOT_ALIVE) && state->slots[index].name == id)
                {
                    return _handle_at(state, index);
                }
            }
            return {};
        }

        node_t find_child(tree_t *tree, node_t parent_node, const char *text)
        {
            _slot_t *parent_slot = _slot(tree, parent_node);
            if (!parent_slot || !text)
            {
                return {};
            }
            _tree_t *state = tree->_state;
            uint32_t id = _lookup(state, text);
            if (id == NO_INDEX)
            {
                return {};
            }
            // pre-order over the descendants, the parent excluded, so the match is the first in
            // document order: children pushed last to first, so the stack pops them in order
            _stack_t stack;
            _stack_init(&stack, state->allocator);
            node_t found = {};
            for (uint32_t child = parent_slot->last_child; child != NO_INDEX; child = state->slots[child].previous_sibling)
            {
                _stack_push(&stack, child);
            }
            while (stack.count > 0)
            {
                uint32_t index = stack.items[--stack.count];
                if (state->slots[index].name == id)
                {
                    found = _handle_at(state, index);
                    break;
                }
                for (uint32_t child = state->slots[index].last_child; child != NO_INDEX; child = state->slots[child].previous_sibling)
                {
                    _stack_push(&stack, child);
                }
            }
            _stack_free(&stack);
            return found;
        }

        node_t child_named(tree_t *tree, node_t parent_node, const char *text)
        {
            // the query resolves to its interned pointer once, and the walk is a pointer compare
            const char *pointer = interned(tree, text);
            if (!pointer)
            {
                return {};
            }
            for (node_t child = first_child(tree, parent_node); valid(tree, child); child = next_sibling(tree, child))
            {
                if (name(tree, child) == pointer)
                {
                    return child;
                }
            }
            return {};
        }

        node_t child_at(tree_t *tree, node_t parent_node, int64_t index)
        {
            if (index < 0)
            {
                return {};
            }
            int64_t walked = 0;
            for (node_t child = first_child(tree, parent_node); valid(tree, child); child = next_sibling(tree, child))
            {
                if (walked == index)
                {
                    return child;
                }
                walked++;
            }
            return {};
        }

        // ---- paths --------------------------------------------------------------------------
        // The grammar has exactly two implementations and they sit next to each other, so a change
        // to one is made while looking at the other; the round trip (derive, then resolve, lands on
        // the same node) is the contract.

        node_t resolve_path(tree_t *tree, node_t anchor, const char *path, bool *out_bad_grammar)
        {
            char segment[256]; // one name at a time needs terminating for the lookup; longer is a miss like any other
            if (out_bad_grammar)
            {
                *out_bad_grammar = false;
            }
            if (!path || path[0] == '\0' || !_slot(tree, anchor))
            {
                return {};
            }
            // the scope this path lives in: the anchor of a leading `/` and the ceiling `..` may not
            // step over - what is above a loaded scene is an accident of where it was loaded
            node_t boundary = scope_of(tree, anchor);
            node_t current = anchor;
            const char *segments = path;
            if (path[0] == '/')
            {
                current = boundary;
                segments = path + 1;
            }
            const char *cursor = segments;
            while (*cursor)
            {
                const char *start = cursor;
                bool first_segment = cursor == segments;
                while (*cursor && *cursor != '/')
                {
                    cursor++;
                }
                size_t length = (size_t)(cursor - start);
                if (*cursor == '/')
                {
                    cursor++;
                    if (*cursor == '\0')
                    {
                        return {}; // "Rig/" names nothing past the separator
                    }
                }
                if (length == 0 || length >= sizeof(segment))
                {
                    return {}; // "a//b", or an absurd name
                }
                if (start[0] == '%')
                {
                    // a unique name is an entry point, not a step: legal as segment 0 only, since
                    // mid-path it would silently mean "ignore everything walked so far"
                    if (!first_segment)
                    {
                        if (out_bad_grammar)
                        {
                            *out_bad_grammar = true;
                        }
                        return {};
                    }
                    if (length == 1)
                    {
                        return {};
                    }
                    memcpy(segment, start + 1, length - 1);
                    segment[length - 1] = '\0';
                    current = unique(tree, current, segment);
                }
                else if (length == 2 && start[0] == '.' && start[1] == '.')
                {
                    if (equals(current, boundary))
                    {
                        return {}; // stepping out of the scope
                    }
                    current = parent(tree, current);
                }
                else if (start[0] == '#')
                {
                    if (length == 1)
                    {
                        return {};
                    }
                    int64_t index = 0;
                    for (size_t digit = 1; digit < length; digit++)
                    {
                        if (start[digit] < '0' || start[digit] > '9')
                        {
                            return {};
                        }
                        index = index * 10 + (start[digit] - '0');
                        if (index > 0x7fffffff)
                        {
                            return {};
                        }
                    }
                    current = child_at(tree, current, index);
                }
                else
                {
                    memcpy(segment, start, length);
                    segment[length] = '\0';
                    current = child_named(tree, current, segment);
                }
                if (!valid(tree, current))
                {
                    return {};
                }
            }
            return current;
        }

        // A name that would be read back as grammar (`#2`, `%Player`, `..`, a `/`) cannot be emitted
        // verbatim; the sibling index names the same node unambiguously.
        static bool _ambiguous(const char *text)
        {
            if (!text || text[0] == '\0')
            {
                return true;
            }
            if (text[0] == '#' || text[0] == '%' || text[0] == '/')
            {
                return true;
            }
            if (text[0] == '.' && text[1] == '.' && text[2] == '\0')
            {
                return true;
            }
            return strchr(text, '/') != nullptr;
        }

        static uint32_t _sibling_index(tree_t *tree, node_t node)
        {
            uint32_t index = 0;
            for (node_t child = first_child(tree, parent(tree, node)); valid(tree, child); child = next_sibling(tree, child))
            {
                if (equals(child, node))
                {
                    return index;
                }
                index++;
            }
            // a root: counted along the root list
            index = 0;
            for (node_t root = first_root(tree); valid(tree, root); root = next_sibling(tree, root))
            {
                if (equals(root, node))
                {
                    return index;
                }
                index++;
            }
            return index;
        }

        // steps from `ancestor` down to `node`, -1 when it is not on the chain; self is 0
        static int32_t _depth_below(tree_t *tree, node_t ancestor, node_t node)
        {
            int32_t depth = 0;
            for (node_t walk = node; valid(tree, walk); walk = parent(tree, walk))
            {
                if (equals(walk, ancestor))
                {
                    return depth;
                }
                depth++;
            }
            return -1;
        }

        static node_t _ancestor_at(tree_t *tree, node_t node, int32_t levels)
        {
            while (levels > 0 && valid(tree, node))
            {
                node = parent(tree, node);
                levels--;
            }
            return node;
        }

        static node_t _common_ancestor(tree_t *tree, node_t left, node_t right)
        {
            for (node_t walk = left; valid(tree, walk); walk = parent(tree, walk))
            {
                if (_depth_below(tree, walk, right) >= 0)
                {
                    return walk;
                }
            }
            return {};
        }

        static bool _append_text(char *out, uint32_t out_size, uint32_t *length, const char *text)
        {
            size_t added = strlen(text);
            if ((size_t)*length + added + 1 > out_size)
            {
                return false;
            }
            memcpy(out + *length, text, added + 1);
            *length += (uint32_t)added;
            return true;
        }

        bool append_descent(tree_t *tree, node_t ancestor, node_t to, char *out, uint32_t out_size, uint32_t *length, bool *out_unnamed)
        {
            int32_t depth = _depth_below(tree, ancestor, to);
            if (depth < 0)
            {
                return false;
            }
            // top-down without a stack: each level found by climbing from `to`, O(depth^2) hops on a
            // path a person authored - tens of steps, once per drag or rename
            for (int32_t level = depth - 1; level >= 0; level--)
            {
                node_t step = _ancestor_at(tree, to, level);
                const char *text = name(tree, step);
                char index_form[16];
                if (*length > 0 && out[*length - 1] != '/' && !_append_text(out, out_size, length, "/"))
                {
                    return false;
                }
                if (_ambiguous(text) || !equals(child_named(tree, parent(tree, step), text), step))
                {
                    // grammar-shaped, unnamed, or shadowed by an earlier sibling of the same name:
                    // the index is the one spelling that names this node
                    snprintf(index_form, sizeof(index_form), "#%u", _sibling_index(tree, step));
                    text = index_form;
                    if (out_unnamed)
                    {
                        *out_unnamed = true;
                    }
                }
                if (!_append_text(out, out_size, length, text))
                {
                    return false;
                }
            }
            return true;
        }

        bool derive_path(tree_t *tree, node_t from, node_t to, char *out, uint32_t out_size, bool *out_unnamed)
        {
            uint32_t length = 0;
            if (out_unnamed)
            {
                *out_unnamed = false;
            }
            if (!out || out_size == 0)
            {
                return false;
            }
            out[0] = '\0';
            if (!valid(tree, from) || !valid(tree, to))
            {
                return false;
            }
            node_t boundary = scope_of(tree, from);
            // a path never leaves the scope it starts in: descending into a nested scope is fine,
            // stepping above one is not
            if (_depth_below(tree, boundary, to) < 0)
            {
                return false;
            }
            // tier 1: descendant-relative, which survives the whole subtree being moved or instanced
            if (_depth_below(tree, from, to) > 0)
            {
                length = 0;
                out[0] = '\0';
                if (out_unnamed)
                {
                    *out_unnamed = false;
                }
                if (append_descent(tree, from, to, out, out_size, &length, out_unnamed))
                {
                    return true;
                }
            }
            // tier 2: a unique anchor - the nearest flagged ancestor, so the tail is the shortest it
            // can be and a rename between the two rewrites only that tail
            for (node_t anchor = to; valid(tree, anchor); anchor = parent(tree, anchor))
            {
                const char *text = name(tree, anchor);
                if (is_unique(tree, anchor) && !_ambiguous(text) && equals(unique(tree, from, text), anchor))
                {
                    length = 0;
                    out[0] = '\0';
                    if (out_unnamed)
                    {
                        *out_unnamed = false;
                    }
                    if (_append_text(out, out_size, &length, "%") && _append_text(out, out_size, &length, text) && append_descent(tree, anchor, to, out, out_size, &length, out_unnamed))
                    {
                        return true;
                    }
                    break; // a farther anchor is strictly longer
                }
                if (equals(anchor, boundary))
                {
                    break;
                }
            }
            // tier 3: anchored on the scope, only when there is one flagged - the fall back to "the
            // topmost ancestor" is for reading a path, never something an author meant to write
            if (is_scope(tree, boundary))
            {
                length = 0;
                out[0] = '\0';
                if (out_unnamed)
                {
                    *out_unnamed = false;
                }
                if (_append_text(out, out_size, &length, "/") && append_descent(tree, boundary, to, out, out_size, &length, out_unnamed))
                {
                    return true;
                }
            }
            // tier 4: the `..` chain, last by design - it encodes distance, so a reparent rots it
            node_t common = _common_ancestor(tree, from, to);
            int32_t climb = valid(tree, common) ? _depth_below(tree, common, from) : -1;
            if (climb == 0)
            {
                // `from` is the common ancestor and tier 1 declined, so `to` is `from` itself
                common = parent(tree, common);
                climb = 1;
            }
            if (climb < 0 || !valid(tree, common) || _depth_below(tree, boundary, common) < 0)
            {
                out[0] = '\0';
                return false;
            }
            length = 0;
            out[0] = '\0';
            if (out_unnamed)
            {
                *out_unnamed = false;
            }
            for (int32_t step = 0; step < climb; step++)
            {
                if (length > 0 && !_append_text(out, out_size, &length, "/"))
                {
                    out[0] = '\0';
                    return false;
                }
                if (!_append_text(out, out_size, &length, ".."))
                {
                    out[0] = '\0';
                    return false;
                }
            }
            if (!append_descent(tree, common, to, out, out_size, &length, out_unnamed))
            {
                out[0] = '\0';
                return false;
            }
            return true;
        }
    } // namespace nodes
} // namespace pyco
