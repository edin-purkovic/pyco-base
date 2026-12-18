#pragma once
// pyco_base/src/nodes/internal.h - what the files under pyco_base/src/nodes/ share.
// tree.cpp is the value itself: slots and handles, types and their columns, create and destroy,
// data access, views, flags, deferred destruction. hierarchy.cpp is the sibling lists, attach
// and detach, the walks, and clone and destroy of a subtree. names.cpp is the interned table,
// names, scopes and unique names, and the path grammar both ways. aspects.cpp is the compacted
// column sets, their order kept or rebuilt, and the joins to the types' rows. transform.cpp is the
// first client of an ordered aspect: the transform and its propagation, written on the aspect the
// way an app's would be. debug.cpp checks a tree: `validate`.
//
// Indices: a slot index names a node for as long as it is alive; NO_INDEX is none. Types,
// columns and aspects count from 1 in public handles so that a zeroed handle is none, and the
// arrays here keep slot 0 unused for the same reason.

#include "../internal.h"
#include <string.h>
#include <stdio.h>

namespace pyco
{
    namespace nodes
    {
        constexpr uint32_t NO_INDEX = 0xffffffffu;

        // _slot_t::flags
        constexpr uint8_t SLOT_ALIVE = 1u << 0;
        constexpr uint8_t SLOT_DISABLED = 1u << 1;
        constexpr uint8_t SLOT_SCOPE = 1u << 2;
        constexpr uint8_t SLOT_UNIQUE = 1u << 3;
        constexpr uint8_t SLOT_DISABLED_ABOVE = 1u << 4; // an ancestor is disabled: kept by set_enabled's walk and the reparent walk

        // a node and every ancestor enabled: what the `enabled` rows hold
        inline bool _enabled_here(uint8_t flags) { return (flags & (SLOT_DISABLED | SLOT_DISABLED_ABOVE)) == 0; }

        // the transform aspects' `state` bits, TRANSFORM_DIRTY and TRANSFORM_STATIC, are public

        // what a create, a destroy, `field` and a row copy read of a column - nothing that holds a name
        struct _column_t
        {
            uint8_t *data;          // capacity * size bytes, aligned to the facts' alignment
            uint8_t *default_value; // size bytes, or null for zeros
            uint32_t size;
            uint32_t version; // column_version: a door reached it for this column, or touch named it
        };

        // what describes a column: read by a registration, a growth, clone's match and the questions
        struct _column_facts_t
        {
            char name[COLUMN_NAME_LENGTH];
            uint32_t alignment; // a power of two
            value_kind_t kind;
        };

        // What a registration says of its columns: one block, made at end_type / end_aspect from what
        // the builder staged, the strings copied into its tail; null for a registration that said nothing.
        struct _member_t
        {
            char name[COLUMN_NAME_LENGTH];
            uint32_t offset;
            uint32_t size;
            value_kind_t kind;
            column_description_t description; // {} for a member that said nothing; strings in the block
        };
        struct _reflection_t
        {
            size_t bytes;                                       // the whole block, freed as one
            _member_t *members;                                 // grouped by column, in the order they were added
            uint8_t member_first[MAXIMUM_COLUMNS];              // a column's first in `members`
            uint8_t member_counts[MAXIMUM_COLUMNS];             // and how many
            column_description_t descriptions[MAXIMUM_COLUMNS]; // {} for a column not described; strings in the block
        };
        static_assert(MAXIMUM_MEMBERS <= 255, "a column's members are counted in a byte");

        // One cache line a node: validating a handle and reaching its rows read this line alone.
        struct alignas(64) _slot_t
        {
            uint32_t generation;
            uint16_t type; // end_type refuses the 65 536th type
            uint8_t flags; // SLOT_*
            uint8_t user_flags;
            uint32_t row;
            uint32_t aspect_row[MAXIMUM_ASPECTS_PER_NODE]; // by the type's aspect position
            uint32_t parent;
            uint32_t first_child;
            uint32_t last_child;
            uint32_t next_sibling;
            uint32_t previous_sibling;
            uint32_t child_count; // kept by _append and _unlink
            uint32_t depth;       // 0 at a root; kept by _append and the walk of _structure_changed
            uint32_t version;
            uint32_t name; // interned id, or NO_INDEX
        };
        static_assert(sizeof(_slot_t) % 64 == 0, "a slot is whole cache lines");
        static_assert(MAXIMUM_ASPECTS_PER_NODE > 4 || sizeof(_slot_t) == 64, "a slot is one cache line while a node has at most four aspect rows");

