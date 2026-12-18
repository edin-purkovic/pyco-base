// pyco_base/src/diagram/graph.cpp - the diagram as a value: its state on first
// use, the ids and their map, the interned names, the reads, the selection, the version, where
// a port stands, and the door a graph is restored through from any format.

#include "internal.h"
#include <stdlib.h>

namespace pyco
{
    namespace diagram
    {
        // ---- the state ------------------------------------------------------------------------

        static void _adjacency_clear(_graph_t *state, map_t<uint64_t, _ids_t> *map)
        {
            for (uint32_t slot = 0; map_next(map, &slot); slot++)
            {
                if (map->values[slot].capacity)
                {
                    free(state->allocator, map->values[slot].spill, (size_t)map->values[slot].capacity * sizeof(uint64_t));
                }
            }
            map_clear(map);
        }

        static void _tails_clear(_graph_t *state)
        {
            for (uint32_t kind = 0; kind < 4; kind++)
            {
                state->tail_from[kind] = _NO_TAIL;
                state->top[kind] = 0;
            }
        }

        _graph_t *_graph_state(graph_t *graph)
        {
            if (!graph->_state)
            {
                allocator_t *allocator = graph->allocator ? graph->allocator : allocator_default();
                graph->allocator = allocator;
                _graph_t *state = allocate_struct<_graph_t>(allocator);
                state->allocator = allocator;
                state->next = 1;
                list_init(&state->nodes, allocator);
                list_init(&state->ports, allocator);
                list_init(&state->joints, allocator);
                list_init(&state->wires, allocator);
                map_init(&state->ids, allocator);
                map_init(&state->wires_at, allocator);
                map_init(&state->ports_at, allocator);
                map_init(&state->members_at, allocator);
                _tails_clear(state);
                list_init(&state->names, allocator);
                map_init(&state->name_index, allocator);
                list_init(&state->selection, allocator);
                graph->_state = state;
            }
            return graph->_state;
        }

        void _graph_reset(_graph_t *state, bool keep_names)
        {
            list_clear(&state->nodes);
            list_clear(&state->ports);
            list_clear(&state->joints);
            list_clear(&state->wires);
            map_clear(&state->ids);
            _adjacency_clear(state, &state->wires_at);
            _adjacency_clear(state, &state->ports_at);
            _adjacency_clear(state, &state->members_at);
            state->holes = 0;
            _tails_clear(state);
            list_clear(&state->selection);
            state->active = 0;
            if (!keep_names)
            {
                for (uint32_t index = 0; index < state->names.length; index++)
                {
                    free(state->allocator, state->names.data[index], strlen(state->names.data[index]) + 1);
                }
                list_clear(&state->names);
                map_clear(&state->name_index);
            }
        }

        void graph_free(graph_t *graph)
        {
            _graph_t *state = graph->_state;
            if (!state)
            {
                return;
            }
            _graph_reset(state, false);
            list_free(&state->nodes);
            list_free(&state->ports);
            list_free(&state->joints);
            list_free(&state->wires);
            map_free(&state->ids);
            map_free(&state->wires_at);
            map_free(&state->ports_at);
            map_free(&state->members_at);
            list_free(&state->names);
            map_free(&state->name_index);
            list_free(&state->selection);
            allocator_t *allocator = state->allocator;
            free(allocator, state, sizeof(_graph_t));
            graph->_state = nullptr;
        }

        void graph_clear(graph_t *graph)
        {
            _graph_t *state = graph->_state;
            if (!state)
            {
                return;
            }
            _graph_reset(state, true);
            state->version++;
        }

        uint64_t version(const graph_t &graph) { return graph._state ? graph._state->version : 0; }

        // ---- the interned names ----------------------------------------------------------------

        const char *_intern(_graph_t *state, const char *text)
        {
            if (!text || !text[0])
            {
                return nullptr;
            }
            size_t length = strlen(text);
            uint64_t key = hash_text(text, length);
            // A clash of two names on one hash probes on, the probe folded into the key: the
            // table holds every name it was ever handed, so a clash is answered and never lost.
            for (uint64_t probe = 0;; probe++)
            {
                uint64_t slot = probe ? hash_combine(key, probe) : key;
                const uint32_t *index = map_get(&state->name_index, slot);
                if (!index)
                {
                    char *copy = (char *)allocate(state->allocator, length + 1, 1);
                    memcpy(copy, text, length + 1);
                    map_set(&state->name_index, slot, state->names.length);
                    list_push(&state->names, copy);
                    return copy;
                }
                if (strcmp(state->names.data[*index], text) == 0)
                {
                    return state->names.data[*index];
                }
            }
        }

