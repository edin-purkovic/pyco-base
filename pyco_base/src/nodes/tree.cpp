// pyco_base/src/nodes/tree.cpp - the tree as a value: slots and handles, types and their columns,
// create and destroy, data access, views, flags and deferred destruction.

#include "internal.h"

namespace pyco
{
    namespace nodes
    {
        // ---- helpers ------------------------------------------------------------------------

        static uint32_t _next_generation(uint32_t generation); // a slot's generation after a death (the nodes section)
        static void _release_all(tree_t *tree);                // every live node's release hook (clear's and tree_free's)

        void *_grow(allocator_t *allocator, void *pointer, size_t old_size, size_t new_size, size_t alignment)
        {
            void *grown = allocate(allocator, new_size, alignment);
            if (pointer && old_size > 0)
            {
                memcpy(grown, pointer, old_size < new_size ? old_size : new_size);
            }
            free(allocator, pointer, old_size);
            return grown;
        }

        static uint32_t _power_of_two(uint32_t value)
        {
            uint32_t result = value == 0 ? 1 : value;
            result--;
            result |= result >> 1;
            result |= result >> 2;
            result |= result >> 4;
            result |= result >> 8;
            result |= result >> 16;
            return result + 1;
        }

        void _copy_clamped(char *destination, uint32_t capacity, const char *value)
        {
            uint32_t length = value ? (uint32_t)strlen(value) : 0;
            if (length > capacity - 1)
            {
                length = capacity - 1;
            }
            if (length > 0)
            {
                memcpy(destination, value, length);
            }
            destination[length] = '\0';
        }

        column_t _stage_column(_column_staging_t *columns, uint32_t *count, uint8_t *defaults, uint32_t *defaults_used, uint32_t ticket, const char *name, uint32_t size, uint32_t alignment, value_kind_t kind, const void *default_value)
        {
            if (*count >= MAXIMUM_COLUMNS)
            {
                set_error("nodes: add_column: MAXIMUM_COLUMNS (%u) exceeded by '%s'", MAXIMUM_COLUMNS, name ? name : "");
                return {};
            }
            _column_staging_t *column = &columns[*count];
            _copy_clamped(column->name, COLUMN_NAME_LENGTH, name);
            column->size = size;
            column->alignment = _power_of_two(alignment);
            column->kind = kind;
            column->default_offset = NO_INDEX;
            if (default_value && size > 0)
            {
                if (*defaults_used + size > DEFAULTS_CAPACITY)
                {
                    set_error("nodes: add_column: DEFAULTS_CAPACITY (%u) exceeded by '%s'", DEFAULTS_CAPACITY, column->name);
                    return {};
                }
                memcpy(defaults + *defaults_used, default_value, size);
                column->default_offset = *defaults_used;
                *defaults_used += size;
            }
            (*count)++;
            return {*count, ticket};
        }

        // ---- a builder's members and descriptions ----------------------------------------

        // one of the builder's own columns, else set_error naming the call
        static bool _builder_column(uint32_t column_count, uint32_t ticket, column_t column, const char *call)
        {
            if (column._owner != ticket || column.index == 0 || column.index > column_count)
            {
                set_error("nodes: %s: column %u is not one of this builder's", call, column.index);
                return false;
            }
            return true;
        }

        void _stage_member(_member_staging_t *members, uint32_t *member_count, const _column_staging_t *columns, uint32_t column_count, uint32_t ticket, column_t column, const char *name, uint32_t offset, uint32_t size, value_kind_t kind, const column_description_t &description)
        {
            if (!_builder_column(column_count, ticket, column, "add_member"))
            {
                return;
            }
            const _column_staging_t *staged = &columns[column.index - 1];
            if (!name || size == 0 || (uint64_t)offset + size > staged->size)
            {
                set_error("nodes: add_member: '%s' (%u bytes at %u) does not lie inside column '%s' of %u bytes", name ? name : "", size, offset, staged->name, staged->size);
                return;
            }
            if (*member_count >= MAXIMUM_MEMBERS)
            {
                set_error("nodes: add_member: MAXIMUM_MEMBERS (%u) exceeded by '%s'", MAXIMUM_MEMBERS, name);
                return;
            }
            members[(*member_count)++] = {name, column.index, offset, size, kind, description};
        }

        void _stage_description(column_description_t *descriptions, uint32_t *described, uint32_t column_count, uint32_t ticket, column_t column, const column_description_t &description)
        {
            if (!_builder_column(column_count, ticket, column, "set_column_description"))
            {
                return;
            }
            descriptions[column.index - 1] = description;
            *described |= 1u << (column.index - 1);
        }

        static size_t _rounded(size_t size) { return (size + 7) & ~(size_t)7; }

        // what a description's strings take in the block: its line, its value names' pointers and their text
        static void _description_room(const column_description_t &description, size_t *name_pointers, size_t *string_bytes)
        {
            *string_bytes += description.description ? strlen(description.description) + 1 : 0;
            *name_pointers += description.value_names ? description.value_count : 0;
            for (uint32_t value = 0; description.value_names && value < description.value_count; value++)
            {
                *string_bytes += (description.value_names[value] ? strlen(description.value_names[value]) : 0) + 1;
            }
        }

        // a description kept: the caller's numbers, its strings copied into the block - the caller's may go once the
        // builder has ended
        static void _description_copy(const column_description_t &said, column_description_t *kept, const char ***pointers, char **strings)
        {
            *kept = said;
            if (said.description)
            {
                size_t length = strlen(said.description) + 1;
                memcpy(*strings, said.description, length);
                kept->description = *strings;
                *strings += length;
            }
            kept->value_names = nullptr;
            kept->value_count = said.value_names ? said.value_count : 0;
            if (kept->value_count > 0)
            {
                kept->value_names = *pointers;
                for (uint32_t value = 0; value < kept->value_count; value++)
                {
                    const char *name = said.value_names[value] ? said.value_names[value] : "";
                    size_t length = strlen(name) + 1;
                    memcpy(*strings, name, length);
                    *(*pointers)++ = *strings;
                    *strings += length;
                }
            }
        }

        // one block: the header, the members grouped by column, the value names' pointers, then the strings - the
        // columns' descriptions and the members'
        _reflection_t *_reflection_build(allocator_t *allocator, const _member_staging_t *members, uint32_t member_count, const column_description_t *descriptions, uint32_t described, uint32_t column_count)
        {
            if (member_count == 0 && described == 0)
            {
                return nullptr;
            }
            size_t name_pointers = 0;
            size_t string_bytes = 0;
            for (uint32_t column_index = 0; column_index < column_count; column_index++)
            {
                if (described & (1u << column_index))
                {
                    _description_room(descriptions[column_index], &name_pointers, &string_bytes);
                }
            }
            for (uint32_t staged = 0; staged < member_count; staged++)
            {
                _description_room(members[staged].description, &name_pointers, &string_bytes);
            }
            size_t members_at = _rounded(sizeof(_reflection_t));
            size_t pointers_at = _rounded(members_at + (size_t)member_count * sizeof(_member_t));
            size_t strings_at = pointers_at + name_pointers * sizeof(const char *);
            size_t bytes = strings_at + string_bytes;
            uint8_t *block = (uint8_t *)allocate_zeroed(allocator, bytes);
            _reflection_t *reflection = (_reflection_t *)block;
            reflection->bytes = bytes;
            reflection->members = (_member_t *)(block + members_at);
            const char **pointers = (const char **)(block + pointers_at);
            char *strings = (char *)(block + strings_at);
            // the members grouped by column, each column's in the order they were added, each with what it said
            uint32_t placed = 0;
            for (uint32_t column_index = 0; column_index < column_count; column_index++)
            {
                reflection->member_first[column_index] = (uint8_t)placed;
                for (uint32_t staged = 0; staged < member_count; staged++)
                {
                    if (members[staged].column_index == column_index + 1)
                    {
                        _member_t *member = &reflection->members[placed++];
                        _copy_clamped(member->name, COLUMN_NAME_LENGTH, members[staged].name);
                        member->offset = members[staged].offset;
                        member->size = members[staged].size;
                        member->kind = members[staged].kind;
                        _description_copy(members[staged].description, &member->description, &pointers, &strings);
                    }
                }
                reflection->member_counts[column_index] = (uint8_t)(placed - reflection->member_first[column_index]);
            }
            // the columns' descriptions
            for (uint32_t column_index = 0; column_index < column_count; column_index++)
            {
                if (described & (1u << column_index))
                {
                    _description_copy(descriptions[column_index], &reflection->descriptions[column_index], &pointers, &strings);
                }
            }
            return reflection;
        }