        // The hot half first - the counts, the ticket, the version, the aspect list, the row arrays and the columns'
        // hot halves - and what describes the type after it, so `field` and a row copy read no line holding a name.
        struct alignas(64) _type_t
        {
            uint32_t count;
            uint32_t capacity;
            uint32_t ticket;       // the registration's, which its columns carry as their owner
            uint32_t version;      // type_version
            uint32_t rows_version; // a row added, removed or moved
            uint32_t column_count;
            uint32_t aspect_count;
            uint32_t aspects[MAXIMUM_ASPECTS_PER_NODE];
            node_t *row_handle;
            uint32_t *row_slot;
            uint32_t *aspect_rows[MAXIMUM_ASPECTS_PER_NODE]; // the join: a type row's row in each aspect, by position
            uint8_t *enabled;                                // a row: 1 where the node and every ancestor is enabled
            release_function_t release;
            void *release_user_data;
            clone_function_t clone_hook;
            void *clone_user_data;
            bool static_transform;
            bool references; // a column of its own or of one of its aspects holds a node_reference: a clone remaps it
            _column_t columns[MAXIMUM_COLUMNS];
            _column_facts_t facts[MAXIMUM_COLUMNS];
            char name[MAXIMUM_NAME_LENGTH];
            char category[COLUMN_NAME_LENGTH];
            char description[DESCRIPTION_LENGTH];
            char required_parent[MAXIMUM_NAME_LENGTH];
            uint32_t singleton;
            bool hidden;
            _reflection_t *reflection; // null when its builder said nothing of its columns
        };

        struct alignas(64) _aspect_t
        {
            uint32_t count;
            uint32_t capacity;
            uint32_t ticket;
            uint32_t rows_version; // a row added, removed or moved, a reorder included
            uint32_t column_count;
            aspect_order_t order;
            bool order_dirty;      // marked: rows packed and each node's row known, nothing claimed of `parents` or the order
            uint32_t repair_spent; // rows moved, and parents rewritten below a moved row, since the owner last ordered or viewed it
            node_t *row_handle;
            uint32_t *row_slot;
            uint32_t *parents;        // the row of the nearest ancestor with the aspect; kept in order for parent_first and subtree
            uint32_t *ancestry_ticks; // the tree's tick when the row's ancestor chain last changed
            type_t *owner_types;      // the join: the row's node's type ...
            uint32_t *owner_rows;     // ... and its row in that type's pool
            uint32_t *subtree_ends;   // subtree only: the row after the last row of this row's subtree
            uint8_t *enabled;         // a row: 1 where the node and every ancestor is enabled
            uint32_t repacks;         // aspect_statistics
            uint32_t repairs;
            uint32_t rows_moved;
            _column_t columns[MAXIMUM_COLUMNS];
            _column_facts_t facts[MAXIMUM_COLUMNS];
            char name[MAXIMUM_NAME_LENGTH];
            _reflection_t *reflection;
        };

        // a registration's ticket names what it made: a type or an aspect, by index
        constexpr uint32_t TICKET_ASPECT = 1u << 31; // set for an aspect; the rest is the index; 0 is a ticket nothing made

        // The interned names: an entry lives while a node carries it or `intern` pinned it, and the last
        // carrier's rename, destroy or clear gives it back - its bytes freed, its bucket emptied by backward shift, its
        // id onto the free list for the next name.
        struct _string_table_t
        {
            char **entries; // null for an id given back
            uint32_t *hashes;
            uint32_t *carriers; // live nodes carrying it
            uint8_t *pinned;    // intern(): kept for the tree's life
            uint32_t count;     // ids handed out, given back ones included
            uint32_t capacity;
            uint32_t live; // entries held
            uint32_t *free_ids;
            uint32_t free_count;
            uint32_t free_capacity;
            uint32_t *buckets; // open addressing: an id, or NO_INDEX
            uint32_t bucket_capacity;
        };

        struct _transform_state_t
        {
            uint32_t aspect; // 0 until transform_aspect registers it
            column_t local;
            column_t local_matrix;
            column_t world_matrix;
            column_t state;
            column_t moved;
            list_t<node_t> changed;
            list_t<uint32_t> changed_rows; // the rows of `changed`, whose `moved` an idle update clears
            // what the last update saw: with all four the same nothing can have moved
            uint32_t seen_local_version;
            uint32_t seen_state_version;
            uint32_t seen_rows_version;
            uint32_t seen_tick;
            bool swept; // an update has run since the aspect was registered
        };