        // ---- ids -------------------------------------------------------------------------------

        const _locator_t *_locate(const _graph_t *state, uint64_t id) { return state && id ? map_get(&state->ids, id) : nullptr; }

        node_description_t *_node(_graph_t *state, uint64_t id)
        {
            const _locator_t *at = _locate(state, id);
            return at && at->element == element_t::node ? &state->nodes.data[at->index] : nullptr;
        }
        port_description_t *_port(_graph_t *state, uint64_t id)
        {
            const _locator_t *at = _locate(state, id);
            return at && at->element == element_t::port ? &state->ports.data[at->index] : nullptr;
        }
        joint_description_t *_joint(_graph_t *state, uint64_t id)
        {
            const _locator_t *at = _locate(state, id);
            return at && at->element == element_t::joint ? &state->joints.data[at->index] : nullptr;
        }
        wire_description_t *_wire(_graph_t *state, uint64_t id)
        {
            const _locator_t *at = _locate(state, id);
            return at && at->element == element_t::wire ? &state->wires.data[at->index] : nullptr;
        }
        const node_description_t *_node(const _graph_t *state, uint64_t id) { return _node((_graph_t *)state, id); }
        const port_description_t *_port(const _graph_t *state, uint64_t id) { return _port((_graph_t *)state, id); }
        const joint_description_t *_joint(const _graph_t *state, uint64_t id) { return _joint((_graph_t *)state, id); }
        const wire_description_t *_wire(const _graph_t *state, uint64_t id) { return _wire((_graph_t *)state, id); }

        element_t element(const graph_t &graph, uint64_t id)
        {
            const _locator_t *at = _locate(graph._state, id);
            return at ? at->element : element_t::none;
        }

        // ---- the adjacency --------------------------------------------------------------------

        static uint32_t _ids_lower(const _ids_t *ids, uint64_t id)
        {
            const uint64_t *data = _ids_data(ids);
            uint32_t low = 0;
            uint32_t high = ids->count;
            while (low < high)
            {
                uint32_t middle = low + (high - low) / 2;
                if (data[middle] < id)
                {
                    low = middle + 1;
                }
                else
                {
                    high = middle;
                }
            }
            return low;
        }

        // `id` into the set standing at `key` (0: nothing stands at none).
        static void _link(_graph_t *state, map_t<uint64_t, _ids_t> *map, uint64_t key, uint64_t id)
        {
            if (!key)
            {
                return;
            }
            _ids_t *ids = map_get(map, key);
            if (!ids)
            {
                ids = map_set(map, key, _ids_t{});
            }
            uint32_t room = ids->capacity ? ids->capacity : PYCO_COUNT_OF(ids->held);
            if (ids->count == room)
            {
                uint32_t capacity = room * 2;
                uint64_t *spill = (uint64_t *)allocate(state->allocator, (size_t)capacity * sizeof(uint64_t), alignof(uint64_t));
                memcpy(spill, _ids_data(ids), (size_t)ids->count * sizeof(uint64_t));
                if (ids->capacity)
                {
                    free(state->allocator, ids->spill, (size_t)ids->capacity * sizeof(uint64_t));
                }
                ids->spill = spill;
                ids->capacity = capacity;
            }
            uint64_t *data = ids->capacity ? ids->spill : ids->held;
            uint32_t at = _ids_lower(ids, id);
            memmove(&data[at + 1], &data[at], (size_t)(ids->count - at) * sizeof(uint64_t));
            data[at] = id;
            ids->count++;
        }

        static void _unlink(_graph_t *state, map_t<uint64_t, _ids_t> *map, uint64_t key, uint64_t id)
        {
            _ids_t *ids = key ? map_get(map, key) : nullptr;
            if (!ids)
            {
                return;
            }
            uint64_t *data = ids->capacity ? ids->spill : ids->held;
            uint32_t at = _ids_lower(ids, id);
            if (at == ids->count || data[at] != id)
            {
                return;
            }
            memmove(&data[at], &data[at + 1], (size_t)(ids->count - at - 1) * sizeof(uint64_t));
            ids->count--;
            if (!ids->count)
            {
                if (ids->capacity)
                {
                    free(state->allocator, ids->spill, (size_t)ids->capacity * sizeof(uint64_t));
                }
                map_remove(map, key);
            }
        }

