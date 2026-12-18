// pyco_base/src/diagram/walks.cpp - a net, what a rectangle holds and a run of straight wires:
// questions asked of the value, never stored beside it, so none can drift from it.

#include "internal.h"
#include <stdlib.h>

namespace pyco
{
    namespace diagram
    {
        static int _ascending(const void *first, const void *second)
        {
            uint64_t a = *(const uint64_t *)first;
            uint64_t b = *(const uint64_t *)second;
            return a < b ? -1 : (a > b ? 1 : 0);
        }

        static void _sort_from(list_t<uint64_t> *out, uint32_t start)
        {
            if (out->length - start > 1)
            {
                qsort(out->data + start, out->length - start, sizeof(uint64_t), _ascending);
            }
        }

        void net(const graph_t &graph, uint64_t start, list_t<uint64_t> *out)
        {
            const _graph_t *state = graph._state;
            const _locator_t *at = _locate(state, start);
            if (!at || at->element == element_t::node)
            {
                return;
            }
            // Breadth first over the endpoints through the value's own adjacency - a port's other
            // wires among them, and never a node, which is no vertex here. What the walk keeps is on
            // the graph's allocator and given back before it returns: never the temporary, which a
            // headless tool on the main thread never rewinds and a thread pyco base did not make has
            // none of.
            map_t<uint64_t, bool> seen = {};
            map_init(&seen, state->allocator);
            list_t<uint64_t> queue = {};
            list_init(&queue, state->allocator);
            uint32_t written = out->length;
            if (at->element == element_t::wire)
            {
                const wire_description_t &wire = state->wires.data[at->index];
                list_push(out, wire.id);
                map_set(&seen, wire.id, true);
                list_push(&queue, wire.from.id);
                list_push(&queue, wire.to.id);
                map_set(&seen, wire.from.id, true);
                map_set(&seen, wire.to.id, true);
            }
            else
            {
                list_push(&queue, start);
                map_set(&seen, start, true);
            }
            for (uint32_t taken = 0; taken < queue.length; taken++)
            {
                uint64_t endpoint = queue.data[taken];
                list_push(out, endpoint);
                const _ids_t *wires = _wires_at(state, endpoint);
                for (uint32_t index = 0; wires && index < wires->count; index++)
                {
                    uint64_t id = _ids_data(wires)[index];
                    if (map_has(&seen, id))
                    {
                        continue;
                    }
                    map_set(&seen, id, true);
                    list_push(out, id);
                    const wire_description_t *wire = _wire(state, id);
                    uint64_t other = wire->from.id == endpoint ? wire->to.id : wire->from.id;
                    if (!map_has(&seen, other))
                    {
                        map_set(&seen, other, true);
                        list_push(&queue, other);
                    }
                }
            }
            _sort_from(out, written);
            list_free(&queue);
            map_free(&seen);
        }

        void within(const graph_t &graph, float64_t x, float64_t y, float64_t width, float64_t height, bool wholly, list_t<uint64_t> *out)
        {
            const _graph_t *state = graph._state;
            if (!state)
            {
                return;
            }
            float64_t right = x + width;
            float64_t bottom = y + height;
            uint32_t written = out->length;
            for (uint32_t index = 0; index < state->nodes.length; index++)
            {
                const node_description_t &node = state->nodes.data[index];
                float64_t node_right = node.x + (float64_t)node.width;
                float64_t node_bottom = node.y + (float64_t)node.height;
                bool inside = wholly ? node.x >= x && node.y >= y && node_right <= right && node_bottom <= bottom
                                     : node.x <= right && node_right >= x && node.y <= bottom && node_bottom >= y;
                if (inside)
                {
                    list_push(out, node.id);
                }
            }
            for (uint32_t index = 0; index < state->joints.length; index++)
            {
                const joint_description_t &joint = state->joints.data[index];
                if (joint.x >= x && joint.x <= right && joint.y >= y && joint.y <= bottom)
                {
                    list_push(out, joint.id);
                }
            }
            _sort_from(out, written);
        }

        // ---- runs -----------------------------------------------------------