        struct _tree_t
        {
            allocator_t *allocator;
            _slot_t *slots;
            uint32_t slot_count;
            uint32_t slot_capacity;
            uint32_t seed;       // from the process-wide serial: what a slot's first generation is mixed from
            uint64_t owner;      // the thread that writes it: tree_init's, or adopt's
            uint32_t lock_count; // lock / unlock: a structural change is refused while it is above 0
            uint32_t first_root;
            uint32_t last_root;
            uint32_t root_count;
            uint32_t *free_indices;
            uint32_t free_count;
            uint32_t free_capacity;
            _type_t *types; // [0] unused
            uint32_t type_count;
            uint32_t type_capacity;
            _aspect_t *aspects; // [0] unused
            uint32_t aspect_count;
            uint32_t aspect_capacity;
            list_t<uint32_t> tickets; // a ticket to what it registered: [0] unused, 0 for a builder never ended
            _string_table_t strings;
            map_t<uint64_t, node_t> unique_names;    // (scope slot, interned id) -> node
            map_t<uint64_t, uint32_t> types_by_name; // a type's name hashed (FNV-1a 64) -> its index: a collision keeps the first, _find_type walks for the other
            uint64_t type_hash_mask;                 // all ones; the suite's seam narrows it so names collide
            uint32_t unique_count;
            list_t<node_t> pending; // destroy_later
            _transform_state_t transform;
            _transform_state_t transform2; // the plane's
            uint32_t structure_version;
            uint32_t labels_version;  // a name or a flag of any node
            uint32_t subtree_aspects; // aspects of the subtree kind: a move among siblings walks the moved subtree only when some
            uint32_t tick;            // change_tick: the stamp the next change carries
            bool tick_read;           // change_tick was asked since the last stamp, so the next stamp steps the tick first
        };

        // the tick a change is stamped with: stepped first when it was read since the last stamp, so a client that
        // read it sees every change after its reading as after it
        inline uint32_t _stamp(_tree_t *state)
        {
            if (state->tick_read)
            {
                // the counter is modular: past its top it starts again at 0, and tick_after compares stamps across it
                state->tick = state->tick == UINT32_MAX ? 0u : state->tick + 1u;
                state->tick_read = false;
            }
            return state->tick;
        }

        // a growable explicit stack of slot indices - every walk in the module is recursion-free,
        // and this is the one stack they all use (hierarchy.cpp implements it)
        struct _stack_t
        {
            uint32_t storage[64];
            uint32_t *items;
            uint32_t count;
            uint32_t capacity;
            allocator_t *allocator;
        };
        void _stack_init(_stack_t *stack, allocator_t *allocator);
        void _stack_push(_stack_t *stack, uint32_t value);
        void _stack_free(_stack_t *stack);

        // ---- shared helpers ------------------------------------------------------------------
        inline _tree_t *_state(tree_t *tree) { return tree ? tree->_state : nullptr; }
        uint32_t _find_type(_tree_t *state, const char *name); // the type of that name, 0 for none; silent
        inline bool _index_alive(_tree_t *state, uint32_t index) { return index < state->slot_count && (state->slots[index].flags & SLOT_ALIVE) != 0; }
        inline node_t _handle_at(_tree_t *state, uint32_t index) { return {handle_make(index, handle_type_t::node, state->slots[index].generation)}; }
        _slot_t *_slot(tree_t *tree, node_t node); // null unless the node is live in this tree
        inline _type_t *_type_at(_tree_t *state, uint32_t index) { return (index != 0 && index < state->type_count) ? &state->types[index] : nullptr; }
        inline _aspect_t *_aspect_at(_tree_t *state, uint32_t index) { return (index != 0 && index < state->aspect_count) ? &state->aspects[index] : nullptr; }
        inline uint8_t *_row(_column_t *column, uint32_t row) { return column->data + (size_t)row * column->size; }