        const _ids_t *_wires_at(const _graph_t *state, uint64_t endpoint) { return state && endpoint ? map_get(&state->wires_at, endpoint) : nullptr; }
        const _ids_t *_ports_at(const _graph_t *state, uint64_t node) { return state && node ? map_get(&state->ports_at, node) : nullptr; }
        const _ids_t *_members_at(const _graph_t *state, uint64_t frame) { return state && frame ? map_get(&state->members_at, frame) : nullptr; }

        // ---- the one path a record goes in, out and changes by ---------------------------------

        // A record at the end of its list: in place where its id is the greatest put in since the
        // list settled, which every fresh id is; out of place - an undone removal - otherwise, and
        // merged into its place as the list settles.
        template <typename T>
        static void _append(_graph_t *state, list_t<T> *list, element_t element, const T &record)
        {
            uint32_t kind = (uint32_t)element - 1;
            if (record.id < state->top[kind])
            {
                if (state->tail_from[kind] == _NO_TAIL)
                {
                    state->tail_from[kind] = list->length;
                }
            }
            else
            {
                state->top[kind] = record.id;
            }
            list_push(list, record);
            map_set(&state->ids, record.id, _locator_t{element, list->length - 1});
        }

        void _insert_node(_graph_t *state, const node_description_t &record)
        {
            _append(state, &state->nodes, element_t::node, record);
            _link(state, &state->members_at, record.frame.id, record.id);
        }
        void _insert_port(_graph_t *state, const port_description_t &record)
        {
            _append(state, &state->ports, element_t::port, record);
            _link(state, &state->ports_at, record.node.id, record.id);
        }
        void _insert_joint(_graph_t *state, const joint_description_t &record)
        {
            _append(state, &state->joints, element_t::joint, record);
            _link(state, &state->members_at, record.frame.id, record.id);
        }
        void _insert_wire(_graph_t *state, const wire_description_t &record)
        {
            _append(state, &state->wires, element_t::wire, record);
            _link(state, &state->wires_at, record.from.id, record.id);
            _link(state, &state->wires_at, record.to.id, record.id);
        }

        void _replace_node(_graph_t *state, node_description_t *record, const node_description_t &after)
        {
            if (record->frame.id != after.frame.id)
            {
                _unlink(state, &state->members_at, record->frame.id, record->id);
                _link(state, &state->members_at, after.frame.id, record->id);
            }
            *record = after;
        }
        void _replace_port(_graph_t *state, port_description_t *record, const port_description_t &after)
        {
            if (record->node.id != after.node.id)
            {
                _unlink(state, &state->ports_at, record->node.id, record->id);
                _link(state, &state->ports_at, after.node.id, record->id);
            }
            *record = after;
        }
        void _replace_joint(_graph_t *state, joint_description_t *record, const joint_description_t &after)
        {
            if (record->frame.id != after.frame.id)
            {
                _unlink(state, &state->members_at, record->frame.id, record->id);
                _link(state, &state->members_at, after.frame.id, record->id);
            }
            *record = after;
        }
        void _replace_wire(_graph_t *state, wire_description_t *record, const wire_description_t &after)
        {
            if (record->from.id != after.from.id || record->to.id != after.to.id)
            {
                _unlink(state, &state->wires_at, record->from.id, record->id);
                _unlink(state, &state->wires_at, record->to.id, record->id);
                _link(state, &state->wires_at, after.from.id, record->id);
                _link(state, &state->wires_at, after.to.id, record->id);
            }
            *record = after;
        }