        void _reflection_free(allocator_t *allocator, _reflection_t *reflection)
        {
            if (reflection)
            {
                free(allocator, reflection, reflection->bytes);
            }
        }

        void add_member(type_builder_t *builder, column_t column, const char *name, uint32_t offset, uint32_t size, value_kind_t kind, const column_description_t &description)
        {
            _stage_member(builder->_members, &builder->_member_count, builder->_columns, builder->_column_count, builder->_ticket, column, name, offset, size, kind, description);
        }

        void set_column_description(type_builder_t *builder, column_t column, const column_description_t &description)
        {
            _stage_description(builder->_descriptions, &builder->_described, builder->_column_count, builder->_ticket, column, description);
        }

        void _columns_from_staging(allocator_t *allocator, _column_t *columns, _column_facts_t *facts, const _column_staging_t *staging, uint32_t count, const uint8_t *defaults)
        {
            for (uint32_t column_index = 0; column_index < count; column_index++)
            {
                _column_t *column = &columns[column_index];
                memcpy(facts[column_index].name, staging[column_index].name, COLUMN_NAME_LENGTH);
                facts[column_index].alignment = staging[column_index].alignment;
                facts[column_index].kind = staging[column_index].kind;
                column->size = staging[column_index].size;
                column->data = nullptr;
                column->default_value = nullptr;
                if (staging[column_index].default_offset != NO_INDEX)
                {
                    column->default_value = (uint8_t *)allocate(allocator, column->size, DEFAULT_ALIGNMENT);
                    memcpy(column->default_value, defaults + staging[column_index].default_offset, column->size);
                }
            }
        }

        void _columns_ensure(allocator_t *allocator, _column_t *columns, const _column_facts_t *facts, uint32_t column_count, uint32_t live, uint32_t old_capacity, uint32_t new_capacity)
        {
            for (uint32_t column_index = 0; column_index < column_count; column_index++)
            {
                _column_t *column = &columns[column_index];
                if (column->size == 0)
                {
                    continue;
                }
                size_t alignment = facts[column_index].alignment > DEFAULT_ALIGNMENT ? facts[column_index].alignment : DEFAULT_ALIGNMENT;
                uint8_t *grown = (uint8_t *)allocate(allocator, (size_t)new_capacity * column->size, alignment);
                if (column->data && live > 0)
                {
                    memcpy(grown, column->data, (size_t)live * column->size);
                }
                free(allocator, column->data, (size_t)old_capacity * column->size);
                column->data = grown;
            }
        }

        void _columns_free(allocator_t *allocator, _column_t *columns, uint32_t column_count, uint32_t capacity)
        {
            for (uint32_t column_index = 0; column_index < column_count; column_index++)
            {
                _column_t *column = &columns[column_index];
                free(allocator, column->data, (size_t)capacity * column->size);
                free(allocator, column->default_value, column->size);
                column->data = nullptr;
                column->default_value = nullptr;
            }
        }

        void _columns_release_data(allocator_t *allocator, _column_t *columns, uint32_t column_count, uint32_t capacity)
        {
            for (uint32_t column_index = 0; column_index < column_count; column_index++)
            {
                free(allocator, columns[column_index].data, (size_t)capacity * columns[column_index].size);
                columns[column_index].data = nullptr;
            }
        }

        void _columns_stamp(_column_t *columns, uint32_t column_count, uint32_t row)
        {
            for (uint32_t column_index = 0; column_index < column_count; column_index++)
            {
                _column_t *column = &columns[column_index];
                if (column->size == 0)
                {
                    continue;
                }
                if (column->default_value)
                {
                    memcpy(_row(column, row), column->default_value, column->size);
                }
                else
                {
                    memset(_row(column, row), 0, column->size);
                }
            }
        }

        void _columns_copy_row(_column_t *columns, uint32_t column_count, uint32_t to, const _column_t *source, uint32_t from)
        {
            for (uint32_t column_index = 0; column_index < column_count; column_index++)
            {
                _column_t *column = &columns[column_index];
                if (column->size == 0)
                {
                    continue;
                }
                memcpy(_row(column, to), source[column_index].data + (size_t)from * source[column_index].size, column->size);
            }
        }

        _slot_t *_slot(tree_t *tree, node_t node)
        {
            _tree_t *state = _state(tree);
            if (!state || !handle_is_valid(node.handle) || handle_type(node.handle) != handle_type_t::node)
            {
                return nullptr;
            }
            uint32_t index = handle_index(node.handle);
            if (index >= state->slot_count)
            {
                return nullptr;
            }
            _slot_t *slot = &state->slots[index];
            if (!(slot->flags & SLOT_ALIVE) || slot->generation != handle_generation(node.handle))
            {
                return nullptr;
            }
            return slot;
        }

        // ---- registrations' tickets ---------------------------------------------------------

        uint32_t _take_ticket(_tree_t *state)
        {
            if (!state)
            {
                return 0;
            }
            if (state->tickets.length == 0)
            {
                list_push(&state->tickets, 0u); // [0]: the ticket nothing has
            }
            uint32_t ticket = state->tickets.length;
            list_push(&state->tickets, 0u); // a builder never ended registers nothing under it
            return ticket;
        }

        // what a ticket registered, in words for an error
        static void _describe_ticket(_tree_t *state, uint32_t ticket, char *out, uint32_t out_size)
        {
            uint32_t target = ticket != 0 && ticket < state->tickets.length ? state->tickets.data[ticket] : 0;
            if (target == 0)
            {
                snprintf(out, out_size, "no registration of this tree");
            }
            else if (target & TICKET_ASPECT)
            {
                snprintf(out, out_size, "aspect '%s'", state->aspects[target & ~TICKET_ASPECT].name);
            }
            else
            {
                snprintf(out, out_size, "type '%s'", state->types[target].name);
            }
        }

        void _column_refused(_tree_t *state, column_t column, const char *call, uint32_t asked_ticket)
        {
            char owner[MAXIMUM_NAME_LENGTH + 32];
            char asked[MAXIMUM_NAME_LENGTH + 32];
            _describe_ticket(state, column._owner, owner, sizeof(owner));
            if (asked_ticket == 0) // asked by the column alone: it names nothing here
            {
                set_error("nodes: %s: column %u of %s is no column of this tree", call, column.index, owner);
                return;
            }
            _describe_ticket(state, asked_ticket, asked, sizeof(asked));
            set_error("nodes: %s: column %u of %s asked of %s", call, column.index, owner, asked);
        }

        // ---- the process-wide serial --------------------------------------------------------

        // The module's one static: each tree_init takes the next as its seed, and so does a commands buffer
        // - a worker makes trees too, so it is atomic.
        static atomic_int32_t g_serial = {};

        // never 0: a tree's serial says "initialised" by being nonzero, past the counter's wrap as well
        uint32_t _next_serial()
        {
            uint32_t serial = 0;
            while (serial == 0)
            {
                serial = (uint32_t)atomic_add(&g_serial, 1) + 1u;
            }
            return serial;
        }

        // a slot's first generation: the tree's seed and the slot's index mixed (murmur3's finaliser over a sum whose
        // two parts are odd multiples, so two seeds differ at every index), all 28 bits, never 0
        uint32_t _first_generation(uint32_t seed, uint32_t index)
        {
            uint32_t value = seed * 0x9e3779b1u + index * 0x85ebca77u;
            value ^= value >> 16;
            value *= 0x85ebca6bu;
            value ^= value >> 13;
            value *= 0xc2b2ae35u;
            value ^= value >> 16;
            value &= HANDLE_GENERATION_MASK;
            return value == 0 ? 1 : value;
        }

