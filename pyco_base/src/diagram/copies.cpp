// pyco_base/src/diagram/copies.cpp - a diagram copied whole, a part of one taken out, and a part put
// into another with every id minted fresh: undo by copy, the clipboard, paste.

#include "internal.h"
#include <math.h>

namespace pyco
{
    namespace diagram
    {
        // The records of `from` appended onto `to` as they are - ids kept - the names re-interned in
        // `to`'s table. `keep` says which ids come; null takes every record.
        static void _append_records(_graph_t *to, const _graph_t *from, const map_t<uint64_t, bool> *keep)
        {
            for (uint32_t index = 0; index < from->nodes.length; index++)
            {
                node_description_t record = from->nodes.data[index];
                if (!keep || map_has(keep, record.id))
                {
                    if (keep && record.frame.id && !map_has(keep, record.frame.id))
                    {
                        record.frame = {}; // a member whose frame is not inside leaves it
                    }
                    _insert_node(to, record);
                }
            }
            for (uint32_t index = 0; index < from->ports.length; index++)
            {
                port_description_t record = from->ports.data[index];
                if (!keep || map_has(keep, record.id))
                {
                    record.name = _intern(to, record.name);
                    record.kind = _intern(to, record.kind);
                    _insert_port(to, record);
                }
            }
            for (uint32_t index = 0; index < from->joints.length; index++)
            {
                joint_description_t record = from->joints.data[index];
                if (!keep || map_has(keep, record.id))
                {
                    if (keep && record.frame.id && !map_has(keep, record.frame.id))
                    {
                        record.frame = {};
                    }
                    _insert_joint(to, record);
                }
            }
            for (uint32_t index = 0; index < from->wires.length; index++)
            {
                const wire_description_t &record = from->wires.data[index];
                if (!keep || map_has(keep, record.id))
                {
                    _insert_wire(to, record);
                }
            }
        }

        void _graph_assign(graph_t *to, const _graph_t *from)
        {
            _graph_t *state = _graph_state(to);
            _graph_reset(state, true);
            if (from)
            {
                _append_records(state, from, nullptr);
                state->next = from->next;
                for (uint32_t index = 0; index < from->selection.length; index++)
                {
                    list_push(&state->selection, from->selection.data[index]);
                }
                state->active = from->active;
            }
            else
            {
                state->next = 1;
            }
            state->version++;
        }

        void copy(const graph_t &from, graph_t *to)
        {
            if (from._state && from._state == to->_state)
            {
                return;
            }
            if (!from._state && !to->_state)
            {
                return; // nothing onto nothing: both answer nothing already
            }
            _graph_assign(to, from._state);
        }

        void extract(const graph_t &from, const uint64_t *ids, uint32_t count, graph_t *to)
        {
            if (from._state && from._state == to->_state)
            {
                return;
            }
            _graph_t *state = _graph_state(to);
            _graph_reset(state, true);
            state->version++;
            const _graph_t *source = from._state;
            if (!source)
            {
                state->next = 1;
                return;
            }
            state->next = source->next;
            map_t<uint64_t, bool> keep = {};
            map_init(&keep, state->allocator);
            for (uint32_t index = 0; index < count; index++)
            {
                const _locator_t *at = _locate(source, ids[index]);
                if (at && (at->element == element_t::node || at->element == element_t::joint))
                {
                    map_set(&keep, ids[index], true);
                }
            }
            // every port of a node inside, then every wire whose two ends are
            for (uint32_t index = 0; index < source->ports.length; index++)
            {
                const port_description_t &port = source->ports.data[index];
                if (map_has(&keep, port.node.id))
                {
                    map_set(&keep, port.id, true);
                }
            }
            for (uint32_t index = 0; index < source->wires.length; index++)
            {
                const wire_description_t &wire = source->wires.data[index];
                if (map_has(&keep, wire.from.id) && map_has(&keep, wire.to.id))
                {
                    map_set(&keep, wire.id, true);
                }
            }
            _append_records(state, source, &keep);
            map_free(&keep);
        }

        void merge(graph_t *into, const graph_t &from, float64_t dx, float64_t dy, map_t<uint64_t, uint64_t> *map, list_t<edit_t> *edits)
        {
            const _graph_t *given = from._state;
            // refused whole, nothing added, where a place would not be finite or the counter cannot mint every id
            if (!given || !isfinite(dx) || !isfinite(dy) ||
                !_room(into->_state, (uint64_t)given->nodes.length + given->ports.length + given->joints.length + given->wires.length))
            {
                return;
            }
            // A graph merged into itself is read from a copy, its lists growing under the walk.
            graph_t source = {};
            const _graph_t *from_state = from._state;
            if (from._state == into->_state)
            {
                source.allocator = into->allocator;
                copy(from, &source);
                from_state = source._state;
            }
            map_t<uint64_t, uint64_t> local = {};
            map_t<uint64_t, uint64_t> *ids = map;
            if (!ids)
            {
                map_init(&local, from_state->allocator);
                ids = &local;
            }
            // Every record added with its frame left out and minted in id order kind by kind, so each
            // kind keeps its order and each event stands on the ones before it; the frames set after.
            for (uint32_t index = 0; index < from_state->nodes.length; index++)
            {
                node_description_t record = from_state->nodes.data[index];
                record.x += dx;
                record.y += dy;
                record.frame = {};
                node_t added = add_node(into, record, edits);
                map_set(ids, from_state->nodes.data[index].id, added.id);
            }
            for (uint32_t index = 0; index < from_state->ports.length; index++)
            {
                port_description_t record = from_state->ports.data[index];
                record.node = node_t{*map_get(ids, record.node.id)};
                port_t added = add_port(into, record, edits);
                map_set(ids, from_state->ports.data[index].id, added.id);
            }
            for (uint32_t index = 0; index < from_state->joints.length; index++)
            {
                joint_description_t record = from_state->joints.data[index];
                record.x += dx;
                record.y += dy;
                record.frame = {};
                joint_t added = add_joint(into, record, edits);
                map_set(ids, from_state->joints.data[index].id, added.id);
            }
            for (uint32_t index = 0; index < from_state->wires.length; index++)
            {
                const wire_description_t &record = from_state->wires.data[index];
                wire_t added = connect(into, endpoint_t{*map_get(ids, record.from.id)}, endpoint_t{*map_get(ids, record.to.id)}, record.shape, edits);
                map_set(ids, record.id, added.id);
            }
            for (uint32_t index = 0; index < from_state->nodes.length; index++)
            {
                const node_description_t &record = from_state->nodes.data[index];
                if (record.frame.id)
                {
                    uint64_t member = *map_get(ids, record.id);
                    set_frame(into, &member, 1, node_t{*map_get(ids, record.frame.id)}, edits);
                }
            }
            for (uint32_t index = 0; index < from_state->joints.length; index++)
            {
                const joint_description_t &record = from_state->joints.data[index];
                if (record.frame.id)
                {
                    uint64_t member = *map_get(ids, record.id);
                    set_frame(into, &member, 1, node_t{*map_get(ids, record.frame.id)}, edits);
                }
            }
            if (!map)
            {
                map_free(&local);
            }
            graph_free(&source);
        }
    } // namespace diagram
} // namespace pyco