        void _hole(_graph_t *state, uint64_t id)
        {
            const _locator_t *at = _locate(state, id);
            if (!at)
            {
                return;
            }
            switch (at->element)
            {
            case element_t::node:
            {
                node_description_t *record = &state->nodes.data[at->index];
                _unlink(state, &state->members_at, record->frame.id, id);
                record->id = 0;
                break;
            }
            case element_t::port:
            {
                port_description_t *record = &state->ports.data[at->index];
                _unlink(state, &state->ports_at, record->node.id, id);
                record->id = 0;
                break;
            }
            case element_t::joint:
            {
                joint_description_t *record = &state->joints.data[at->index];
                _unlink(state, &state->members_at, record->frame.id, id);
                record->id = 0;
                break;
            }
            case element_t::wire:
            {
                wire_description_t *record = &state->wires.data[at->index];
                _unlink(state, &state->wires_at, record->from.id, id);
                _unlink(state, &state->wires_at, record->to.id, id);
                record->id = 0;
                break;
            }
            case element_t::none:
                break;
            }
            map_remove(&state->ids, id);
            state->holes++;
        }

        template <typename T>
        static int _record_ascending(const void *first, const void *second)
        {
            uint64_t a = ((const T *)first)->id;
            uint64_t b = ((const T *)second)->id;
            return a < b ? -1 : (a > b ? 1 : 0);
        }

        // One list settled: its holes closed in one pass keeping the order, what went in out of place
        // sorted and merged into its place from the back, and the map following every record from
        // the first that moved - so one record put back costs what lies after its place, and many put
        // back cost one sort of them and one pass.
        template <typename T>
        static void _settle(_graph_t *state, list_t<T> *list, element_t element)
        {
            uint32_t kind = (uint32_t)element - 1;
            uint32_t tail = state->tail_from[kind] == _NO_TAIL ? list->length : state->tail_from[kind];
            uint32_t moved = list->length;
            uint32_t kept = 0;
            uint32_t kept_tail = 0;
            for (uint32_t index = 0; index < list->length; index++)
            {
                if (index == tail)
                {
                    kept_tail = kept;
                }
                if (!list->data[index].id)
                {
                    continue;
                }
                if (kept != index)
                {
                    list->data[kept] = list->data[index];
                    moved = moved < kept ? moved : kept;
                }
                kept++;
            }
            if (tail >= list->length)
            {
                kept_tail = kept;
            }
            list->length = kept;
            if (kept_tail < kept)
            {
                uint32_t out_of_place = kept - kept_tail;
                qsort(&list->data[kept_tail], out_of_place, sizeof(T), _record_ascending<T>);
                T *buffer = allocate_array<T>(state->allocator, out_of_place);
                memcpy((void *)buffer, (const void *)&list->data[kept_tail], (size_t)out_of_place * sizeof(T));
                uint32_t prefix = kept_tail; // the records in place, still to merge, below this
                uint32_t rest = out_of_place;
                uint32_t written = kept;
                while (rest)
                {
                    if (prefix && list->data[prefix - 1].id > buffer[rest - 1].id)
                    {
                        list->data[--written] = list->data[--prefix];
                    }
                    else
                    {
                        list->data[--written] = buffer[--rest];
                    }
                }
                moved = moved < prefix ? moved : prefix;
                free(state->allocator, buffer, (size_t)out_of_place * sizeof(T));
            }
            for (uint32_t index = moved; index < kept; index++)
            {
                map_set(&state->ids, list->data[index].id, _locator_t{element, index});
            }
            state->tail_from[kind] = _NO_TAIL;
            state->top[kind] = kept ? list->data[kept - 1].id : 0;
        }

        static bool _unsettled(const _graph_t *state)
        {
            for (uint32_t kind = 0; kind < 4; kind++)
            {
                if (state->tail_from[kind] != _NO_TAIL)
                {
                    return true;
                }
            }
            return state->holes != 0;
        }

        void _graph_settle(_graph_t *state)
        {
            if (!state || !_unsettled(state))
            {
                return;
            }
            bool removed = state->holes != 0;
            _settle(state, &state->nodes, element_t::node);
            _settle(state, &state->ports, element_t::port);
            _settle(state, &state->joints, element_t::joint);
            _settle(state, &state->wires, element_t::wire);
            state->holes = 0;
            if (removed)
            {
                // the ids taken out dropped from the selection in the same pass, and an active they name
                uint32_t kept = 0;
                for (uint32_t index = 0; index < state->selection.length; index++)
                {
                    if (_locate(state, state->selection.data[index]))
                    {
                        state->selection.data[kept++] = state->selection.data[index];
                    }
                }
                state->selection.length = kept;
                if (state->active && !_locate(state, state->active))
                {
                    state->active = 0;
                }
            }
        }

        // ---- reads ---------------------------------------------------------------------------