        void *_grow(allocator_t *allocator, void *pointer, size_t old_size, size_t new_size, size_t alignment); // allocate, copy, free
        void _columns_from_staging(allocator_t *allocator, _column_t *columns, _column_facts_t *facts, const _column_staging_t *staging, uint32_t count, const uint8_t *defaults);
        void _columns_ensure(allocator_t *allocator, _column_t *columns, const _column_facts_t *facts, uint32_t column_count, uint32_t live, uint32_t old_capacity, uint32_t new_capacity);
        void _columns_free(allocator_t *allocator, _column_t *columns, uint32_t column_count, uint32_t capacity);
        void _columns_release_data(allocator_t *allocator, _column_t *columns, uint32_t column_count, uint32_t capacity); // the rows, the defaults kept
        void _columns_stamp(_column_t *columns, uint32_t column_count, uint32_t row);                                     // defaults, or zeros
        void _columns_copy_row(_column_t *columns, uint32_t column_count, uint32_t to, const _column_t *source, uint32_t from);
        column_t _stage_column(_column_staging_t *columns, uint32_t *count, uint8_t *defaults, uint32_t *defaults_used, uint32_t ticket, const char *name, uint32_t size, uint32_t alignment, value_kind_t kind, const void *default_value);
        // The suite's seam: a live node's slot given a generation, its new handle answered, so the wrap
        // past 2^28 - 1 a slot reaches only after that many recycles is shown on one slot. Never the library's call.
        node_t _test_set_generation(tree_t *tree, node_t node, uint32_t generation);
        void _test_set_tick(tree_t *tree, uint32_t tick); // the suite's seam: the tick near its wrap
        // The suite's seam: a type name's hash and-ed with `mask` before a registration, so with 0
        // every name collides and _find_type's walk is shown. Set before the tree's first registration. Never the library's.
        void _test_set_type_hash_mask(tree_t *tree, uint64_t mask);
        uint32_t _first_generation(uint32_t seed, uint32_t index); // a slot's first, all 28 bits, never 0
        // The owner's thread, asserted (ASSERTS_ENABLED is true in every build): create, destroy, clone, flush, clear,
        // trim, reserve, a registration, lock and apply. Not a mutable door - field, data, aspect_field,
        // transform - where the check, a call to thread_id(), measured a third of `data`, and not a link - attach, detach,
        // the moves, attach_in_place - where it measured a fifth of attach (a check over a tenth of its door's cost is left out). A
        // thread writing a tree it does not own meets it at its first create. Not a reader.
        inline void _owner_check(const _tree_t *state) { PYCO_ASSERT(state->owner == thread_id()); }
        void _order(_tree_t *state, uint32_t aspect_index); // an aspect repacked if marked, its repairs given back; the owner's
        bool _locked_refusal(const char *call);             // set_error "<call>: the tree is locked", false; out of line, the rare side
        // a link's gate (attach, detach, the moves): refused under a lock with set_error naming the call
        inline bool _unlocked(const _tree_t *state, const char *call) { return state->lock_count == 0 || _locked_refusal(call); }
        // a structural call's gate: the owner asserted, then refused under a lock
        inline bool _structural(const _tree_t *state, const char *call)
        {
            _owner_check(state);
            return _unlocked(state, call);
        }
        uint32_t _next_serial();               // the process-wide serial a tree's seed (and a commands buffer's) is taken from
        uint32_t _take_ticket(_tree_t *state); // begin_type / begin_aspect: the tree's next, from 1; 0 for a tree not initialised
        // a column asked of a registration it is not of: set_error naming both; asked_ticket 0 when the
        // column alone was asked and names nothing of this tree
        void _column_refused(_tree_t *state, column_t column, const char *call, uint32_t asked_ticket);
        // true when `column` is one of the registration `ticket`'s; {} is a silent miss, and a column of another
        // registration, or one made by hand, a refusal said through _column_refused
        inline bool _column_of(_tree_t *state, column_t column, uint32_t ticket, uint32_t column_count, const char *call)
        {
            if (column._owner == ticket && column.index != 0 && column.index <= column_count)
            {
                return true;
            }
            if (column.index != 0)
            {
                _column_refused(state, column, call, ticket);
            }
            return false;
        }
        void _copy_clamped(char *destination, uint32_t capacity, const char *value);
        // a builder's member and description staged, checked against its own columns
        void _stage_member(_member_staging_t *members, uint32_t *member_count, const _column_staging_t *columns, uint32_t column_count, uint32_t ticket, column_t column, const char *name, uint32_t offset, uint32_t size, value_kind_t kind, const column_description_t &description);
        void _stage_description(column_description_t *descriptions, uint32_t *described, uint32_t column_count, uint32_t ticket, column_t column, const column_description_t &description);
        _reflection_t *_reflection_build(allocator_t *allocator, const _member_staging_t *members, uint32_t member_count, const column_description_t *descriptions, uint32_t described, uint32_t column_count);
        void _reflection_free(allocator_t *allocator, _reflection_t *reflection);

