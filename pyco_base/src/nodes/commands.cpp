// pyco_base/src/nodes/commands.cpp - commands a worker fills: a tree's changes recorded where the tree
// may not be written and applied by its writer. A record touches no tree; `apply` is the one place a buffer meets one.

#include "internal.h"

namespace pyco
{
    namespace nodes
    {
        enum class _command_kind_t : uint32_t
        {
            create = 0,
            clone,
            clone_from,
            attach,
            detach,
            destroy,
            destroy_subtree,
            set_field,
            set_transform,
            set_name,
            set_enabled,
        };

        struct _command_t
        {
            _command_kind_t kind;
            uint32_t pending; // create and clone: the index of the pending node they answered
            node_t node;      // the node the command is about: a clone's root
            node_t other;     // attach's and clone's parent
            column_t column;  // set_field's
            type_t type;      // create's
            tree_t *from;     // clone_from's
            uint32_t offset;  // into the bytes: set_field's, set_transform's and set_name's
            uint32_t size;    // set_field's size; set_name's length with its terminator, 0 to clear
            bool enabled;     // set_enabled's
        };

        struct _commands_t
        {
            uint32_t generation; // the buffer's serial as a pending node's generation: never 0
            uint32_t pending_count;
            list_t<_command_t> commands;
            list_t<uint8_t> bytes;        // the fields', the transforms' and the names' bytes, copied at the record
            list_t<node_t> resolved;      // the last apply's: a pending node's index -> the node it became
            uint32_t resolved_generation; // the generation those pending nodes carried; 0 when none answers
        };

        // the serial folded into a generation's bits, never 0 (the generation an all-zero handle has)
        static uint32_t _new_generation() { return _next_serial() % HANDLE_GENERATION_MASK + 1; }

        static _commands_t *_buffer(commands_t *commands) { return commands ? commands->_state : nullptr; }

        void commands_init(commands_t *commands, allocator_t *allocator)
        {
            *commands = {};
            commands->allocator = allocator;
            _commands_t *state = allocate_array<_commands_t>(allocator, 1); // zeroed
            state->generation = _new_generation();
            list_init(&state->commands, allocator);
            list_init(&state->bytes, allocator);
            list_init(&state->resolved, allocator);
            commands->_state = state;
        }

        void commands_free(commands_t *commands)
        {
            _commands_t *state = _buffer(commands);
            if (!state)
            {
                return;
            }
            list_free(&state->commands);
            list_free(&state->bytes);
            list_free(&state->resolved);
            free(commands->allocator, state, sizeof(_commands_t));
            *commands = {};
        }

        // what a record drops: the last apply's answers, which hold until the next record or clear
        static void _forget_resolved(_commands_t *state)
        {
            list_clear(&state->resolved);
            state->resolved_generation = 0;
        }

        static void _empty(_commands_t *state)
        {
            list_clear(&state->commands);
            list_clear(&state->bytes);
            state->pending_count = 0;
            state->generation = _new_generation();
        }

        void commands_clear(commands_t *commands)
        {
            _commands_t *state = _buffer(commands);
            if (state)
            {
                _empty(state);
                _forget_resolved(state);
            }
        }

        uint32_t count(commands_t *commands)
        {
            _commands_t *state = _buffer(commands);
            return state ? state->commands.length : 0;
        }

        // ---- the record ----------------------------------------------------------------------------

        // a node a record may name: {}, a tree's node (checked at apply), or a pending node of this buffer's now
        static bool _nameable(_commands_t *state, node_t node, const char *call)
        {
            handle_type_t kind = handle_type(node.handle);
            if (!handle_is_valid(node.handle) || kind == handle_type_t::node)
            {
                return true;
            }
            if (kind != handle_type_t::pending_node)
            {
                set_error("nodes: %s: not a node", call);
                return false;
            }
            if (handle_generation(node.handle) != state->generation || handle_index(node.handle) >= state->pending_count)
            {
                set_error("nodes: %s: a pending node of another buffer, or of this one before its last apply or clear", call);
                return false;
            }
            return true;
        }

        // the next command's room, the last apply's answers dropped; null when the buffer is none or refused room
        static _command_t *_record(commands_t *commands, _command_kind_t kind, const char *call)
        {
            _commands_t *state = _buffer(commands);
            if (!state)
            {
                return nullptr;
            }
            _forget_resolved(state);
            _command_t *command = list_push_zeroed(&state->commands);
            if (!command)
            {
                set_error("nodes: %s: no room for the command", call);
                return nullptr;
            }
            command->kind = kind;
            return command;
        }

        // `size` bytes kept for the command; false when refused room, the command taken back
        static bool _keep_bytes(_commands_t *state, _command_t *command, const void *bytes, uint32_t size, const char *call)
        {
            uint32_t offset = state->bytes.length;
            if (!list_reserve_more(&state->bytes, size))
            {
                set_error("nodes: %s: no room for %u bytes", call, size);
                state->commands.length--;
                return false;
            }
            memcpy(state->bytes.data + offset, bytes, size);
            state->bytes.length += size;
            command->offset = offset;
            return true;
        }