        bool describe(const graph_t &graph, node_t node, node_description_t *out)
        {
            const node_description_t *record = _node(graph._state, node.id);
            if (record)
            {
                *out = *record;
            }
            return record != nullptr;
        }
        bool describe(const graph_t &graph, port_t port, port_description_t *out)
        {
            const port_description_t *record = _port(graph._state, port.id);
            if (record)
            {
                *out = *record;
            }
            return record != nullptr;
        }
        bool describe(const graph_t &graph, joint_t joint, joint_description_t *out)
        {
            const joint_description_t *record = _joint(graph._state, joint.id);
            if (record)
            {
                *out = *record;
            }
            return record != nullptr;
        }
        bool describe(const graph_t &graph, wire_t wire, wire_description_t *out)
        {
            const wire_description_t *record = _wire(graph._state, wire.id);
            if (record)
            {
                *out = *record;
            }
            return record != nullptr;
        }

        const node_description_t *node_list(const graph_t &graph, uint32_t *count)
        {
            *count = graph._state ? graph._state->nodes.length : 0;
            return *count ? graph._state->nodes.data : nullptr;
        }
        const port_description_t *port_list(const graph_t &graph, uint32_t *count)
        {
            *count = graph._state ? graph._state->ports.length : 0;
            return *count ? graph._state->ports.data : nullptr;
        }
        const joint_description_t *joint_list(const graph_t &graph, uint32_t *count)
        {
            *count = graph._state ? graph._state->joints.length : 0;
            return *count ? graph._state->joints.data : nullptr;
        }
        const wire_description_t *wire_list(const graph_t &graph, uint32_t *count)
        {
            *count = graph._state ? graph._state->wires.length : 0;
            return *count ? graph._state->wires.data : nullptr;
        }

        // ---- a graph in any format ---------------------------------------------

        uint64_t next_id(const graph_t &graph) { return graph._state ? graph._state->next : 1; }

        graph_records_t graph_records(const graph_t &graph)
        {
            graph_records_t records = {};
            records.next = next_id(graph);
            records.nodes = node_list(graph, &records.node_count);
            records.ports = port_list(graph, &records.port_count);
            records.joints = joint_list(graph, &records.joint_count);
            records.wires = wire_list(graph, &records.wire_count);
            return records;
        }

        const char *_element_words(element_t element)
        {
            switch (element)
            {
            case element_t::none:
                return "record";
            case element_t::node:
                return "node";
            case element_t::port:
                return "port";
            case element_t::joint:
                return "joint";
            case element_t::wire:
                return "wire";
            }
            return "record";
        }

        // A record given, by its id and its place in the span: what the door sorts, so that the records
        // go in in id order and a refusal names the place it was given at - the caller's spans never touched.
        struct _order_t
        {
            uint64_t id;
            uint32_t index;
        };

        static int _order_ascending(const void *first, const void *second)
        {
            const _order_t *a = (const _order_t *)first;
            const _order_t *b = (const _order_t *)second;
            if (a->id != b->id)
            {
                return a->id < b->id ? -1 : 1;
            }
            return a->index < b->index ? -1 : (a->index > b->index ? 1 : 0);
        }

        template <typename T>
        static void _order(const T *records, uint32_t count, list_t<_order_t> *out)
        {
            for (uint32_t index = 0; index < count; index++)
            {
                list_push(out, _order_t{records[index].id, index});
            }
            if (out->length > 1)
            {
                qsort(out->data, out->length, sizeof(_order_t), _order_ascending);
            }
        }

        // What the door asks of an id before the one rule: given, new to the graph, and under the counter -
        // where the counter was given; one read from the records stands past every id but the last, which
        // the rule refuses.
        static _refusal_t _fresh(const _graph_t *state, uint64_t id, bool counted)
        {
            if (!id)
            {
                return _refusal_t::id_zero;
            }
            if (counted && id >= state->next)
            {
                return _refusal_t::id_past_next;
            }
            if (_locate(state, id))
            {
                return _refusal_t::id_twice;
            }
            return _refusal_t::none;
        }