        // ---- lifecycle ----------------------------------------------------------------------

        void tree_init(tree_t *tree, allocator_t *allocator)
        {
            PYCO_ASSERT(tree && allocator);
            *tree = {};
            tree->allocator = allocator;
            _tree_t *state = allocate_struct<_tree_t>(allocator);
            state->allocator = allocator;
            state->first_root = NO_INDEX;
            state->last_root = NO_INDEX;
            state->type_capacity = 8;
            state->types = allocate_array<_type_t>(allocator, state->type_capacity);
            state->type_count = 1; // [0] is none
            state->aspect_capacity = 8;
            state->aspects = allocate_array<_aspect_t>(allocator, state->aspect_capacity);
            state->aspect_count = 1;
            state->seed = _next_serial();
            state->owner = thread_id();
            state->tick = 1; // a client that never read holds 0, and every stamp is after it
            list_init(&state->tickets, allocator);
            map_init(&state->unique_names, allocator);
            map_init(&state->types_by_name, allocator);
            state->type_hash_mask = ~0ull;
            list_init(&state->pending, allocator);
            tree->_state = state;
        }

        void tree_free(tree_t *tree)
        {
            _tree_t *state = _state(tree);
            if (!state)
            {
                return;
            }
            allocator_t *allocator = state->allocator;
            _release_all(tree); // the release hooks, while every column still answers
            for (uint32_t type_index = 1; type_index < state->type_count; type_index++)
            {
                _type_t *pool = &state->types[type_index];
                _columns_free(allocator, pool->columns, pool->column_count, pool->capacity);
                free(allocator, pool->row_handle, (size_t)pool->capacity * sizeof(node_t));
                free(allocator, pool->row_slot, (size_t)pool->capacity * sizeof(uint32_t));
                for (uint32_t position = 0; position < pool->aspect_count; position++)
                {
                    free(allocator, pool->aspect_rows[position], (size_t)pool->capacity * sizeof(uint32_t));
                }
                free(allocator, pool->enabled, pool->capacity);
                _reflection_free(allocator, pool->reflection);
            }
            free(allocator, state->types, (size_t)state->type_capacity * sizeof(_type_t));
            _aspects_free(state);
            _transform_free(state);
            _strings_free(state);
            map_free(&state->unique_names);
            map_free(&state->types_by_name);
            list_free(&state->tickets);
            list_free(&state->pending);
            free(allocator, state->slots, (size_t)state->slot_capacity * sizeof(_slot_t));
            free(allocator, state->free_indices, (size_t)state->free_capacity * sizeof(uint32_t));
            free(allocator, state, sizeof(_tree_t));
            *tree = {};
        }

        // the hooks for every live node, while every column still answers: tree_free's and clear's pass. A hook may create,
        // which moves the slot array and may add slots past the walk, which it then reaches too
        static void _release_all(tree_t *tree)
        {
            _tree_t *state = tree->_state;
            for (uint32_t index = 0; index < state->slot_count; index++)
            {
                _slot_t *slot = &state->slots[index];
                if (!(slot->flags & SLOT_ALIVE))
                {
                    continue;
                }
                _type_t *pool = &state->types[slot->type];
                if (pool->release)
                {
                    pool->release(tree, _handle_at(state, index), pool->release_user_data);
                }
            }
        }

        static void _ensure_free(_tree_t *state, uint32_t needed)
        {
            if (needed <= state->free_capacity)
            {
                return;
            }
            uint32_t new_capacity = state->free_capacity == 0 ? 256 : state->free_capacity * 2;
            while (new_capacity < needed)
            {
                new_capacity *= 2;
            }
            state->free_indices = (uint32_t *)_grow(state->allocator, state->free_indices, (size_t)state->free_capacity * sizeof(uint32_t), (size_t)new_capacity * sizeof(uint32_t), alignof(uint32_t));
            state->free_capacity = new_capacity;
        }

        static uint32_t _row_bytes(const _type_t *pool)
        {
            uint32_t bytes = (uint32_t)sizeof(node_t) + (uint32_t)sizeof(uint32_t) + pool->aspect_count * (uint32_t)sizeof(uint32_t) + 1; // handle, slot, joins, enabled
            for (uint32_t column_index = 0; column_index < pool->column_count; column_index++)
            {
                bytes += pool->columns[column_index].size;
            }
            return bytes;
        }

        void clear(tree_t *tree)
        {
            _tree_t *state = _state(tree);
            if (!state || !_structural(state, "clear"))
            {
                return;
            }
            _release_all(tree);
            // every live slot dead, its generation on, onto the free list highest first so the next creates take the
            // lowest slots again
            _ensure_free(state, state->free_count + (state->slot_count - state->free_count));
            for (uint32_t index = state->slot_count; index > 0;)
            {
                index--;
                _slot_t *slot = &state->slots[index];
                if (!(slot->flags & SLOT_ALIVE))
                {
                    continue;
                }
                slot->flags = 0;
                slot->generation = _next_generation(slot->generation);
                state->free_indices[state->free_count++] = index;
            }
            for (uint32_t type_index = 1; type_index < state->type_count; type_index++)
            {
                _type_t *pool = &state->types[type_index];
                pool->count = 0;
                pool->version++;
                pool->rows_version++;
            }
            _aspects_clear(state);
            _strings_clear(state);
            map_clear(&state->unique_names);
            state->unique_count = 0;
            list_clear(&state->pending);
            state->first_root = NO_INDEX;
            state->last_root = NO_INDEX;
            state->root_count = 0;
            state->structure_version++;
            _transforms_cleared(state);
        }

        void trim(tree_t *tree)
        {
            _tree_t *state = _state(tree);
            if (!state || !_structural(state, "trim"))
            {
                return;
            }
            allocator_t *allocator = state->allocator;
            for (uint32_t type_index = 1; type_index < state->type_count; type_index++)
            {
                _type_t *pool = &state->types[type_index];
                if (pool->capacity == pool->count)
                {
                    continue;
                }
                if (pool->count == 0) // nothing live: nothing kept
                {
                    _columns_release_data(allocator, pool->columns, pool->column_count, pool->capacity); // the defaults stay
                    free(allocator, pool->row_handle, (size_t)pool->capacity * sizeof(node_t));
                    free(allocator, pool->row_slot, (size_t)pool->capacity * sizeof(uint32_t));
                    for (uint32_t position = 0; position < pool->aspect_count; position++)
                    {
                        free(allocator, pool->aspect_rows[position], (size_t)pool->capacity * sizeof(uint32_t));
                        pool->aspect_rows[position] = nullptr;
                    }
                    free(allocator, pool->enabled, pool->capacity);
                    pool->row_handle = nullptr;
                    pool->row_slot = nullptr;
                    pool->enabled = nullptr;
                    pool->capacity = 0;
                    continue;
                }
                uint32_t capacity = pool->count;
                _columns_ensure(allocator, pool->columns, pool->facts, pool->column_count, pool->count, pool->capacity, capacity);
                pool->row_handle = (node_t *)_grow(allocator, pool->row_handle, (size_t)pool->capacity * sizeof(node_t), (size_t)capacity * sizeof(node_t), alignof(node_t));
                pool->row_slot = (uint32_t *)_grow(allocator, pool->row_slot, (size_t)pool->capacity * sizeof(uint32_t), (size_t)capacity * sizeof(uint32_t), alignof(uint32_t));
                for (uint32_t position = 0; position < pool->aspect_count; position++)
                {
                    pool->aspect_rows[position] = (uint32_t *)_grow(allocator, pool->aspect_rows[position], (size_t)pool->capacity * sizeof(uint32_t), (size_t)capacity * sizeof(uint32_t), alignof(uint32_t));
                }
                pool->enabled = (uint8_t *)_grow(allocator, pool->enabled, pool->capacity, capacity, 1);
                pool->capacity = capacity;
            }
            _aspects_trim(state);
            if (state->free_capacity != state->free_count)
            {
                uint32_t *kept = state->free_count > 0 ? allocate_array<uint32_t>(allocator, state->free_count) : nullptr;
                if (kept)
                {
                    memcpy(kept, state->free_indices, (size_t)state->free_count * sizeof(uint32_t));
                }
                free(allocator, state->free_indices, (size_t)state->free_capacity * sizeof(uint32_t));
                state->free_indices = kept;
                state->free_capacity = state->free_count;
            }
            _strings_trim(state);
        }