        // create and clone: a new pending node for the command
        static node_t _pending(_commands_t *state, _command_t *command)
        {
            command->pending = state->pending_count++;
            return {handle_make(command->pending, handle_type_t::pending_node, state->generation)};
        }

        static bool _room_for_pending(_commands_t *state, const char *call)
        {
            if (state->pending_count >= HANDLE_INDEX_MASK)
            {
                set_error("nodes: %s: a buffer holds at most %u pending nodes", call, HANDLE_INDEX_MASK);
                return false;
            }
            return true;
        }

        node_t create(commands_t *commands, type_t type)
        {
            _commands_t *state = _buffer(commands);
            if (!state || !_room_for_pending(state, "create"))
            {
                return {};
            }
            _command_t *command = _record(commands, _command_kind_t::create, "create");
            if (!command)
            {
                return {};
            }
            command->type = type;
            return _pending(state, command);
        }

        node_t clone(commands_t *commands, node_t root, node_t parent_node)
        {
            _commands_t *state = _buffer(commands);
            if (!state || !_room_for_pending(state, "clone") || !_nameable(state, root, "clone") || !_nameable(state, parent_node, "clone"))
            {
                return {};
            }
            _command_t *command = _record(commands, _command_kind_t::clone, "clone");
            if (!command)
            {
                return {};
            }
            command->node = root;
            command->other = parent_node;
            return _pending(state, command);
        }

        node_t clone(commands_t *commands, tree_t *from, node_t root, node_t parent_node)
        {
            _commands_t *state = _buffer(commands);
            if (!state || !_room_for_pending(state, "clone") || !_nameable(state, parent_node, "clone"))
            {
                return {};
            }
            if (handle_type(root.handle) != handle_type_t::node)
            {
                set_error("nodes: clone: the root is no node of the tree it is cloned from");
                return {};
            }
            _command_t *command = _record(commands, _command_kind_t::clone_from, "clone");
            if (!command)
            {
                return {};
            }
            command->from = from;
            command->node = root;
            command->other = parent_node;
            return _pending(state, command);
        }

        // a command about one node, or two
        static _command_t *_record_about(commands_t *commands, _command_kind_t kind, node_t node, node_t other, const char *call)
        {
            _commands_t *state = _buffer(commands);
            if (!state || !_nameable(state, node, call) || !_nameable(state, other, call))
            {
                return nullptr;
            }
            _command_t *command = _record(commands, kind, call);
            if (command)
            {
                command->node = node;
                command->other = other;
            }
            return command;
        }

        void attach(commands_t *commands, node_t child, node_t parent_node)
        {
            if (_buffer(commands) && !handle_is_valid(parent_node.handle))
            {
                set_error("nodes: attach: no parent; the root list is detach"); // as the tree's attach refuses {}
                return;
            }
            _record_about(commands, _command_kind_t::attach, child, parent_node, "attach");
        }

        void detach(commands_t *commands, node_t child) { _record_about(commands, _command_kind_t::detach, child, {}, "detach"); }

        void destroy(commands_t *commands, node_t node) { _record_about(commands, _command_kind_t::destroy, node, {}, "destroy"); }

        void destroy_subtree(commands_t *commands, node_t root) { _record_about(commands, _command_kind_t::destroy_subtree, root, {}, "destroy_subtree"); }

        void set_field(commands_t *commands, node_t node, column_t column, const void *bytes, uint32_t size)
        {
            if (_buffer(commands) && (!bytes || size == 0))
            {
                set_error("nodes: set_field: no bytes");
                return;
            }
            _command_t *command = _record_about(commands, _command_kind_t::set_field, node, {}, "set_field");
            if (command && _keep_bytes(commands->_state, command, bytes, size, "set_field"))
            {
                command->column = column;
                command->size = size;
            }
        }

        void set_transform(commands_t *commands, node_t node, const transform_t &local)
        {
            _command_t *command = _record_about(commands, _command_kind_t::set_transform, node, {}, "set_transform");
            if (command)
            {
                _keep_bytes(commands->_state, command, &local, sizeof(transform_t), "set_transform");
            }
        }

        void set_name(commands_t *commands, node_t node, const char *name)
        {
            _command_t *command = _record_about(commands, _command_kind_t::set_name, node, {}, "set_name");
            if (command && name)
            {
                uint32_t size = (uint32_t)strlen(name) + 1;
                if (_keep_bytes(commands->_state, command, name, size, "set_name"))
                {
                    command->size = size;
                }
            }
        }

        void set_enabled(commands_t *commands, node_t node, bool enabled)
        {
            _command_t *command = _record_about(commands, _command_kind_t::set_enabled, node, {}, "set_enabled");
            if (command)
            {
                command->enabled = enabled;
            }
        }

        // ---- the apply ---------------------------------------------------------------------------

        // a recorded node as the tree knows it: a pending one through what its create or clone made
        static node_t _real(_commands_t *state, node_t node)
        {
            if (handle_type(node.handle) != handle_type_t::pending_node)
            {
                return node;
            }
            uint32_t index = handle_index(node.handle);
            return index < state->resolved.length ? state->resolved.data[index] : node_t{};
        }