        // Every record into the scratch value a kind at a time, each asked the one rule against what stands
        // before it: the nodes all in first and then asked, since a member may stand before its frame;
        // then the ports, the joints and the wires, each asked before it goes in.
        static _refusal_at_t _build(_graph_t *state, const graph_records_t &records, bool counted, const list_t<_order_t> *orders)
        {
            const list_t<_order_t> &nodes = orders[0];
            const list_t<_order_t> &ports = orders[1];
            const list_t<_order_t> &joints = orders[2];
            const list_t<_order_t> &wires = orders[3];
            for (uint32_t at = 0; at < nodes.length; at++)
            {
                _refusal_t refusal = _fresh(state, nodes.data[at].id, counted);
                if (refusal != _refusal_t::none)
                {
                    return {element_t::node, nodes.data[at].index, refusal};
                }
                _insert_node(state, records.nodes[nodes.data[at].index]);
            }
            for (uint32_t at = 0; at < nodes.length; at++)
            {
                _refusal_t refusal = _record_refusal(state, element_t::node, _flat(records.nodes[nodes.data[at].index]));
                if (refusal != _refusal_t::none)
                {
                    return {element_t::node, nodes.data[at].index, refusal};
                }
            }
            for (uint32_t at = 0; at < ports.length; at++)
            {
                const port_description_t &given = records.ports[ports.data[at].index];
                _refusal_t refusal = _fresh(state, given.id, counted);
                refusal = refusal != _refusal_t::none ? refusal : _record_refusal(state, element_t::port, _flat(given));
                if (refusal != _refusal_t::none)
                {
                    return {element_t::port, ports.data[at].index, refusal};
                }
                port_description_t record = given;
                record.name = _intern(state, given.name);
                record.kind = _intern(state, given.kind);
                _insert_port(state, record);
            }
            for (uint32_t at = 0; at < joints.length; at++)
            {
                const joint_description_t &given = records.joints[joints.data[at].index];
                _refusal_t refusal = _fresh(state, given.id, counted);
                refusal = refusal != _refusal_t::none ? refusal : _record_refusal(state, element_t::joint, _flat(given));
                if (refusal != _refusal_t::none)
                {
                    return {element_t::joint, joints.data[at].index, refusal};
                }
                _insert_joint(state, given);
            }
            for (uint32_t at = 0; at < wires.length; at++)
            {
                const wire_description_t &given = records.wires[wires.data[at].index];
                _refusal_t refusal = _fresh(state, given.id, counted);
                refusal = refusal != _refusal_t::none ? refusal : _record_refusal(state, element_t::wire, _flat(given));
                if (refusal != _refusal_t::none)
                {
                    return {element_t::wire, wires.data[at].index, refusal};
                }
                _insert_wire(state, given);
            }
            return {element_t::none, 0, _refusal_t::none};
        }

        template <typename T>
        static uint64_t _highest(const T *records, uint32_t count, uint64_t highest)
        {
            for (uint32_t index = 0; index < count; index++)
            {
                highest = maximum(highest, records[index].id);
            }
            return highest;
        }

        _refusal_at_t _graph_restore(const graph_records_t &records, graph_t *graph)
        {
            allocator_t *allocator = graph->allocator ? graph->allocator : allocator_default();
            graph_t scratch = {allocator, nullptr};
            _graph_t *state = _graph_state(&scratch);
            bool counted = records.next != 0;
            if (counted)
            {
                state->next = records.next;
            }
            else
            {
                // just past the highest id given; the last there is stands for itself, refused by the rule
                uint64_t highest = _highest(records.nodes, records.node_count, 0);
                highest = _highest(records.ports, records.port_count, highest);
                highest = _highest(records.joints, records.joint_count, highest);
                highest = _highest(records.wires, records.wire_count, highest);
                state->next = highest < UINT64_MAX ? highest + 1 : UINT64_MAX;
            }
            list_t<_order_t> orders[4] = {};
            for (uint32_t kind = 0; kind < 4; kind++)
            {
                list_init(&orders[kind], allocator);
            }
            _order(records.nodes, records.node_count, &orders[0]);
            _order(records.ports, records.port_count, &orders[1]);
            _order(records.joints, records.joint_count, &orders[2]);
            _order(records.wires, records.wire_count, &orders[3]);
            _refusal_at_t at = _build(state, records, counted, orders);
            for (uint32_t kind = 0; kind < 4; kind++)
            {
                list_free(&orders[kind]);
            }
            if (at.refusal != _refusal_t::none)
            {
                graph_free(&scratch);
                return at;
            }
            if (graph->_state)
            {
                // the caller's state kept, as copy() keeps it: an alias stays one, an event's name stays alive
                _graph_assign(graph, state);
                graph_free(&scratch);
            }
            else
            {
                graph->allocator = allocator;
                graph->_state = state;
                state->version = 1; // as an edit moves the version of a graph that had none
            }
            return at;
        }