        statistics_t statistics(tree_t *tree)
        {
            _tree_t *state = _state(tree);
            if (!state)
            {
                return {};
            }
            statistics_t result = {};
            result.nodes = state->slot_count - state->free_count;
            result.slots = state->slot_count;
            result.free_slots = state->free_count;
            result.roots = state->root_count;
            result.types = state->type_count - 1;
            result.aspects = state->aspect_count - 1;
            result.names = state->strings.live;
            result.bytes_reserved = (uint64_t)state->slot_capacity * sizeof(_slot_t) + (uint64_t)state->free_capacity * sizeof(uint32_t);
            result.bytes_reserved += (uint64_t)state->type_capacity * sizeof(_type_t) + (uint64_t)state->aspect_capacity * sizeof(_aspect_t);
            result.bytes_in_use = (uint64_t)result.nodes * sizeof(_slot_t) + (uint64_t)state->free_count * sizeof(uint32_t);
            result.bytes_in_use += (uint64_t)state->type_count * sizeof(_type_t) + (uint64_t)state->aspect_count * sizeof(_aspect_t);
            for (uint32_t type_index = 1; type_index < state->type_count; type_index++)
            {
                _type_t *pool = &state->types[type_index];
                result.bytes_reserved += (uint64_t)pool->capacity * _row_bytes(pool);
                result.bytes_in_use += (uint64_t)pool->count * _row_bytes(pool);
            }
            for (uint32_t aspect_index = 1; aspect_index < state->aspect_count; aspect_index++)
            {
                _aspect_t *aspect = &state->aspects[aspect_index];
                result.bytes_reserved += _aspect_bytes(aspect, aspect->capacity);
                result.bytes_in_use += _aspect_bytes(aspect, aspect->count);
            }
            result.bytes_reserved += _strings_bytes(state, true);
            result.bytes_in_use += _strings_bytes(state, false);
            return result;
        }

        type_statistics_t type_statistics(tree_t *tree, type_t type)
        {
            _tree_t *state = _state(tree);
            _type_t *pool = state ? _type_at(state, type.index) : nullptr;
            if (!pool)
            {
                return {};
            }
            return {pool->count, pool->capacity, (uint64_t)pool->capacity * _row_bytes(pool)};
        }

        static void _ensure_slots(_tree_t *state, uint32_t needed)
        {
            if (needed <= state->slot_capacity)
            {
                return;
            }
            uint32_t new_capacity = state->slot_capacity == 0 ? 256 : state->slot_capacity * 2;
            while (new_capacity < needed)
            {
                new_capacity *= 2;
            }
            state->slots = (_slot_t *)_grow(state->allocator, state->slots, (size_t)state->slot_capacity * sizeof(_slot_t), (size_t)new_capacity * sizeof(_slot_t), alignof(_slot_t));
            state->slot_capacity = new_capacity;
        }

        static void _ensure_rows(_tree_t *state, _type_t *pool, uint32_t needed)
        {
            if (needed <= pool->capacity)
            {
                return;
            }
            uint32_t new_capacity = pool->capacity == 0 ? 256 : pool->capacity * 2;
            while (new_capacity < needed)
            {
                new_capacity *= 2;
            }
            _columns_ensure(state->allocator, pool->columns, pool->facts, pool->column_count, pool->count, pool->capacity, new_capacity);
            for (uint32_t position = 0; position < pool->aspect_count; position++)
            {
                pool->aspect_rows[position] = (uint32_t *)_grow(state->allocator, pool->aspect_rows[position], (size_t)pool->capacity * sizeof(uint32_t), (size_t)new_capacity * sizeof(uint32_t), alignof(uint32_t));
            }
            pool->enabled = (uint8_t *)_grow(state->allocator, pool->enabled, pool->capacity, new_capacity, 1);
            pool->row_handle = (node_t *)_grow(state->allocator, pool->row_handle, (size_t)pool->capacity * sizeof(node_t), (size_t)new_capacity * sizeof(node_t), alignof(node_t));
            pool->row_slot = (uint32_t *)_grow(state->allocator, pool->row_slot, (size_t)pool->capacity * sizeof(uint32_t), (size_t)new_capacity * sizeof(uint32_t), alignof(uint32_t));
            pool->capacity = new_capacity;
        }

        void reserve(tree_t *tree, uint32_t node_capacity)
        {
            _tree_t *state = _state(tree);
            if (state && node_capacity > 0 && _structural(state, "reserve"))
            {
                _ensure_slots(state, node_capacity);
            }
        }

        void reserve(tree_t *tree, type_t type, uint32_t count)
        {
            _tree_t *state = _state(tree);
            _type_t *pool = state ? _type_at(state, type.index) : nullptr;
            if (!pool)
            {
                set_error("nodes: reserve: no such type");
                return;
            }
            if (!_structural(state, "reserve"))
            {
                return;
            }
            if (count > 0)
            {
                _ensure_rows(state, pool, count);
            }
        }

        // ---- types --------------------------------------------------------------------------

        type_builder_t begin_type(tree_t *tree, const char *name)
        {
            type_builder_t builder = {};
            builder._tree = tree;
            _copy_clamped(builder._name, MAXIMUM_NAME_LENGTH, name);
            builder._ticket = _take_ticket(_state(tree));
            return builder;
        }

        column_t add_column(type_builder_t *builder, const char *name, uint32_t size, uint32_t alignment, value_kind_t kind, const void *default_value)
        {
            return _stage_column(builder->_columns, &builder->_column_count, builder->_defaults, &builder->_defaults_used, builder->_ticket, name, size, alignment, kind, default_value);
        }

        void add_aspect(type_builder_t *builder, aspect_t aspect)
        {
            _tree_t *state = _state(builder->_tree);
            if (!state || !_aspect_at(state, aspect.index))
            {
                set_error("nodes: add_aspect: no such aspect on type '%s'", builder->_name);
                return;
            }
            for (uint32_t position = 0; position < builder->_aspect_count; position++)
            {
                if (builder->_aspects[position] == aspect.index)
                {
                    return; // already carried
                }
            }
            if (builder->_aspect_count >= MAXIMUM_ASPECTS_PER_NODE)
            {
                set_error("nodes: add_aspect: MAXIMUM_ASPECTS_PER_NODE (%u) exceeded by type '%s'", MAXIMUM_ASPECTS_PER_NODE, builder->_name);
                return;
            }
            builder->_aspects[builder->_aspect_count++] = aspect.index;
        }

        void set_release(type_builder_t *builder, release_function_t release, void *user_data)
        {
            builder->_release = release;
            builder->_release_user_data = user_data;
        }

        void set_clone(type_builder_t *builder, clone_function_t clone, void *user_data)
        {
            builder->_clone = clone;
            builder->_clone_user_data = user_data;
        }

        void set_type_description(type_builder_t *builder, const type_description_t &description)
        {
            builder->_description = description;
        }

        // worked out once, at the registration: a clone asks it of every node it copies
        static bool _type_has_references(const _tree_t *state, const _type_t *pool)
        {
            for (uint32_t column_index = 0; column_index < pool->column_count; column_index++)
            {
                if (pool->facts[column_index].kind == value_kind_t::node_reference && pool->columns[column_index].size == sizeof(node_t))
                {
                    return true;
                }
            }
            for (uint32_t position = 0; position < pool->aspect_count; position++)
            {
                const _aspect_t *aspect = &state->aspects[pool->aspects[position]];
                for (uint32_t column_index = 0; column_index < aspect->column_count; column_index++)
                {
                    if (aspect->facts[column_index].kind == value_kind_t::node_reference && aspect->columns[column_index].size == sizeof(node_t))
                    {
                        return true;
                    }
                }
            }
            return false;
        }