        // set_field's column checked against the node by its owner: the node's type's, or an aspect's it carries
        static void _apply_field(tree_t *tree, _commands_t *state, node_t node, const _command_t *command)
        {
            _tree_t *tree_state = _state(tree);
            column_t column = command->column;
            uint32_t target = column._owner < tree_state->tickets.length ? tree_state->tickets.data[column._owner] : 0;
            _type_t *pool = &tree_state->types[type_of(tree, node).index];
            uint32_t column_size = 0;
            bool carried = false;
            if (target != 0 && (target & TICKET_ASPECT))
            {
                _aspect_t *aspect = &tree_state->aspects[target & ~TICKET_ASPECT];
                for (uint32_t position = 0; position < pool->aspect_count && !carried; position++)
                {
                    carried = pool->aspects[position] == (target & ~TICKET_ASPECT);
                }
                carried = carried && column.index != 0 && column.index <= aspect->column_count;
                column_size = carried ? aspect->columns[column.index - 1].size : 0;
            }
            else if (target != 0)
            {
                carried = &tree_state->types[target] == pool && column.index != 0 && column.index <= pool->column_count;
                column_size = carried ? pool->columns[column.index - 1].size : 0;
            }
            if (!carried)
            {
                set_error("nodes: apply: set_field: column %u is not of a '%s' node's type or of an aspect it carries", column.index, pool->name);
                return;
            }
            if (command->size != column_size)
            {
                set_error("nodes: apply: set_field: %u bytes for a column of %u", command->size, column_size);
                return;
            }
            void *at = (target & TICKET_ASPECT) ? aspect_field(tree, node, aspect_t{target & ~TICKET_ASPECT}, column) : field(tree, node, column);
            memcpy(at, state->bytes.data + command->offset, command->size);
        }

        void apply(tree_t *tree, commands_t *commands)
        {
            _commands_t *state = _buffer(commands);
            if (!state || !_state(tree) || !_structural(_state(tree), "apply"))
            {
                return;
            }
            _forget_resolved(state);
            if (!list_resize(&state->resolved, state->pending_count))
            {
                set_error("nodes: apply: no room for %u pending nodes' answers", state->pending_count);
                return;
            }
            memset((void *)state->resolved.data, 0, (size_t)state->pending_count * sizeof(node_t)); // {} until made
            for (uint32_t position = 0; position < state->commands.length; position++)
            {
                const _command_t *command = &state->commands.data[position];
                node_t node = _real(state, command->node);
                node_t other = _real(state, command->other);
                bool other_named = handle_is_valid(command->other.handle);
                bool live = valid(tree, node);
                bool other_live = !other_named || valid(tree, other); // {} names nothing, which the tree reads as the roots
                switch (command->kind)
                {
                case _command_kind_t::create:
                    state->resolved.data[command->pending] = create(tree, command->type);
                    break;
                case _command_kind_t::clone:
                    state->resolved.data[command->pending] = live && other_live ? clone(tree, node, other) : node_t{};
                    break;
                case _command_kind_t::clone_from:
                    state->resolved.data[command->pending] = other_live && valid(command->from, node) ? clone(command->from, node, tree, other) : node_t{};
                    break;
                case _command_kind_t::attach:
                    if (live && other_live) // the parent was named at the record
                    {
                        attach(tree, node, other);
                    }
                    break;
                case _command_kind_t::detach:
                    if (live)
                    {
                        detach(tree, node);
                    }
                    break;
                case _command_kind_t::destroy:
                    if (live)
                    {
                        destroy(tree, node);
                    }
                    break;
                case _command_kind_t::destroy_subtree:
                    if (live)
                    {
                        destroy_subtree(tree, node);
                    }
                    break;
                case _command_kind_t::set_field:
                    if (live)
                    {
                        _apply_field(tree, state, node, command);
                    }
                    break;
                case _command_kind_t::set_transform:
                    if (live)
                    {
                        transform_t *local = transform(tree, node);
                        if (local)
                        {
                            memcpy((void *)local, state->bytes.data + command->offset, sizeof(transform_t));
                        }
                        else
                        {
                            set_error("nodes: apply: set_transform: a '%s' node has no transform", type_name(tree, type_of(tree, node)));
                        }
                    }
                    break;
                case _command_kind_t::set_name:
                    if (live)
                    {
                        set_name(tree, node, command->size ? (const char *)state->bytes.data + command->offset : nullptr);
                    }
                    break;
                case _command_kind_t::set_enabled:
                    if (live)
                    {
                        set_enabled(tree, node, command->enabled);
                    }
                    break;
                }
            }
            uint32_t generation = state->generation;
            _empty(state);
            state->resolved_generation = generation;
        }

        node_t resolved(commands_t *commands, node_t pending)
        {
            _commands_t *state = _buffer(commands);
            if (!state || handle_type(pending.handle) != handle_type_t::pending_node || state->resolved_generation == 0 || handle_generation(pending.handle) != state->resolved_generation)
            {
                return {};
            }
            uint32_t index = handle_index(pending.handle);
            return index < state->resolved.length ? state->resolved.data[index] : node_t{};
        }
    } // namespace nodes
} // namespace pyco