        // hierarchy.cpp
        void _unlink(_tree_t *state, uint32_t child);
        void _append(_tree_t *state, uint32_t child, uint32_t parent);                                                                  // as the last child; NO_INDEX = the root list
        void _structure_changed(_tree_t *state, uint32_t root);                                                                         // parents first: every node's depth, and its aspect rows to _aspects_reparented
        uint32_t _gather(_tree_t *state, uint32_t root, uint32_t **out_nodes, uint32_t **out_parent_positions, uint32_t *out_capacity); // pre-order; the caller frees both with _gather_free
        void _gather_free(_tree_t *state, uint32_t capacity, uint32_t *nodes, uint32_t *parent_positions);
        void _enabled_rows(_tree_t *state, uint32_t index, bool value); // the node's type row and aspect rows
        // the node's SLOT_DISABLED_ABOVE from its parent, and its rows' `enabled` where the answer changed:
        // inline, since every node a reparent walks asks it, and the parent's line is the one the walk read for the depth
        inline void _enabled_refresh(_tree_t *state, uint32_t index)
        {
            _slot_t *slot = &state->slots[index];
            uint8_t flags = slot->flags;
            bool above = slot->parent != NO_INDEX && !_enabled_here(state->slots[slot->parent].flags);
            uint8_t refreshed = above ? (uint8_t)(flags | SLOT_DISABLED_ABOVE) : (uint8_t)(flags & ~SLOT_DISABLED_ABOVE);
            if (refreshed == flags)
            {
                return;
            }
            slot->flags = refreshed;
            if (_enabled_here(refreshed) != _enabled_here(flags)) // the rows hold the answer before: written only when it changed
            {
                _enabled_rows(state, index, _enabled_here(refreshed));
            }
        }

        // names.cpp
        uint32_t _intern(_tree_t *state, const char *text); // the entry, made if new; carries nothing
        void _name_hold(_tree_t *state, uint32_t id);       // a node now carries it (NO_INDEX: nothing)
        void _name_release(_tree_t *state, uint32_t id);    // a node carries it no more: the last one gives it back unless pinned
        void _strings_trim(_tree_t *state);                 // trim(): the table to what is held
        void _strings_clear(_tree_t *state);                // clear(): every entry no longer carried, the intern'ed kept
        uint64_t _strings_bytes(const _tree_t *state, bool reserved);
        uint32_t _lookup(_tree_t *state, const char *text);
        uint32_t _scope_index(_tree_t *state, uint32_t index);
        void _unique_unregister(_tree_t *state, uint32_t index, uint32_t name_id);
        void _unique_rescope(_tree_t *state, uint32_t index, uint32_t old_scope);
        void _strings_free(_tree_t *state);

        // aspects.cpp
        uint32_t _aspect_position(const _type_t *type, uint32_t aspect); // 0..MAXIMUM_ASPECTS_PER_NODE - 1, or NO_INDEX
        void _aspects_attach(_tree_t *state, uint32_t slot_index);       // a row in every aspect of the node's type
        void _aspects_detach(_tree_t *state, uint32_t slot_index);
        void _aspects_free(_tree_t *state);
        void _aspects_clear(_tree_t *state); // clear(): no rows, the capacities kept
        void _aspects_trim(_tree_t *state);  // trim(): the capacities to the rows
        uint64_t _aspect_bytes(const _aspect_t *aspect, uint32_t rows);
        // the walk's word for a node whose ancestor chain changed, parents first: its rows' ticks stamped,
        // a parent_first aspect in order kept so - its `parents` written, the row appended again when its parent's row is
        // after it - and a subtree aspect marked
        void _aspects_reparented(_tree_t *state, uint32_t slot_index);
        void _aspects_sibling_moved(_tree_t *state, uint32_t slot_index);  // a move among siblings: the subtree aspects marked when the subtree holds a row of one
        void _aspects_type_row_moved(_tree_t *state, uint32_t slot_index); // the type pool's swap moved this node's row: the joins follow

        // transform.cpp
        void _transform_after_create(_tree_t *state, uint32_t slot_index); // the type's static flag onto the row
        void _transform_free(_tree_t *state);
        void _transforms_cleared(_tree_t *state); // clear: both aspects' lists of movers emptied
    } // namespace nodes
} // namespace pyco