        type_t end_type(type_builder_t *builder)
        {
            _tree_t *state = _state(builder->_tree);
            if (!state)
            {
                set_error("nodes: end_type: the tree is not initialised");
                return {};
            }
            if (!_structural(state, "end_type"))
            {
                return {};
            }
            if (find_type(builder->_tree, builder->_name).index != 0)
            {
                set_error("nodes: end_type: a type named '%s' is already registered", builder->_name);
                return {};
            }
            if (state->type_count > 0xffffu) // a slot holds its type in 16 bits: 65 535 types, {0} being none
            {
                set_error("nodes: end_type: '%s' would be the 65 536th type", builder->_name);
                return {};
            }
            if (builder->_ticket == 0 || builder->_ticket >= state->tickets.length || state->tickets.data[builder->_ticket] != 0)
            {
                set_error("nodes: end_type: '%s' was not begun on this tree, or was ended already", builder->_name);
                return {};
            }
            if (state->type_count >= state->type_capacity)
            {
                uint32_t new_capacity = state->type_capacity * 2;
                state->types = (_type_t *)_grow(state->allocator, state->types, (size_t)state->type_capacity * sizeof(_type_t), (size_t)new_capacity * sizeof(_type_t), alignof(_type_t));
                state->type_capacity = new_capacity;
            }
            uint32_t index = state->type_count++;
            _type_t *pool = &state->types[index];
            memset((void *)pool, 0, sizeof(_type_t));
            memcpy(pool->name, builder->_name, MAXIMUM_NAME_LENGTH);
            pool->ticket = builder->_ticket;
            state->tickets.data[builder->_ticket] = index;
            pool->column_count = builder->_column_count;
            _columns_from_staging(state->allocator, pool->columns, pool->facts, builder->_columns, builder->_column_count, builder->_defaults);
            pool->aspect_count = builder->_aspect_count;
            memcpy(pool->aspects, builder->_aspects, sizeof(pool->aspects));
            _copy_clamped(pool->category, COLUMN_NAME_LENGTH, builder->_description.category);
            _copy_clamped(pool->description, DESCRIPTION_LENGTH, builder->_description.description);
            _copy_clamped(pool->required_parent, MAXIMUM_NAME_LENGTH, builder->_description.required_parent);
            pool->singleton = builder->_description.singleton;
            pool->hidden = builder->_description.hidden;
            pool->static_transform = builder->_static_transform;
            pool->release = builder->_release;
            pool->release_user_data = builder->_release_user_data;
            pool->clone_hook = builder->_clone;
            pool->clone_user_data = builder->_clone_user_data;
            pool->references = _type_has_references(state, pool);
            pool->reflection = _reflection_build(state->allocator, builder->_members, builder->_member_count, builder->_descriptions, builder->_described, builder->_column_count);
            uint64_t name_hash = hash_fnv1a_64(pool->name) & state->type_hash_mask;
            if (!map_get(&state->types_by_name, name_hash))
            {
                map_set(&state->types_by_name, name_hash, index); // a second name of the same hash is found by the walk
            }
            return {index};
        }

        type_t register_type(tree_t *tree, const char *name, uint32_t size, uint32_t alignment)
        {
            type_builder_t builder = begin_type(tree, name);
            add_column(&builder, "data", size, alignment);
            return end_type(&builder);
        }

        // by the name's hash, so a clone across trees finds its types in a time that does not follow how many there are;
        // no entry means no type's name hashes there, and an entry of another name a collision the walk settles
        uint32_t _find_type(_tree_t *state, const char *name)
        {
            uint32_t *hashed = map_get(&state->types_by_name, hash_fnv1a_64(name) & state->type_hash_mask);
            if (!hashed)
            {
                return 0;
            }
            if (strcmp(state->types[*hashed].name, name) == 0)
            {
                return *hashed;
            }
            for (uint32_t index = 1; index < state->type_count; index++)
            {
                if (strcmp(state->types[index].name, name) == 0)
                {
                    return index;
                }
            }
            return 0;
        }

        type_t find_type(tree_t *tree, const char *name)
        {
            _tree_t *state = _state(tree);
            if (!state || !name)
            {
                return {};
            }
            return {_find_type(state, name)};
        }

        uint32_t type_count(tree_t *tree)
        {
            _tree_t *state = _state(tree);
            return state ? state->type_count - 1 : 0;
        }

        const char *type_name(tree_t *tree, type_t type)
        {
            _tree_t *state = _state(tree);
            _type_t *pool = state ? _type_at(state, type.index) : nullptr;
            return pool ? pool->name : "";
        }

        type_description_t type_description(tree_t *tree, type_t type)
        {
            _tree_t *state = _state(tree);
            _type_t *pool = state ? _type_at(state, type.index) : nullptr;
            if (!pool)
            {
                return {"", "", "", 0, false};
            }
            return {pool->category, pool->description, pool->required_parent, pool->singleton, pool->hidden};
        }

        bool type_allows_parent(tree_t *tree, type_t type, node_t parent_node)
        {
            _tree_t *state = _state(tree);
            _type_t *pool = state ? _type_at(state, type.index) : nullptr;
            if (!pool)
            {
                return false;
            }
            if (pool->required_parent[0] == '\0')
            {
                return true;
            }
            // an unregistered requirement can never be met: a typo surfaces instead of passing
            type_t required = find_type(tree, pool->required_parent);
            if (required.index == 0)
            {
                return false;
            }
            for (_slot_t *cursor = _slot(tree, parent_node); cursor; cursor = _index_alive(state, cursor->parent) ? &state->slots[cursor->parent] : nullptr)
            {
                if (cursor->type == required.index)
                {
                    return true;
                }
            }
            return false;
        }

        bool type_has_aspect(tree_t *tree, type_t type, aspect_t aspect)
        {
            _tree_t *state = _state(tree);
            _type_t *pool = state ? _type_at(state, type.index) : nullptr;
            return pool && _aspect_position(pool, aspect.index) != NO_INDEX;
        }

        // the type's column, or null: no such type, {} (silently), or a column of another registration (set_error)
        static _type_t *_type_column(_tree_t *state, type_t type, column_t column, const char *call)
        {
            _type_t *pool = state ? _type_at(state, type.index) : nullptr;
            if (!pool || !_column_of(state, column, pool->ticket, pool->column_count, call))
            {
                return nullptr;
            }
            return pool;
        }

        uint32_t column_count(tree_t *tree, type_t type)
        {
            _tree_t *state = _state(tree);
            _type_t *pool = state ? _type_at(state, type.index) : nullptr;
            return pool ? pool->column_count : 0;
        }

        column_t column_at(tree_t *tree, type_t type, uint32_t index)
        {
            _tree_t *state = _state(tree);
            _type_t *pool = state ? _type_at(state, type.index) : nullptr;
            if (!pool || index >= pool->column_count)
            {
                return {};
            }
            return {index + 1, pool->ticket};
        }

        column_t find_column(tree_t *tree, type_t type, const char *name)
        {
            _tree_t *state = _state(tree);
            _type_t *pool = state ? _type_at(state, type.index) : nullptr;
            if (!pool || !name)
            {
                return {};
            }
            for (uint32_t column_index = 0; column_index < pool->column_count; column_index++)
            {
                if (strcmp(pool->facts[column_index].name, name) == 0)
                {
                    return {column_index + 1, pool->ticket};
                }
            }
            return {};
        }

        const char *column_name(tree_t *tree, type_t type, column_t column)
        {
            _type_t *pool = _type_column(_state(tree), type, column, "column_name");
            return pool ? pool->facts[column.index - 1].name : "";
        }

        uint32_t column_size(tree_t *tree, type_t type, column_t column)
        {
            _type_t *pool = _type_column(_state(tree), type, column, "column_size");
            return pool ? pool->columns[column.index - 1].size : 0;
        }

        value_kind_t column_kind(tree_t *tree, type_t type, column_t column)
        {
            _type_t *pool = _type_column(_state(tree), type, column, "column_kind");
            return pool ? pool->facts[column.index - 1].kind : value_kind_t::raw;
        }