        bool graph_restore(const graph_records_t &records, graph_t *graph)
        {
            _refusal_at_t at = _graph_restore(records, graph);
            if (at.refusal == _refusal_t::none)
            {
                return true;
            }
            uint64_t id = 0;
            switch (at.element)
            {
            case element_t::none:
                break;
            case element_t::node:
                id = records.nodes[at.index].id;
                break;
            case element_t::port:
                id = records.ports[at.index].id;
                break;
            case element_t::joint:
                id = records.joints[at.index].id;
                break;
            case element_t::wire:
                id = records.wires[at.index].id;
                break;
            }
            set_error("diagram: %s %llu: %s", _element_words(at.element), (unsigned long long)id, _refusal_words(at.refusal));
            return false;
        }

        port_t port(const graph_t &graph, node_t node, const char *name)
        {
            const _ids_t *ports = _ports_at(graph._state, node.id);
            if (!ports || !name)
            {
                return {};
            }
            const uint64_t *ids = _ids_data(ports);
            for (uint32_t at = 0; at < ports->count; at++)
            {
                if (strcmp(_port(graph._state, ids[at])->name, name) == 0)
                {
                    return {ids[at]};
                }
            }
            return {};
        }

        void ports_of(const graph_t &graph, node_t node, list_t<port_t> *out)
        {
            const _ids_t *ports = _ports_at(graph._state, node.id);
            for (uint32_t at = 0; ports && at < ports->count; at++)
            {
                list_push(out, port_t{_ids_data(ports)[at]});
            }
        }

        void wires_of(const graph_t &graph, endpoint_t endpoint, list_t<wire_t> *out)
        {
            const _ids_t *wires = _wires_at(graph._state, endpoint.id);
            for (uint32_t at = 0; wires && at < wires->count; at++)
            {
                list_push(out, wire_t{_ids_data(wires)[at]});
            }
        }

        uint32_t wire_count(const graph_t &graph, endpoint_t endpoint)
        {
            const _ids_t *wires = _wires_at(graph._state, endpoint.id);
            return wires ? wires->count : 0;
        }

        // ---- where a port stands ---------------------------------------------------------------

        bool place(const graph_t &graph, port_t port, flow_t flow, port_place_t *out)
        {
            const port_description_t *record = _port(graph._state, port.id);
            const node_description_t *node = record ? _node(graph._state, record->node.id) : nullptr;
            if (!node)
            {
                return false;
            }
            // the app's offset where it placed the port, the view's where the view does
            *out = place(*node, *record, flow, (float64_t)(record->placement == placement_t::at ? record->offset : record->written_offset));
            return true;
        }

        port_place_t place(const node_description_t &node_record, const port_description_t &port, flow_t flow, float64_t offset)
        {
            const node_description_t *node = &node_record;
            const port_description_t *record = &port;
            side_t side = record->side;
            if (side == side_t::automatic)
            {
                bool trailing = record->direction == direction_t::out;
                side = flow == flow_t::down ? (trailing ? side_t::bottom : side_t::top) : (trailing ? side_t::right : side_t::left);
            }
            // The footprint's extents unturned: its own, swapped under a quarter turn or three.
            uint32_t turns = (uint32_t)node->turn & 3u;
            float64_t width = turns & 1u ? (float64_t)node->height : (float64_t)node->width;
            float64_t height = turns & 1u ? (float64_t)node->width : (float64_t)node->height;
            // The place on the unturned node, from its top-left corner: on its side, or where the side's
            // offset line meets its outline.
            route_point_t at = _outline_meet(node->outline, width, height, side, offset);
            float64_t u = at.x;
            float64_t v = at.y;
            // Mirrored across the vertical axis first, then turned clockwise a quarter at a time - the
            // point by the mapping an outline's points take, the side with it.
            if (node->mirror)
            {
                side = side == side_t::left ? side_t::right : (side == side_t::right ? side_t::left : side);
            }
            for (uint32_t turn = 0; turn < turns; turn++)
            {
                side = side == side_t::left ? side_t::top : side == side_t::top ? side_t::right
                                                        : side == side_t::right ? side_t::bottom
                                                                                : side_t::left;
            }
            _map_unturned(turns, node->mirror, width, height, &u, &v);
            return {side, node->x + u, node->y + v};
        }