        bool _bend(const _graph_t *state, uint64_t joint)
        {
            const _ids_t *held = _joint(state, joint) ? _wires_at(state, joint) : nullptr;
            if (!held || held->count != 2)
            {
                return false;
            }
            return _wire(state, _ids_data(held)[0])->shape == shape_t::straight && _wire(state, _ids_data(held)[1])->shape == shape_t::straight;
        }

        // The wire a bend holds other than `wire`.
        static uint64_t _other_wire(const _graph_t *state, uint64_t bend, uint64_t wire)
        {
            const _ids_t *held = _wires_at(state, bend);
            return _ids_data(held)[0] == wire ? _ids_data(held)[1] : _ids_data(held)[0];
        }

        // From `wire` out through its end `endpoint` while that end bends: the run's last wire that way and the end it
        // stops at - false where the walk comes back round to `wire`, a ring.
        static bool _run_reach(const _graph_t *state, uint64_t wire, uint64_t endpoint, uint64_t *last, uint64_t *end)
        {
            uint64_t at = wire;
            while (_bend(state, endpoint))
            {
                uint64_t next = _other_wire(state, endpoint, at);
                if (next == wire)
                {
                    return false;
                }
                const wire_description_t *record = _wire(state, next);
                endpoint = record->from.id == endpoint ? record->to.id : record->from.id;
                at = next;
            }
            *last = at;
            *end = endpoint;
            return true;
        }

        bool _run_walk(const _graph_t *state, uint64_t wire, list_t<uint64_t> *wires, list_t<uint64_t> *stops, run_t *out)
        {
            const wire_description_t *record = state ? _wire(state, wire) : nullptr;
            if (!record || record->shape != shape_t::straight)
            {
                return false;
            }
            uint64_t lasts[2] = {};
            uint64_t ends[2] = {};
            bool open = _run_reach(state, wire, record->from.id, &lasts[0], &ends[0]) && _run_reach(state, wire, record->to.id, &lasts[1], &ends[1]);
            uint64_t first = wire;
            uint64_t from = record->from.id;
            if (open)
            {
                // from the end whose wire has the lower id
                uint32_t side = lasts[1] < lasts[0] ? 1 : 0;
                first = lasts[side];
                from = ends[side];
            }
            else
            {
                // a ring: from its least wire's `from`
                uint64_t at = wire;
                uint64_t endpoint = record->to.id;
                do
                {
                    first = at < first ? at : first;
                    at = _other_wire(state, endpoint, at);
                    const wire_description_t *piece = _wire(state, at);
                    endpoint = piece->from.id == endpoint ? piece->to.id : piece->from.id;
                } while (at != wire);
                from = _wire(state, first)->from.id;
            }
            uint64_t at = first;
            uint64_t endpoint = from;
            if (stops)
            {
                list_push(stops, from);
            }
            for (;;)
            {
                list_push(wires, at);
                const wire_description_t *piece = _wire(state, at);
                endpoint = piece->from.id == endpoint ? piece->to.id : piece->from.id;
                if (stops)
                {
                    list_push(stops, endpoint);
                }
                if (!_bend(state, endpoint) || (!open && endpoint == from))
                {
                    break;
                }
                at = _other_wire(state, endpoint, at);
            }
            *out = {first, endpoint_t{from}, endpoint_t{endpoint}};
            return true;
        }

        bool is_bend(const graph_t &graph, joint_t joint)
        {
            return graph._state && _bend(graph._state, joint.id);
        }

        bool run_of(const graph_t &graph, wire_t wire, list_t<wire_t> *wires, run_t *out)
        {
            const _graph_t *state = graph._state;
            if (!state)
            {
                return false;
            }
            list_t<uint64_t> ids = {};
            list_init(&ids, state->allocator);
            bool found = _run_walk(state, wire.id, &ids, nullptr, out);
            for (uint32_t at = 0; at < ids.length; at++)
            {
                list_push(wires, wire_t{ids.data[at]});
            }
            list_free(&ids);
            return found;
        }
    } // namespace diagram
} // namespace pyco