        const void *column_default(tree_t *tree, type_t type, column_t column)
        {
            _type_t *pool = _type_column(_state(tree), type, column, "column_default");
            return pool ? pool->columns[column.index - 1].default_value : nullptr;
        }

        // ---- nodes --------------------------------------------------------------------------

        // a node's generation is all of the handle's field: no context bits
        static uint32_t _next_generation(uint32_t generation)
        {
            uint32_t next = (generation + 1) & HANDLE_GENERATION_MASK;
            return next == 0 ? 1 : next;
        }

        node_t _test_set_generation(tree_t *tree, node_t node, uint32_t generation)
        {
            _slot_t *slot = _slot(tree, node);
            if (!slot || (generation & HANDLE_GENERATION_MASK) == 0)
            {
                return {};
            }
            uint32_t index = handle_index(node.handle);
            slot->generation = generation & HANDLE_GENERATION_MASK;
            _tree_t *state = tree->_state;
            _type_t *pool = &state->types[slot->type];
            pool->row_handle[slot->row] = _handle_at(state, index); // the back-maps hold the handle too
            for (uint32_t position = 0; position < pool->aspect_count; position++)
            {
                state->aspects[pool->aspects[position]].row_handle[slot->aspect_row[position]] = _handle_at(state, index);
            }
            return _handle_at(state, index);
        }

        node_t create(tree_t *tree, type_t type)
        {
            _tree_t *state = _state(tree);
            _type_t *pool = state ? _type_at(state, type.index) : nullptr;
            if (!pool)
            {
                set_error("nodes: create: no such type");
                return {};
            }
            if (!_structural(state, "create"))
            {
                return {};
            }
            uint32_t index;
            if (state->free_count > 0)
            {
                index = state->free_indices[--state->free_count];
            }
            else
            {
                _ensure_slots(state, state->slot_count + 1);
                index = state->slot_count++;
                state->slots[index].generation = _first_generation(state->seed, index);
            }
            _slot_t *slot = &state->slots[index];
            uint32_t generation = slot->generation;
            memset((void *)slot, 0, sizeof(_slot_t));
            slot->generation = generation;
            slot->type = (uint16_t)type.index;
            for (uint32_t position = 0; position < MAXIMUM_ASPECTS_PER_NODE; position++)
            {
                slot->aspect_row[position] = NO_INDEX;
            }
            slot->parent = NO_INDEX;
            slot->first_child = NO_INDEX;
            slot->last_child = NO_INDEX;
            slot->next_sibling = NO_INDEX;
            slot->previous_sibling = NO_INDEX;
            slot->name = NO_INDEX;
            slot->flags = SLOT_ALIVE;
            _append(state, index, NO_INDEX); // every fresh node enters the root list

            _ensure_rows(state, pool, pool->count + 1);
            uint32_t row = pool->count++;
            slot->row = row;
            pool->row_slot[row] = index;
            pool->row_handle[row] = _handle_at(state, index);
            pool->enabled[row] = 1; // a fresh root, enabled
            _columns_stamp(pool->columns, pool->column_count, row);
            pool->version++;
            pool->rows_version++;
            state->structure_version++;

            _aspects_attach(state, index);
            _transform_after_create(state, index);
            return _handle_at(state, index);
        }

        void create(tree_t *tree, type_t type, uint32_t count, node_t *out_nodes)
        {
            _tree_t *state = _state(tree);
            _type_t *pool = state ? _type_at(state, type.index) : nullptr;
            bool refused = !pool || !_structural(state, "create"); // the lock said itself
            if (!pool)
            {
                set_error("nodes: create: no such type");
            }
            if (refused)
            {
                for (uint32_t node_index = 0; node_index < count; node_index++)
                {
                    out_nodes[node_index] = {};
                }
                return;
            }
            uint32_t recycled = state->free_count < count ? state->free_count : count;
            _ensure_slots(state, state->slot_count + (count - recycled));
            _ensure_rows(state, pool, pool->count + count);
            for (uint32_t position = 0; position < pool->aspect_count; position++)
            {
                reserve(tree, aspect_t{pool->aspects[position]}, state->aspects[pool->aspects[position]].count + count);
            }
            for (uint32_t node_index = 0; node_index < count; node_index++)
            {
                out_nodes[node_index] = create(tree, type);
            }
        }

        void destroy(tree_t *tree, node_t node)
        {
            _tree_t *state = _state(tree);
            _slot_t *slot = _slot(tree, node);
            if (!slot || !_structural(state, "destroy"))
            {
                return;
            }
            uint32_t index = handle_index(node.handle);
            _type_t *pool = &state->types[slot->type];
            if (pool->release)
            {
                pool->release(tree, node, pool->release_user_data);
                // the hook may have created nodes, which moves the slot array, or destroyed this
                // very node, which is then already done: the slot is looked up again after it
                slot = _slot(tree, node);
                if (!slot)
                {
                    return;
                }
                pool = &state->types[slot->type];
            }

            // the unique claim goes while the links, and so the scope, are intact; the children
            // this re-homes to roots change scope too - their old scope is this node's
            uint32_t orphan_old_scope = NO_INDEX;
            if (state->unique_count > 0)
            {
                orphan_old_scope = _scope_index(state, index);
                if (slot->flags & SLOT_UNIQUE)
                {
                    _unique_unregister(state, index, slot->name);
                    slot->flags &= (uint8_t)~SLOT_UNIQUE;
                    state->unique_count--;
                }
            }

            // swap-remove the row from every column, so the pool stays packed
            uint32_t row = slot->row;
            uint32_t last = pool->count - 1;
            if (row != last)
            {
                _columns_copy_row(pool->columns, pool->column_count, row, pool->columns, last);
                pool->row_slot[row] = pool->row_slot[last];
                pool->row_handle[row] = pool->row_handle[last];
                pool->enabled[row] = pool->enabled[last];
                state->slots[pool->row_slot[last]].row = row;
                _aspects_type_row_moved(state, pool->row_slot[row]); // the joins follow the swapped row
            }
            pool->count--;
            pool->version++;
            pool->rows_version++;
            state->structure_version++;

            // out of its sibling list, then the children to the end of the root list with their own subtrees (a
            // cascade is destroy_subtree) - before its aspect rows go, so no row names one that is gone
            _unlink(state, index);
            for (uint32_t child = slot->first_child; child != NO_INDEX;)
            {
                uint32_t next = state->slots[child].next_sibling;
                bool child_scopes_itself = (state->slots[child].flags & SLOT_SCOPE) != 0;
                _append(state, child, NO_INDEX);
                state->slots[child].version++; // its parent changed
                _structure_changed(state, child);
                if (!child_scopes_itself)
                {
                    _unique_rescope(state, child, orphan_old_scope);
                }
                child = next;
            }
            slot->first_child = NO_INDEX;
            slot->last_child = NO_INDEX;
            slot->child_count = 0;
            _aspects_detach(state, index);
            _name_release(state, slot->name); // its name given back when it was the last to carry it
            slot->name = NO_INDEX;
            slot->flags = 0;
            slot->generation = _next_generation(slot->generation);

            _ensure_free(state, state->free_count + 1);
            state->free_indices[state->free_count++] = index;
        }

        void destroy_later(tree_t *tree, node_t node)
        {
            _tree_t *state = _state(tree);
            if (!state || !_slot(tree, node))
            {
                return;
            }
            list_push(&state->pending, node);
        }

        void flush(tree_t *tree)
        {
            _tree_t *state = _state(tree);
            if (!state || !_structural(state, "flush") || state->pending.length == 0)
            {
                return;
            }
            // the list is taken whole first: a release hook may queue more, which is the next flush's
            uint32_t count = state->pending.length;
            node_t *queued = allocate_array<node_t>(state->allocator, count);
            memcpy(queued, state->pending.data, (size_t)count * sizeof(node_t));
            list_clear(&state->pending);
            for (uint32_t queued_index = 0; queued_index < count; queued_index++)
            {
                destroy_subtree(tree, queued[queued_index]); // a node already gone inside another's subtree is skipped by its generation
            }
            free(state->allocator, queued, (size_t)count * sizeof(node_t));
        }

        bool valid(tree_t *tree, node_t node)
        {
            return _slot(tree, node) != nullptr;
        }