        void _map_unturned(uint32_t turns, bool mirror, float64_t width, float64_t height, float64_t *u, float64_t *v)
        {
            if (mirror)
            {
                *u = width - *u;
            }
            // a point (u, v) in a box w x h goes to (h - v, u) in the box h x w
            for (uint32_t turn = 0; turn < turns; turn++)
            {
                float64_t turned_u = height - *v;
                float64_t turned_v = *u;
                *u = turned_u;
                *v = turned_v;
                float64_t extent = width;
                width = height;
                height = extent;
            }
        }

        void _map_back(uint32_t turns, bool mirror, float64_t width, float64_t height, float64_t *u, float64_t *v)
        {
            // each turn taken back, the last first: (u, v) in the box h x w came from (v, h - u) in w x h,
            // h being the unturned height before an even turn and the width before an odd one
            for (uint32_t turn = turns; turn > 0; turn--)
            {
                float64_t before = (turn - 1) % 2 == 0 ? height : width;
                float64_t before_u = *v;
                float64_t before_v = before - *u;
                *u = before_u;
                *v = before_v;
            }
            if (mirror)
            {
                *u = width - *u;
            }
        }

        // ---- the selection ---------------------------------------------------------------------

        static bool _selectable(const _graph_t *state, uint64_t id)
        {
            const _locator_t *at = _locate(state, id);
            return at && (at->element == element_t::node || at->element == element_t::joint || at->element == element_t::wire);
        }

        static uint32_t _selection_at(const _graph_t *state, uint64_t id)
        {
            uint32_t low = 0;
            uint32_t high = state->selection.length;
            while (low < high)
            {
                uint32_t middle = low + (high - low) / 2;
                if (state->selection.data[middle] < id)
                {
                    low = middle + 1;
                }
                else
                {
                    high = middle;
                }
            }
            return low;
        }

        void select(graph_t *graph, const uint64_t *ids, uint32_t count)
        {
            _graph_t *state = graph->_state;
            if (!state)
            {
                return;
            }
            for (uint32_t index = 0; index < count; index++)
            {
                uint64_t id = ids[index];
                if (!_selectable(state, id))
                {
                    continue;
                }
                uint32_t at = _selection_at(state, id);
                if (at < state->selection.length && state->selection.data[at] == id)
                {
                    continue;
                }
                list_push(&state->selection, id);
                memmove(&state->selection.data[at + 1], &state->selection.data[at], (size_t)(state->selection.length - 1 - at) * sizeof(uint64_t));
                state->selection.data[at] = id;
            }
        }

        void deselect(graph_t *graph, const uint64_t *ids, uint32_t count)
        {
            _graph_t *state = graph->_state;
            if (!state)
            {
                return;
            }
            for (uint32_t index = 0; index < count; index++)
            {
                uint32_t at = _selection_at(state, ids[index]);
                if (at < state->selection.length && state->selection.data[at] == ids[index])
                {
                    list_remove_ordered(&state->selection, at);
                }
            }
        }

        void clear_selection(graph_t *graph)
        {
            if (graph->_state)
            {
                list_clear(&graph->_state->selection);
                graph->_state->active = 0;
            }
        }

        bool set_active(graph_t *graph, uint64_t id)
        {
            if (id && !_selectable(graph->_state, id))
            {
                return false;
            }
            if (graph->_state)
            {
                graph->_state->active = id;
            }
            return true;
        }

        const uint64_t *selection(const graph_t &graph, uint32_t *count)
        {
            *count = graph._state ? graph._state->selection.length : 0;
            return *count ? graph._state->selection.data : nullptr;
        }

        bool selected(const graph_t &graph, uint64_t id)
        {
            const _graph_t *state = graph._state;
            if (!state || !id)
            {
                return false;
            }
            uint32_t at = _selection_at(state, id);
            return at < state->selection.length && state->selection.data[at] == id;
        }

        uint64_t active(const graph_t &graph) { return graph._state ? graph._state->active : 0; }
    } // namespace diagram
} // namespace pyco