        node_t at(tree_t *tree, uint32_t index)
        {
            _tree_t *state = _state(tree);
            if (!state || !_index_alive(state, index))
            {
                return {};
            }
            return _handle_at(state, index);
        }

        uint32_t count(tree_t *tree)
        {
            _tree_t *state = _state(tree);
            return state ? state->slot_count - state->free_count : 0;
        }

        uint32_t count(tree_t *tree, type_t type)
        {
            _tree_t *state = _state(tree);
            _type_t *pool = state ? _type_at(state, type.index) : nullptr;
            return pool ? pool->count : 0;
        }

        type_t type_of(tree_t *tree, node_t node)
        {
            _slot_t *slot = _slot(tree, node);
            return slot ? type_t{slot->type} : type_t{};
        }

        uint32_t version(tree_t *tree, node_t node)
        {
            _slot_t *slot = _slot(tree, node);
            return slot ? slot->version : 0;
        }

        uint32_t type_version(tree_t *tree, type_t type)
        {
            _tree_t *state = _state(tree);
            _type_t *pool = state ? _type_at(state, type.index) : nullptr;
            return pool ? pool->version : 0;
        }

        uint32_t rows_version(tree_t *tree, type_t type)
        {
            _tree_t *state = _state(tree);
            _type_t *pool = state ? _type_at(state, type.index) : nullptr;
            return pool ? pool->rows_version : 0;
        }

        uint32_t serial(tree_t *tree)
        {
            _tree_t *state = _state(tree);
            return state ? state->seed : 0;
        }

        uint32_t labels_version(tree_t *tree)
        {
            _tree_t *state = _state(tree);
            return state ? state->labels_version : 0;
        }

        uint32_t structure_version(tree_t *tree)
        {
            _tree_t *state = _state(tree);
            return state ? state->structure_version : 0;
        }

        // ---- the lock and the owner ---------------------------------------------------------

        bool _locked_refusal(const char *call)
        {
            set_error("nodes: %s: the tree is locked", call);
            return false;
        }

        void lock(tree_t *tree)
        {
            _tree_t *state = _state(tree);
            if (!state)
            {
                return;
            }
            _owner_check(state);
            if (state->lock_count == 0)
            {
                // the order settled first: a locked tree owes no repack and spends no repair, so a
                // view under the lock writes nothing and two workers may read one aspect
                for (uint32_t aspect_index = 1; aspect_index < state->aspect_count; aspect_index++)
                {
                    _order(state, aspect_index);
                }
            }
            state->lock_count++;
        }

        void unlock(tree_t *tree)
        {
            _tree_t *state = _state(tree);
            if (!state)
            {
                return;
            }
            _owner_check(state);
            if (state->lock_count == 0)
            {
                set_error("nodes: unlock: the tree is not locked");
                return;
            }
            state->lock_count--;
        }

        bool locked(tree_t *tree)
        {
            _tree_t *state = _state(tree);
            return state && state->lock_count > 0;
        }

        void adopt(tree_t *tree)
        {
            _tree_t *state = _state(tree);
            if (state)
            {
                state->owner = thread_id();
            }
        }

        // A column found by its owner alone, through the ticket table: its storage, its facts, what its registration
        // said of it, and its type (null for an aspect's)
        struct _owned_column_t
        {
            _column_t *column;
            _column_facts_t *facts;
            _reflection_t *reflection;
            _type_t *pool;
        };

        // false for {} silently, and with set_error for a column that names no registration of this tree
        static bool _owned_column(_tree_t *state, column_t column, const char *call, _owned_column_t *out)
        {
            *out = {};
            if (!state || column.index == 0)
            {
                return false;
            }
            uint32_t target = column._owner < state->tickets.length ? state->tickets.data[column._owner] : 0;
            if (target != 0 && (target & TICKET_ASPECT))
            {
                _aspect_t *aspect = &state->aspects[target & ~TICKET_ASPECT];
                if (column.index <= aspect->column_count)
                {
                    *out = {&aspect->columns[column.index - 1], &aspect->facts[column.index - 1], aspect->reflection, nullptr};
                    return true;
                }
            }
            else if (target != 0)
            {
                _type_t *pool = &state->types[target];
                if (column.index <= pool->column_count)
                {
                    *out = {&pool->columns[column.index - 1], &pool->facts[column.index - 1], pool->reflection, pool};
                    return true;
                }
            }
            _column_refused(state, column, call, 0);
            return false;
        }

        // a column by its owner alone; null, and set_error for one that names no registration of this tree, when it is
        // not one; out_pool is its type's, null for an aspect's
        static _column_t *_column_by_owner(_tree_t *state, column_t column, const char *call, _type_t **out_pool)
        {
            _owned_column_t owned;
            bool found = _owned_column(state, column, call, &owned);
            *out_pool = owned.pool;
            return found ? owned.column : nullptr;
        }

        // ---- what a column says of itself --------------------------------------------------

        const char *column_name(tree_t *tree, column_t column)
        {
            _owned_column_t owned;
            return _owned_column(_state(tree), column, "column_name", &owned) ? owned.facts->name : "";
        }

        uint32_t column_size(tree_t *tree, column_t column)
        {
            _owned_column_t owned;
            return _owned_column(_state(tree), column, "column_size", &owned) ? owned.column->size : 0;
        }

        value_kind_t column_kind(tree_t *tree, column_t column)
        {
            _owned_column_t owned;
            return _owned_column(_state(tree), column, "column_kind", &owned) ? owned.facts->kind : value_kind_t::raw;
        }

        const void *column_default(tree_t *tree, column_t column)
        {
            _owned_column_t owned;
            return _owned_column(_state(tree), column, "column_default", &owned) ? owned.column->default_value : nullptr;
        }

        uint32_t value_kind_size(value_kind_t kind)
        {
            switch (kind)
            {
            case value_kind_t::raw:
            case value_kind_t::string:
            case value_kind_t::structure:
                return 0;
            case value_kind_t::boolean:
            case value_kind_t::int8:
            case value_kind_t::uint8:
                return 1;
            case value_kind_t::int16:
            case value_kind_t::uint16:
                return 2;
            case value_kind_t::int32:
            case value_kind_t::uint32:
            case value_kind_t::float32:
                return 4;
            case value_kind_t::int64:
            case value_kind_t::uint64:
            case value_kind_t::float64:
                return 8;
            case value_kind_t::vector2:
                return sizeof(vector2_t);
            case value_kind_t::vector3:
                return sizeof(vector3_t);
            case value_kind_t::vector4:
                return sizeof(vector4_t);
            case value_kind_t::quaternion:
                return sizeof(quaternion_t);
            case value_kind_t::color:
                return sizeof(color_t);
            case value_kind_t::handle:
                return sizeof(handle_t);
            case value_kind_t::node_reference:
                return sizeof(node_t);
            case value_kind_t::matrix4:
                return sizeof(matrix4_t);
            case value_kind_t::transform2x3:
                return sizeof(shapes::transform_t);
            }
            return 0;
        }

        uint32_t member_count(tree_t *tree, column_t column)
        {
            _owned_column_t owned;
            return _owned_column(_state(tree), column, "member_count", &owned) && owned.reflection ? owned.reflection->member_counts[column.index - 1] : 0;
        }

        member_t member(tree_t *tree, column_t column, uint32_t index)
        {
            _owned_column_t owned;
            if (!_owned_column(_state(tree), column, "member", &owned) || !owned.reflection || index >= owned.reflection->member_counts[column.index - 1])
            {
                return {};
            }
            const _member_t *found = &owned.reflection->members[owned.reflection->member_first[column.index - 1] + index];
            return {found->name, found->offset, found->size, found->kind};
        }

        column_description_t member_description(tree_t *tree, column_t column, uint32_t index)
        {
            _owned_column_t owned;
            if (!_owned_column(_state(tree), column, "member_description", &owned) || !owned.reflection || index >= owned.reflection->member_counts[column.index - 1])
            {
                return {};
            }
            return owned.reflection->members[owned.reflection->member_first[column.index - 1] + index].description;
        }

        column_description_t column_description(tree_t *tree, column_t column)
        {
            _owned_column_t owned;
            if (!_owned_column(_state(tree), column, "column_description", &owned) || !owned.reflection)
            {
                return {};
            }
            return owned.reflection->descriptions[column.index - 1];
        }

        uint32_t column_version(tree_t *tree, column_t column)
        {
            _type_t *pool;
            _column_t *found = _column_by_owner(_state(tree), column, "column_version", &pool);
            return found ? found->version : 0;
        }

        void touch(tree_t *tree, node_t node)
        {
            _slot_t *slot = _slot(tree, node);
            if (!slot)
            {
                return;
            }
            slot->version++;
            tree->_state->types[slot->type].version++;
        }

        void touch(tree_t *tree, column_t column)
        {
            _type_t *pool;
            _column_t *found = _column_by_owner(_state(tree), column, "touch", &pool);
            if (!found)
            {
                return;
            }
            found->version++;
            if (pool)
            {
                pool->version++;
            }
        }

        uint32_t change_tick(tree_t *tree)
        {
            _tree_t *state = _state(tree);
            if (!state)
            {
                return 0;
            }
            state->tick_read = true;
            return state->tick;
        }

        void _test_set_tick(tree_t *tree, uint32_t tick)
        {
            _tree_t *state = _state(tree);
            if (state)
            {
                state->tick = tick;
                state->tick_read = false;
            }
        }

        void _test_set_type_hash_mask(tree_t *tree, uint64_t mask)
        {
            _tree_t *state = _state(tree);
            if (state)
            {
                state->type_hash_mask = mask;
            }
        }

        // ---- data ---------------------------------------------------------------------------

        void *field(tree_t *tree, node_t node, column_t column)
        {
            _slot_t *slot = _slot(tree, node);
            if (!slot)
            {
                return nullptr;
            }
            _type_t *pool = &tree->_state->types[slot->type];
            if (!_column_of(tree->_state, column, pool->ticket, pool->column_count, "field"))
            {
                return nullptr;
            }
            slot->version++;
            pool->version++;
            pool->columns[column.index - 1].version++;
            return _row(&pool->columns[column.index - 1], slot->row);
        }

        const void *field_const(tree_t *tree, node_t node, column_t column)
        {
            _slot_t *slot = _slot(tree, node);
            if (!slot)
            {
                return nullptr;
            }
            _type_t *pool = &tree->_state->types[slot->type];
            if (!_column_of(tree->_state, column, pool->ticket, pool->column_count, "field_const"))
            {
                return nullptr;
            }
            return _row(&pool->columns[column.index - 1], slot->row);
        }

        // the first column, whatever the type: no column handle to check
        void *data(tree_t *tree, node_t node)
        {
            _slot_t *slot = _slot(tree, node);
            if (!slot)
            {
                return nullptr;
            }
            _type_t *pool = &tree->_state->types[slot->type];
            if (pool->column_count == 0)
            {
                return nullptr;
            }
            slot->version++;
            pool->version++;
            pool->columns[0].version++;
            return _row(&pool->columns[0], slot->row);
        }

        const void *data_const(tree_t *tree, node_t node)
        {
            _slot_t *slot = _slot(tree, node);
            if (!slot)
            {
                return nullptr;
            }
            _type_t *pool = &tree->_state->types[slot->type];
            return pool->column_count == 0 ? nullptr : _row(&pool->columns[0], slot->row);
        }

        void *column_data(tree_t *tree, type_t type, column_t column)
        {
            _type_t *pool = _type_column(_state(tree), type, column, "column_data");
            return pool ? pool->columns[column.index - 1].data : nullptr;
        }

        view_t view(tree_t *tree, type_t type)
        {
            _tree_t *state = _state(tree);
            _type_t *pool = state ? _type_at(state, type.index) : nullptr;
            if (!pool)
            {
                return {};
            }
            view_t result = {};
            result.data = pool->column_count > 0 ? pool->columns[0].data : nullptr;
            result.stride = pool->column_count > 0 ? pool->columns[0].size : 0;
            result.count = pool->count;
            result.handles = pool->row_handle;
            result.enabled = pool->enabled;
            result.rows_version = pool->rows_version;
            return result;
        }

        void each(tree_t *tree, type_t type, visit_function_t function, void *user_data)
        {
            // the rows as they stand when the walk begins; a create inside the callback moves the
            // columns, so the view is read again after every call, and a row it adds is not
            // walked - a destroy inside is destroy_later, or the row swapped into this one is skipped
            view_t rows = view(tree, type);
            uint32_t total = rows.count;
            for (uint32_t row = 0; row < total && row < rows.count; row++)
            {
                if (function(rows.handles[row], rows.data ? (uint8_t *)rows.data + (size_t)row * rows.stride : nullptr, user_data) == visit_result_t::stop)
                {
                    return; // stop ends it; skip_children means nothing to a sweep of rows: the next row
                }
                rows = view(tree, type);
            }
        }

        // ---- flags --------------------------------------------------------------------------

        void set_enabled(tree_t *tree, node_t node, bool is_enabled)
        {
            _slot_t *slot = _slot(tree, node);
            if (!slot)
            {
                return;
            }
            bool currently = (slot->flags & SLOT_DISABLED) == 0;
            if (currently == is_enabled)
            {
                return;
            }
            _tree_t *state = tree->_state;
            uint32_t index = handle_index(node.handle);
            bool before = _enabled_here(slot->flags);
            if (is_enabled)
            {
                slot->flags &= (uint8_t)~SLOT_DISABLED;
            }
            else
            {
                slot->flags |= SLOT_DISABLED;
            }
            slot->version++;
            state->labels_version++; // a name or a flag: what an outline shows
            if (_enabled_here(slot->flags) != before)
            {
                _enabled_rows(state, index, !before);
            }
            if (slot->flags & SLOT_DISABLED_ABOVE)
            {
                return; // disabled from above either way: nothing under it changes
            }
            // the answer for its subtree changed: the descendants' flag from above, down to where a node is disabled
            // itself - under it nothing changes
            _stack_t stack;
            _stack_init(&stack, state->allocator);
            for (uint32_t child = slot->first_child; child != NO_INDEX; child = state->slots[child].next_sibling)
            {
                _stack_push(&stack, child);
            }
            while (stack.count > 0)
            {
                uint32_t current = stack.items[--stack.count];
                _enabled_refresh(state, current);
                if (state->slots[current].flags & SLOT_DISABLED)
                {
                    continue;
                }
                for (uint32_t child = state->slots[current].first_child; child != NO_INDEX; child = state->slots[child].next_sibling)
                {
                    _stack_push(&stack, child);
                }
            }
            _stack_free(&stack);
        }

        bool enabled(tree_t *tree, node_t node)
        {
            _slot_t *slot = _slot(tree, node);
            return slot && (slot->flags & SLOT_DISABLED) == 0;
        }

        bool enabled_in_hierarchy(tree_t *tree, node_t node)
        {
            _slot_t *slot = _slot(tree, node);
            return slot && _enabled_here(slot->flags); // the flag from above is kept, so no walk to the root
        }

        void _enabled_rows(_tree_t *state, uint32_t index, bool value)
        {
            _slot_t *slot = &state->slots[index];
            _type_t *pool = &state->types[slot->type];
            pool->enabled[slot->row] = value ? 1 : 0;
            for (uint32_t position = 0; position < pool->aspect_count; position++)
            {
                state->aspects[pool->aspects[position]].enabled[slot->aspect_row[position]] = value ? 1 : 0;
            }
        }

        void set_user_flags(tree_t *tree, node_t node, uint8_t flags)
        {
            _slot_t *slot = _slot(tree, node);
            if (!slot || slot->user_flags == flags)
            {
                return;
            }
            slot->user_flags = flags;
            slot->version++;
            tree->_state->labels_version++; // a name or a flag: what an outline shows
        }

        uint8_t user_flags(tree_t *tree, node_t node)
        {
            _slot_t *slot = _slot(tree, node);
            return slot ? slot->user_flags : 0;
        }
    } // namespace nodes
} // namespace pyco
