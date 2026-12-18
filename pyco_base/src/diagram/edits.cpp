// pyco_base/src/diagram/edits.cpp - every edit of a diagram with the events that undo it, and undo
// and redo. Three rules hold it up: every event stands on the ones before it -
// the invariants hold after each, applied in order and undone in reverse; undo writes back what an
// event changed and nothing else; and an edit that changes nothing tells nothing and moves no
// version.

#include "internal.h"
#include <math.h>
#include <stdlib.h>

namespace pyco
{
    namespace diagram
    {
        // ---- the flat record ---------------------------------------------------------------

        element_description_t _flat(const node_description_t &record)
        {
            element_description_t flat = {};
            flat.id = record.id;
            flat.x = record.x;
            flat.y = record.y;
            flat.width = record.width;
            flat.height = record.height;
            flat.open_width = record.open_width;
            flat.open_height = record.open_height;
            flat.frame = record.frame;
            flat.turn = record.turn;
            flat.mirror = record.mirror;
            flat.outline = record.outline;
            flat.collapsed = record.collapsed;
            flat.is_frame = record.is_frame;
            flat.pinned = record.pinned;
            return flat;
        }
        element_description_t _flat(const port_description_t &record)
        {
            element_description_t flat = {};
            flat.id = record.id;
            flat.node = record.node;
            flat.name = record.name;
            flat.kind = record.kind;
            flat.side = record.side;
            flat.placement = record.placement;
            flat.offset = record.offset;
            flat.written_offset = record.written_offset;
            flat.direction = record.direction;
            flat.capacity = record.capacity;
            return flat;
        }
        element_description_t _flat(const joint_description_t &record)
        {
            element_description_t flat = {};
            flat.id = record.id;
            flat.x = record.x;
            flat.y = record.y;
            flat.frame = record.frame;
            return flat;
        }
        element_description_t _flat(const wire_description_t &record)
        {
            element_description_t flat = {};
            flat.id = record.id;
            flat.from = record.from;
            flat.to = record.to;
            flat.shape = record.shape;
            return flat;
        }

        static node_description_t _node_of(const element_description_t &flat)
        {
            node_description_t record = {};
            record.id = flat.id;
            record.x = flat.x;
            record.y = flat.y;
            record.width = flat.width;
            record.height = flat.height;
            record.open_width = flat.open_width;
            record.open_height = flat.open_height;
            record.frame = flat.frame;
            record.turn = flat.turn;
            record.mirror = flat.mirror;
            record.outline = flat.outline;
            record.collapsed = flat.collapsed;
            record.is_frame = flat.is_frame;
            record.pinned = flat.pinned;
            return record;
        }
        static port_description_t _port_of(const element_description_t &flat)
        {
            port_description_t record = {};
            record.id = flat.id;
            record.node = flat.node;
            record.name = flat.name;
            record.kind = flat.kind;
            record.side = flat.side;
            record.placement = flat.placement;
            record.offset = flat.offset;
            record.written_offset = flat.written_offset;
            record.direction = flat.direction;
            record.capacity = flat.capacity;
            return record;
        }
        static joint_description_t _joint_of(const element_description_t &flat)
        {
            joint_description_t record = {};
            record.id = flat.id;
            record.x = flat.x;
            record.y = flat.y;
            record.frame = flat.frame;
            return record;
        }
        static wire_description_t _wire_of(const element_description_t &flat)
        {
            wire_description_t record = {};
            record.id = flat.id;
            record.from = flat.from;
            record.to = flat.to;
            record.shape = flat.shape;
            return record;
        }

        // A field compared as its bytes: a NaN place is the place it was, and a -0 is not a 0.
        template <typename T>
        static bool _differs(const T &first, const T &second)
        {
            return memcmp(&first, &second, sizeof(T)) != 0;
        }

        // The fields of `element` in `target` where `before` and `after` differ, written onto `record`
        // - undo's and redo's one rule: what the event changed, and nothing else.
        static void _apply_fields(element_t element, const element_description_t &before, const element_description_t &after, const element_description_t &target,
                                  element_description_t *record)
        {
            switch (element)
            {
            case element_t::node:
                if (_differs(before.x, after.x))
                {
                    record->x = target.x;
                }
                if (_differs(before.y, after.y))
                {
                    record->y = target.y;
                }
                if (_differs(before.width, after.width))
                {
                    record->width = target.width;
                }
                if (_differs(before.height, after.height))
                {
                    record->height = target.height;
                }
                // the open footprint is the view's and no event changes it, so no event writes it
                // back: an expand undone keeps the size the node had open, for the next expand
                if (before.frame.id != after.frame.id)
                {
                    record->frame = target.frame;
                }
                if (before.turn != after.turn)
                {
                    record->turn = target.turn;
                }
                if (before.mirror != after.mirror)
                {
                    record->mirror = target.mirror;
                }
                if (before.outline != after.outline)
                {
                    record->outline = target.outline;
                }
                if (before.collapsed != after.collapsed)
                {
                    record->collapsed = target.collapsed;
                }
                if (before.is_frame != after.is_frame)
                {
                    record->is_frame = target.is_frame;
                }
                if (before.pinned != after.pinned)
                {
                    record->pinned = target.pinned;
                }
                break;
            case element_t::port:
                if (before.name != after.name)
                {
                    record->name = target.name;
                }
                if (before.kind != after.kind)
                {
                    record->kind = target.kind;
                }
                if (before.side != after.side)
                {
                    record->side = target.side;
                }
                if (before.placement != after.placement)
                {
                    record->placement = target.placement;
                }
                if (_differs(before.offset, after.offset))
                {
                    record->offset = target.offset;
                }
                // `written_offset` is the view's and no event changes it, so no event writes it back:
                // an `at` port turned `spaced` and undone stands at the app's offset again, the view's
                // place kept for the next time it is spaced
                if (before.direction != after.direction)
                {
                    record->direction = target.direction;
                }
                if (before.capacity != after.capacity)
                {
                    record->capacity = target.capacity;
                }
                break;
            case element_t::joint:
                if (_differs(before.x, after.x))
                {
                    record->x = target.x;
                }
                if (_differs(before.y, after.y))
                {
                    record->y = target.y;
                }
                if (before.frame.id != after.frame.id)
                {
                    record->frame = target.frame;
                }
                break;
            case element_t::wire:
                if (before.from.id != after.from.id)
                {
                    record->from = target.from;
                }
                if (before.to.id != after.to.id)
                {
                    record->to = target.to;
                }
                if (before.shape != after.shape)
                {
                    record->shape = target.shape;
                }
                break;
            case element_t::none:
                break;
            }
        }

        // Whether two records of `element` are the same in every field it has.
        static bool _same(element_t element, const element_description_t &first, const element_description_t &second)
        {
            element_description_t written = first;
            _apply_fields(element, first, second, second, &written);
            return !_differs(written.x, first.x) && !_differs(written.y, first.y) && !_differs(written.width, first.width) && !_differs(written.height, first.height) &&
                   written.frame.id == first.frame.id && written.turn == first.turn && written.mirror == first.mirror && written.outline == first.outline && written.collapsed == first.collapsed &&
                   written.is_frame == first.is_frame && written.pinned == first.pinned && written.name == first.name && written.kind == first.kind &&
                   written.side == first.side && written.placement == first.placement && !_differs(written.offset, first.offset) && written.direction == first.direction &&
                   written.capacity == first.capacity && written.from.id == first.from.id && written.to.id == first.to.id && written.shape == first.shape;
        }

        // ---- the rules said once ---------------------------------------------------------------

        // An endpoint's direction: a joint is both ways.
        static bool _endpoint_direction(const _graph_t *state, endpoint_t endpoint, direction_t *direction)
        {
            const port_description_t *port = _port(state, endpoint.id);
            if (port)
            {
                *direction = port->direction;
                return true;
            }
            if (_joint(state, endpoint.id))
            {
                *direction = direction_t::both;
                return true;
            }
            return false;
        }

        static bool _ignored(uint64_t id, uint64_t first, uint64_t second) { return id == first || id == second; }

        // How many wires an endpoint holds, the ignored ones not counted.
        static uint32_t _held(const _graph_t *state, uint64_t endpoint, uint64_t ignored, uint64_t also_ignored)
        {
            const _ids_t *wires = _wires_at(state, endpoint);
            uint32_t count = 0;
            for (uint32_t at = 0; wires && at < wires->count; at++)
            {
                count += _ignored(_ids_data(wires)[at], ignored, also_ignored) ? 0 : 1;
            }
            return count;
        }

        static connection_t _wire_valid(const _graph_t *state, endpoint_t from, endpoint_t to, uint64_t ignored, uint64_t also_ignored)
        {
            direction_t from_direction = direction_t::both;
            direction_t to_direction = direction_t::both;
            if (!_endpoint_direction(state, from, &from_direction) || !_endpoint_direction(state, to, &to_direction))
            {
                return connection_t::missing;
            }
            if (from.id == to.id)
            {
                return connection_t::same_end;
            }
            if (from_direction == direction_t::out && to_direction == direction_t::out)
            {
                return connection_t::two_outs;
            }
            if (from_direction == direction_t::in && to_direction == direction_t::in)
            {
                return connection_t::two_ins;
            }
            // a pair already wired, either way round: asked of the end that holds fewer
            const _ids_t *from_wires = _wires_at(state, from.id);
            const _ids_t *to_wires = _wires_at(state, to.id);
            const _ids_t *fewer = !from_wires || (to_wires && to_wires->count < from_wires->count) ? to_wires : from_wires;
            for (uint32_t at = 0; fewer && at < fewer->count; at++)
            {
                const wire_description_t *wire = _wire(state, _ids_data(fewer)[at]);
                if (!_ignored(wire->id, ignored, also_ignored) && ((wire->from.id == from.id && wire->to.id == to.id) || (wire->from.id == to.id && wire->to.id == from.id)))
                {
                    return connection_t::already_wired;
                }
            }
            endpoint_t ends[2] = {from, to};
            for (uint32_t end = 0; end < 2; end++)
            {
                const port_description_t *port = _port(state, ends[end].id);
                if (port && port->capacity == capacity_t::one && _held(state, port->id, ignored, also_ignored) > 0)
                {
                    return connection_t::full;
                }
            }
            return connection_t::connects;
        }

        connection_t _wire_valid(const _graph_t *state, endpoint_t from, endpoint_t to, uint64_t ignored) { return _wire_valid(state, from, to, ignored, 0); }

        void _wire_orient(const _graph_t *state, endpoint_t *from, endpoint_t *to)
        {
            direction_t from_direction = direction_t::both;
            direction_t to_direction = direction_t::both;
            _endpoint_direction(state, *from, &from_direction);
            _endpoint_direction(state, *to, &to_direction);
            if (from_direction == direction_t::in || to_direction == direction_t::out)
            {
                endpoint_t swapped = *from;
                *from = *to;
                *to = swapped;
            }
        }

        // A wire runs from no in port and to no out port.
        static bool _oriented(const _graph_t *state, endpoint_t from, endpoint_t to)
        {
            direction_t from_direction = direction_t::both;
            direction_t to_direction = direction_t::both;
            _endpoint_direction(state, from, &from_direction);
            _endpoint_direction(state, to, &to_direction);
            return from_direction != direction_t::in && to_direction != direction_t::out;
        }

        bool _frame_valid(const _graph_t *state, uint64_t member, uint64_t frame)
        {
            if (!frame)
            {
                return true;
            }
            const node_description_t *holder = _node(state, frame);
            if (!holder || !holder->is_frame)
            {
                return false;
            }
            // Up the chain from the frame: the member met on it is a cycle. Bounded by the nodes
            // there are, so a chain a broken value made circular cannot hold the walk.
            uint64_t at = frame;
            for (uint32_t step = 0; at && step <= state->nodes.length; step++)
            {
                if (at == member)
                {
                    return false;
                }
                const node_description_t *node = _node(state, at);
                at = node ? node->frame.id : 0;
            }
            return at == 0;
        }

        // ---- the one rule -------------------------------------------------------

        // Each enum's own set, asked by a switch with no default so that -Wswitch names the next word.
        static bool _known(side_t side)
        {
            switch (side)
            {
            case side_t::automatic:
            case side_t::left:
            case side_t::right:
            case side_t::top:
            case side_t::bottom:
                return true;
            }
            return false;
        }
        static bool _known(placement_t placement)
        {
            switch (placement)
            {
            case placement_t::row:
            case placement_t::spaced:
            case placement_t::at:
                return true;
            }
            return false;
        }
        static bool _known(direction_t direction)
        {
            switch (direction)
            {
            case direction_t::both:
            case direction_t::in:
            case direction_t::out:
                return true;
            }
            return false;
        }
        static bool _known(capacity_t capacity)
        {
            switch (capacity)
            {
            case capacity_t::any:
            case capacity_t::one:
                return true;
            }
            return false;
        }
        static bool _known(shape_t shape)
        {
            switch (shape)
            {
            case shape_t::curve:
            case shape_t::straight:
            case shape_t::orthogonal:
                return true;
            }
            return false;
        }
        static bool _known(outline_t outline)
        {
            switch (outline)
            {
            case outline_t::none:
            case outline_t::rectangle:
            case outline_t::rounded:
            case outline_t::pill:
            case outline_t::diamond:
            case outline_t::parallelogram:
            case outline_t::hexagon:
            case outline_t::document:
            case outline_t::cylinder:
            case outline_t::subroutine:
            case outline_t::ellipse:
                return true;
            }
            return false;
        }

        const char *_refusal_words(_refusal_t refusal)
        {
            switch (refusal)
            {
            case _refusal_t::none:
                return "none";
            case _refusal_t::id_zero:
                return "an id is never 0";
            case _refusal_t::id_twice:
                return "an id twice";
            case _refusal_t::id_past_next:
                return "an id at or past `next`";
            case _refusal_t::id_last:
                return "an id the counter never mints, the last there is";
            case _refusal_t::not_finite:
                return "a place, a size or an offset that is not finite";
            case _refusal_t::word_unknown:
                return "a side, a placement, a direction, a capacity, a shape or an outline past its set";
            case _refusal_t::frame_outline:
                return "a frame with an outline";
            case _refusal_t::frame_invalid:
                return "a frame missing, no frame, or in a cycle";
            case _refusal_t::frame_ports:
                return "a frame with ports";
            case _refusal_t::members_held:
                return "a node that is no frame holding members";
            case _refusal_t::port_node:
                return "a port's node missing or a frame";
            case _refusal_t::port_name_empty:
                return "a port's name empty";
            case _refusal_t::port_name_twice:
                return "a port's name twice in its node";
            case _refusal_t::port_against_wire:
                return "a port's direction against a wire it holds";
            case _refusal_t::port_full:
                return "a port's capacity exceeded";
            case _refusal_t::joint_frame:
                return "a joint's frame missing or no frame";
            case _refusal_t::wire_missing:
                return "a wire's end missing";
            case _refusal_t::wire_same_end:
                return "a wire with one end twice";
            case _refusal_t::wire_two_outs:
                return "a wire out to out";
            case _refusal_t::wire_two_ins:
                return "a wire in to in";
            case _refusal_t::wire_twice:
                return "a pair wired twice";
            case _refusal_t::wire_full:
                return "a port's capacity exceeded";
            case _refusal_t::wire_backwards:
                return "a wire from an in port or to an out port";
            case _refusal_t::element_unknown:
                return "a record of no kind";
            }
            return "";
        }

        static _refusal_t _wire_refusal(connection_t connection)
        {
            switch (connection)
            {
            case connection_t::connects:
                return _refusal_t::none;
            case connection_t::missing:
                return _refusal_t::wire_missing;
            case connection_t::same_end:
                return _refusal_t::wire_same_end;
            case connection_t::two_outs:
                return _refusal_t::wire_two_outs;
            case connection_t::two_ins:
                return _refusal_t::wire_two_ins;
            case connection_t::already_wired:
                return _refusal_t::wire_twice;
            case connection_t::full:
                return _refusal_t::wire_full;
            }
            return _refusal_t::wire_missing;
        }

        // **Whether a record standing in the value keeps every invariant**, and the first it breaks -
        // inserted, changed in place, or about to be minted with the id the counter stands at - its own
        // id not counted against itself: what every add, undo, redo, the door and the check ask, so the
        // rules are said once. Each asks the adjacency of the record, so it costs the record's degree.
        _refusal_t _record_refusal(const _graph_t *state, element_t element, const element_description_t &record)
        {
            if (record.id == UINT64_MAX)
            {
                return _refusal_t::id_last; // the counter past it would be 0, and mint 0
            }
            switch (element)
            {
            case element_t::node:
                if (!isfinite(record.x) || !isfinite(record.y) || !isfinite(record.width) || !isfinite(record.height) || !isfinite(record.open_width) ||
                    !isfinite(record.open_height))
                {
                    return _refusal_t::not_finite;
                }
                if (!_known(record.outline))
                {
                    return _refusal_t::word_unknown;
                }
                if (record.is_frame && record.outline != outline_t::none)
                {
                    return _refusal_t::frame_outline;
                }
                if (!_frame_valid(state, record.id, record.frame.id))
                {
                    return _refusal_t::frame_invalid;
                }
                // a frame has no ports; a node that is no frame holds no members
                if (record.is_frame && _ports_at(state, record.id))
                {
                    return _refusal_t::frame_ports;
                }
                if (!record.is_frame && _members_at(state, record.id))
                {
                    return _refusal_t::members_held;
                }
                return _refusal_t::none;
            case element_t::port:
            {
                if (!isfinite(record.offset) || !isfinite(record.written_offset))
                {
                    return _refusal_t::not_finite;
                }
                if (!_known(record.side) || !_known(record.placement) || !_known(record.direction) || !_known(record.capacity))
                {
                    return _refusal_t::word_unknown;
                }
                const node_description_t *node = _node(state, record.node.id);
                if (!node || node->is_frame)
                {
                    return _refusal_t::port_node;
                }
                if (!record.name || !record.name[0])
                {
                    return _refusal_t::port_name_empty;
                }
                const _ids_t *siblings = _ports_at(state, record.node.id);
                for (uint32_t at = 0; siblings && at < siblings->count; at++)
                {
                    const port_description_t *other = _port(state, _ids_data(siblings)[at]);
                    if (other->id != record.id && strcmp(other->name, record.name) == 0)
                    {
                        return _refusal_t::port_name_twice;
                    }
                }
                const _ids_t *wires = _wires_at(state, record.id);
                for (uint32_t at = 0; wires && at < wires->count; at++)
                {
                    const wire_description_t *wire = _wire(state, _ids_data(wires)[at]);
                    // the wire's other end, under the record's direction
                    bool at_from = wire->from.id == record.id;
                    direction_t other = direction_t::both;
                    _endpoint_direction(state, at_from ? wire->to : wire->from, &other);
                    if ((record.direction == direction_t::out && other == direction_t::out) || (record.direction == direction_t::in && other == direction_t::in))
                    {
                        return _refusal_t::port_against_wire;
                    }
                    if ((at_from && record.direction == direction_t::in) || (!at_from && record.direction == direction_t::out))
                    {
                        return _refusal_t::port_against_wire;
                    }
                }
                return record.capacity == capacity_t::one && wires && wires->count > 1 ? _refusal_t::port_full : _refusal_t::none;
            }
            case element_t::joint:
                if (!isfinite(record.x) || !isfinite(record.y))
                {
                    return _refusal_t::not_finite;
                }
                return _frame_valid(state, record.id, record.frame.id) ? _refusal_t::none : _refusal_t::joint_frame;
            case element_t::wire:
            {
                if (!_known(record.shape))
                {
                    return _refusal_t::word_unknown;
                }
                _refusal_t refusal = _wire_refusal(_wire_valid(state, record.from, record.to, record.id, 0));
                if (refusal != _refusal_t::none)
                {
                    return refusal;
                }
                return _oriented(state, record.from, record.to) ? _refusal_t::none : _refusal_t::wire_backwards;
            }
            case element_t::none:
                break;
            }
            return _refusal_t::element_unknown;
        }

        static bool _record_valid(const _graph_t *state, element_t element, const element_description_t &record) { return _record_refusal(state, element, record) == _refusal_t::none; }

        // Whether anything names the id: what a removal by undo or redo may not leave dangling.
        static bool _named(const _graph_t *state, uint64_t id) { return _ports_at(state, id) || _members_at(state, id) || _wires_at(state, id); }

        // ---- an edit under way -------------------------------------------------------------

        struct _session_t
        {
            _graph_t *state;
            list_t<edit_t> *edits;
            uint32_t changes;
        };

        static _session_t _begin(graph_t *graph, list_t<edit_t> *edits) { return {_graph_state(graph), edits, 0}; }

        static void _finish(_session_t *session)
        {
            _graph_settle(session->state);
            if (session->changes)
            {
                session->state->version++;
            }
        }

        static void _tell(_session_t *session, element_t element, const element_description_t &before, const element_description_t &after)
        {
            if (session->edits)
            {
                list_push(session->edits, edit_t{element, before, after});
            }
            session->changes++;
        }

        bool _room(const _graph_t *state, uint64_t count) { return count <= UINT64_MAX - (state ? state->next : 1); }

        // Every edit that mints asked _room for all it mints before it changed anything.
        static uint64_t _mint(_graph_t *state)
        {
            PYCO_ASSERT(state->next < UINT64_MAX);
            return state->next++;
        }

        // The id the next add would be minted with, which the one rule is asked of: the last there is
        // where the counter is spent, which the rule refuses.
        static uint64_t _next_mint(const _graph_t *state) { return state ? state->next : 1; }

        static void _add_flat(_session_t *session, element_t element, const element_description_t &record)
        {
            switch (element)
            {
            case element_t::node:
                _insert_node(session->state, _node_of(record));
                break;
            case element_t::port:
                _insert_port(session->state, _port_of(record));
                break;
            case element_t::joint:
                _insert_joint(session->state, _joint_of(record));
                break;
            case element_t::wire:
                _insert_wire(session->state, _wire_of(record));
                break;
            case element_t::none:
                break;
            }
            _tell(session, element, element_description_t{}, record);
        }

        // A record's change, told only where it is one.
        static void _change_node(_session_t *session, node_description_t *record, const node_description_t &after)
        {
            element_description_t was = _flat(*record);
            element_description_t now = _flat(after);
            if (_same(element_t::node, was, now))
            {
                return;
            }
            _replace_node(session->state, record, after);
            _tell(session, element_t::node, was, now);
        }
        static void _change_port(_session_t *session, port_description_t *record, const port_description_t &after)
        {
            element_description_t was = _flat(*record);
            element_description_t now = _flat(after);
            if (_same(element_t::port, was, now))
            {
                return;
            }
            _replace_port(session->state, record, after);
            _tell(session, element_t::port, was, now);
        }
        static void _change_joint(_session_t *session, joint_description_t *record, const joint_description_t &after)
        {
            element_description_t was = _flat(*record);
            element_description_t now = _flat(after);
            if (_same(element_t::joint, was, now))
            {
                return;
            }
            _replace_joint(session->state, record, after);
            _tell(session, element_t::joint, was, now);
        }
        static void _change_wire(_session_t *session, wire_description_t *record, const wire_description_t &after)
        {
            element_description_t was = _flat(*record);
            element_description_t now = _flat(after);
            if (_same(element_t::wire, was, now))
            {
                return;
            }
            _replace_wire(session->state, record, after);
            _tell(session, element_t::wire, was, now);
        }

        // ---- removals ------------------------------------------------------------------------
        // Each takes a copy of what the adjacency holds before it removes anything, since removing
        // changes it; a set there is already in id order and once each.

        static void _copy_ids(const _ids_t *ids, list_t<uint64_t> *out)
        {
            out->length = 0;
            for (uint32_t at = 0; ids && at < ids->count; at++)
            {
                list_push(out, _ids_data(ids)[at]);
            }
        }

        static int _id_ascending(const void *first, const void *second)
        {
            uint64_t a = *(const uint64_t *)first;
            uint64_t b = *(const uint64_t *)second;
            return a < b ? -1 : (a > b ? 1 : 0);
        }

        static void _sort_unique(list_t<uint64_t> *list)
        {
            if (list->length > 1)
            {
                qsort(list->data, list->length, sizeof(uint64_t), _id_ascending);
            }
            uint32_t kept = 0;
            for (uint32_t at = 0; at < list->length; at++)
            {
                if (!kept || list->data[kept - 1] != list->data[at])
                {
                    list->data[kept++] = list->data[at];
                }
            }
            list->length = kept;
        }

        static void _remove_wire(_session_t *session, uint64_t id)
        {
            const wire_description_t *record = _wire(session->state, id);
            if (!record)
            {
                return;
            }
            element_description_t was = _flat(*record);
            _hole(session->state, id);
            _tell(session, element_t::wire, was, element_description_t{});
        }

        // The wires an endpoint holds, removed in id order.
        static void _remove_wires_of(_session_t *session, uint64_t endpoint)
        {
            list_t<uint64_t> wires = {};
            list_init(&wires, session->state->allocator);
            _copy_ids(_wires_at(session->state, endpoint), &wires);
            for (uint32_t at = 0; at < wires.length; at++)
            {
                _remove_wire(session, wires.data[at]);
            }
            list_free(&wires);
        }

        static void _remove_port(_session_t *session, uint64_t id)
        {
            if (!_port(session->state, id))
            {
                return;
            }
            _remove_wires_of(session, id);
            element_description_t was = _flat(*_port(session->state, id));
            _hole(session->state, id);
            _tell(session, element_t::port, was, element_description_t{});
        }

        static void _remove_node(_session_t *session, uint64_t id)
        {
            _graph_t *state = session->state;
            const node_description_t *record = _node(state, id);
            if (!record)
            {
                return;
            }
            node_t outer = record->frame;
            list_t<uint64_t> ids = {};
            list_t<uint64_t> wires = {};
            list_init(&ids, state->allocator);
            list_init(&wires, state->allocator);
            // a frame's members handed to its own frame first: nodes, then joints, each in id order
            _copy_ids(_members_at(state, id), &ids);
            for (uint32_t pass = 0; pass < 2; pass++)
            {
                for (uint32_t at = 0; at < ids.length; at++)
                {
                    node_description_t *member = pass == 0 ? _node(state, ids.data[at]) : nullptr;
                    joint_description_t *joint = pass == 1 ? _joint(state, ids.data[at]) : nullptr;
                    if (member)
                    {
                        node_description_t after = *member;
                        after.frame = outer;
                        _change_node(session, member, after);
                    }
                    if (joint)
                    {
                        joint_description_t after = *joint;
                        after.frame = outer;
                        _change_joint(session, joint, after);
                    }
                }
            }
            // its wires, every one of every port, in id order - one between two of its own ports once
            _copy_ids(_ports_at(state, id), &ids);
            for (uint32_t at = 0; at < ids.length; at++)
            {
                const _ids_t *held = _wires_at(state, ids.data[at]);
                for (uint32_t wire = 0; held && wire < held->count; wire++)
                {
                    list_push(&wires, _ids_data(held)[wire]);
                }
            }
            _sort_unique(&wires);
            for (uint32_t at = 0; at < wires.length; at++)
            {
                _remove_wire(session, wires.data[at]);
            }
            // then its ports
            for (uint32_t at = 0; at < ids.length; at++)
            {
                _remove_port(session, ids.data[at]);
            }
            list_free(&ids);
            list_free(&wires);
            element_description_t was = _flat(*_node(state, id));
            _hole(state, id);
            _tell(session, element_t::node, was, element_description_t{});
        }

        // A joint that holds nothing any more, taken out.
        static void _remove_bare_joint(_session_t *session, uint64_t id)
        {
            element_description_t was = _flat(*_joint(session->state, id));
            _hole(session->state, id);
            _tell(session, element_t::joint, was, element_description_t{});
        }

        // **Closing up** a joint of two wires: the older wire keeps its id, its shape and its far end, and takes the
        // other's far end in place of the joint - asked first, so a wire connect would refuse leaves everything as it
        // was, false.
        static bool _close_up(_session_t *session, uint64_t id)
        {
            _graph_t *state = session->state;
            const _ids_t *held = _wires_at(state, id);
            if (!held || held->count != 2)
            {
                return false;
            }
            uint64_t older_id = _ids_data(held)[0];
            uint64_t other_id = _ids_data(held)[1];
            const wire_description_t *older = _wire(state, older_id);
            const wire_description_t *other = _wire(state, other_id);
            endpoint_t far = other->from.id == id ? other->to : other->from;
            endpoint_t from = older->from.id == id ? far : older->from;
            endpoint_t to = older->to.id == id ? far : older->to;
            if (_wire_valid(state, from, to, older_id, other_id) != connection_t::connects)
            {
                return false;
            }
            _wire_orient(state, &from, &to);
            _remove_wire(session, other_id);
            wire_description_t *kept = _wire(state, older_id);
            wire_description_t after = *kept;
            after.from = from;
            after.to = to;
            _change_wire(session, kept, after);
            _remove_bare_joint(session, id);
            return true;
        }

        // ---- a corner removed keeps its run square ------

        // **Where a stop of a run stands, as it is drawn**: a joint at its point, a port where `place`
        // puts it on its node - `node` the record it stands on, or another where a move puts that node - under `flow`, which
        // an automatic side takes. Never anywhere across its node's footprint: read so, a piece from a pin was level with
        // it wherever its far end stood in the node's rows, and a corner drawn beside a slant was closed up as in line.
        static void _port_at(const node_description_t &node, const port_description_t &port, flow_t flow, float64_t *x, float64_t *y, side_t *side = nullptr)
        {
            port_place_t placed = place(node, port, flow, (float64_t)(port.placement == placement_t::at ? port.offset : port.written_offset)); // as `place(graph, ...)` reads a record
            *x = placed.x;
            *y = placed.y;
            if (side)
            {
                *side = placed.side;
            }
        }

        static void _stop_at(const _graph_t *state, flow_t flow, uint64_t stop, float64_t *x, float64_t *y)
        {
            const joint_description_t *joint = _joint(state, stop);
            if (joint)
            {
                *x = joint->x;
                *y = joint->y;
                return;
            }
            const port_description_t *port = _port(state, stop);
            _port_at(*_node(state, port->node.id), *port, flow, x, y);
        }

        static float64_t _stop_along(const _graph_t *state, flow_t flow, uint64_t stop, uint32_t axis)
        {
            float64_t x = 0.0;
            float64_t y = 0.0;
            _stop_at(state, flow, stop, &x, &y);
            return axis == 1u ? x : y;
        }

        // Which way the piece between two stops of a run runs, each where it stands: 1 across, 2 down, 0 slanted or of no
        // length, which has no axis to follow across.
        static uint32_t _piece_axis(const _graph_t *state, flow_t flow, uint64_t first, uint64_t second)
        {
            float64_t first_x = 0.0;
            float64_t first_y = 0.0;
            float64_t second_x = 0.0;
            float64_t second_y = 0.0;
            _stop_at(state, flow, first, &first_x, &first_y);
            _stop_at(state, flow, second, &second_x, &second_y);
            return first_y == second_y && first_x != second_x ? 1u : (first_x == second_x && first_y != second_y ? 2u : 0u);
        }

        static float64_t _along(const joint_description_t &joint, uint32_t axis) { return axis == 1u ? joint.x : joint.y; }

        // Which side of `point` on an axis a stop stands: 1 past it, -1 before it, 0 on it.
        static int32_t _side(const _graph_t *state, flow_t flow, uint64_t stop, uint32_t axis, float64_t point)
        {
            float64_t along = _stop_along(state, flow, stop, axis);
            return along > point ? 1 : (along < point ? -1 : 0);
        }

        // A run's stops as offsets from one of them: none past an open run's ends, round and round a ring.
        struct _around_t
        {
            const list_t<uint64_t> *stops; // its ends and its bends in order, a ring's first again last
            const list_t<uint64_t> *wires; // the piece after each stop
            int32_t at;                    // the stop the offsets count from: the corner removed, or a stop that moves
            bool ring;
        };

        static uint64_t _stop(const _around_t &run, int32_t offset)
        {
            int32_t count = (int32_t)run.wires->length;
            int32_t index = run.at + offset;
            if (run.ring)
            {
                return run.stops->data[(index % count + count) % count];
            }
            return index >= 0 && index <= count ? run.stops->data[index] : 0;
        }

        // The piece between the stops `offset` and `offset + 1` out.
        static uint64_t _piece(const _around_t &run, int32_t offset)
        {
            int32_t count = (int32_t)run.wires->length;
            int32_t index = run.at + offset;
            return run.wires->data[run.ring ? (index % count + count) % count : index];
        }

        // Whether the stop `offset` out is a corner: a bend - a stop between two others - whose two pieces are
        // axis-aligned, of some length, on different axes.
        static bool _corner_at(const _graph_t *state, flow_t flow, const _around_t &run, int32_t offset)
        {
            uint64_t before = _stop(run, offset - 1);
            uint64_t after = _stop(run, offset + 1);
            if (!before || !after)
            {
                return false;
            }
            uint32_t first = _piece_axis(state, flow, before, _stop(run, offset));
            uint32_t second = _piece_axis(state, flow, _stop(run, offset), after);
            return first && second && first != second;
        }

        // One way of taking out the step of the corner B, as offsets from it along its run: the riser to Q on either side,
        // and either parallel piece moved - B's other piece onto Q's line, or Q's onto B's.
        struct _way_t
        {
            int32_t across; // Q
            int32_t slides; // the moved piece's outer stop, a corner, which slides along its other piece
            int32_t meets;  // the other piece's outer stop, which never moves
            int32_t line;   // the corner whose line the moved piece comes onto
            int32_t moves;  // the corner that goes with the moved piece
        };

        // A way that holds: the area it sweeps, the riser's axis and where on it the sliding stop goes, and whether it lands
        // on the other outer stop - a bump, taken out whole - which then has its two pieces on one line and closes up.
        struct _step_t
        {
            float64_t area;
            uint32_t axis;
            float64_t to;
            bool lands;
            bool closes;
        };

        // Whether a way passes the rule's refusals, and what it does.
        static bool _way_holds(const _graph_t *state, flow_t flow, const _around_t &run, const _way_t &way, _step_t *out)
        {
            if (!_corner_at(state, flow, run, way.across) || !_corner_at(state, flow, run, way.slides))
            {
                return false;
            }
            const joint_description_t *corner = _joint(state, _stop(run, 0));
            const joint_description_t *across = _joint(state, _stop(run, way.across));
            const joint_description_t *slides = _joint(state, _stop(run, way.slides));
            uint32_t axis = _piece_axis(state, flow, corner->id, across->id);
            uint32_t other = 3u - axis; // the parallel pieces'
            // the other line's coordinate written, never a delta, so the merged wire stands exactly on its axis
            float64_t from = _along(*slides, axis);
            float64_t to = _along(*_joint(state, _stop(run, way.line)), axis);
            // not taken where the sliding stop would reach or pass the stop beyond it, a port where it stands
            uint64_t beyond = _stop(run, way.slides + (way.slides > 0 ? 1 : -1));
            float64_t at_beyond = _stop_along(state, flow, beyond, axis);
            if (maximum(from, to) >= at_beyond && minimum(from, to) <= at_beyond)
            {
                return false;
            }
            out->area = fabs(_along(*corner, axis) - _along(*across, axis)) * fabs(_along(*_joint(state, _stop(run, way.moves)), other) - _along(*slides, other));
            out->axis = axis;
            out->to = to;
            out->closes = false;
            // **a bump**: the sliding stop lands on the other outer stop, a port where it stands
            uint64_t meets = _stop(run, way.meets);
            out->lands = _along(*slides, other) == _stop_along(state, flow, meets, other);
            if (!out->lands)
            {
                return true;
            }
            // taken only where the two stops' other pieces then run on through the point: the sliding stop's ending square
            // at the stop it met, and that one's, if it has one on the riser's axis, out the other side
            if (_piece_axis(state, flow, beyond, meets) != axis)
            {
                return false;
            }
            uint64_t past = _stop(run, way.meets + (way.meets > 0 ? 1 : -1));
            if (past && _piece_axis(state, flow, meets, past) == axis)
            {
                if (_side(state, flow, past, axis, to) == _side(state, flow, beyond, axis, to))
                {
                    return false; // they would fold back over each other
                }
                out->closes = true;
            }
            return true;
        }

        // A way taken: the sliding stop slid, the pieces merged, B and Q - and in a bump the sliding stop - taken out, and
        // the stop a bump met closed up. False where connect would refuse the merged wire, nothing changed.
        static bool _take_step(_session_t *session, const _around_t &run, const _way_t &way, const _step_t &step)
        {
            _graph_t *state = session->state;
            int32_t outward = way.slides > 0 ? 1 : -1;
            int32_t outer = step.lands ? way.slides + outward : way.slides;
            // the moved piece, the riser, the other piece, and in a bump the sliding stop's other piece
            uint64_t pieces[4] = {_piece(run, minimum(way.moves, way.slides)), _piece(run, minimum(0, way.across)), _piece(run, minimum(way.line, way.meets)),
                                  _piece(run, minimum(way.slides, way.slides + outward))};
            uint32_t count = step.lands ? 4u : 3u;
            // asked first, as closing up asks, the two pieces at the outer stops not counted; in the run's order
            endpoint_t from = {_stop(run, minimum(outer, way.meets))};
            endpoint_t to = {_stop(run, maximum(outer, way.meets))};
            if (_wire_valid(state, from, to, pieces[step.lands ? 3 : 0], pieces[2]) != connection_t::connects)
            {
                return false;
            }
            if (!step.lands)
            {
                joint_description_t *slid = _joint(state, _stop(run, way.slides));
                joint_description_t after = *slid;
                if (step.axis == 1u)
                {
                    after.x = step.to;
                }
                else
                {
                    after.y = step.to;
                }
                _change_joint(session, slid, after);
            }
            // of the pieces merged the oldest keeps its id and its shape, as closing up keeps the older wire's
            qsort(pieces, count, sizeof(uint64_t), _id_ascending);
            for (uint32_t at = 1; at < count; at++)
            {
                _remove_wire(session, pieces[at]);
            }
            _wire_orient(state, &from, &to);
            wire_description_t *kept = _wire(state, pieces[0]);
            wire_description_t after = *kept;
            after.from = from;
            after.to = to;
            _change_wire(session, kept, after);
            _remove_bare_joint(session, _stop(run, 0));
            _remove_bare_joint(session, _stop(run, way.across));
            if (step.lands)
            {
                _remove_bare_joint(session, _stop(run, way.slides));
            }
            if (step.closes)
            {
                _close_up(session, _stop(run, way.meets));
            }
            return true;
        }

        // **A corner taken out with its step**: false where the joint is no corner, or no way holds, or connect refuses the
        // way taken, with nothing changed - and then it closes up as any joint of two wires does.
        static bool _remove_step(_session_t *session, flow_t flow, uint64_t id)
        {
            _graph_t *state = session->state;
            if (!_bend(state, id))
            {
                return false;
            }
            // its own corner test, from its two wires, before its run is walked
            const _ids_t *held = _wires_at(state, id);
            const joint_description_t *corner = _joint(state, id);
            uint32_t axes[2] = {};
            for (uint32_t side = 0; side < 2; side++)
            {
                const wire_description_t *wire = _wire(state, _ids_data(held)[side]);
                axes[side] = _piece_axis(state, flow, wire->from.id == id ? wire->to.id : wire->from.id, corner->id);
            }
            if (!axes[0] || !axes[1] || axes[0] == axes[1])
            {
                return false;
            }
            // the run read once, at its own length; then only the stops three out either side
            list_t<uint64_t> wires = {};
            list_t<uint64_t> stops = {};
            list_init(&wires, state->allocator);
            list_init(&stops, state->allocator);
            run_t walked = {};
            _run_walk(state, _ids_data(held)[0], &wires, &stops, &walked);
            _around_t run = {&stops, &wires, 0, _bend(state, stops.data[0])};
            while (stops.data[run.at] != id)
            {
                run.at++;
            }
            // the least area swept; ties to the riser on the run's `from` side, then to the piece moved on that side
            const _way_t ways[4] = {{-1, -2, 1, 0, -1}, {-1, 1, -2, -1, 0}, {1, -1, 2, 1, 0}, {1, 2, -1, 0, 1}};
            int32_t chosen = -1;
            _step_t step = {};
            for (int32_t way = 0; way < 4; way++)
            {
                _step_t holds = {};
                if (_way_holds(state, flow, run, ways[way], &holds) && (chosen < 0 || holds.area < step.area))
                {
                    chosen = way;
                    step = holds;
                }
            }
            bool taken = chosen >= 0 && _take_step(session, run, ways[chosen], step);
            list_free(&wires);
            list_free(&stops);
            return taken;
        }

        static void _remove_joint(_session_t *session, flow_t flow, uint64_t id)
        {
            if (!_joint(session->state, id) || _remove_step(session, flow, id) || _close_up(session, id))
            {
                return;
            }
            // with any other count, or a wire connect would refuse: its wires, then the joint
            _remove_wires_of(session, id);
            _remove_bare_joint(session, id);
        }

        bool remove(graph_t *graph, node_t node, list_t<edit_t> *edits)
        {
            if (!_node(graph->_state, node.id))
            {
                return false;
            }
            _session_t session = _begin(graph, edits);
            _remove_node(&session, node.id);
            _finish(&session);
            return true;
        }

        bool remove(graph_t *graph, port_t port, list_t<edit_t> *edits)
        {
            if (!_port(graph->_state, port.id))
            {
                return false;
            }
            _session_t session = _begin(graph, edits);
            _remove_port(&session, port.id);
            _finish(&session);
            return true;
        }

        bool remove(graph_t *graph, joint_t joint, flow_t flow, list_t<edit_t> *edits)
        {
            if (!_joint(graph->_state, joint.id))
            {
                return false;
            }
            _session_t session = _begin(graph, edits);
            _remove_joint(&session, flow, joint.id);
            _finish(&session);
            return true;
        }

        bool remove(graph_t *graph, wire_t wire, list_t<edit_t> *edits)
        {
            if (!_wire(graph->_state, wire.id))
            {
                return false;
            }
            _session_t session = _begin(graph, edits);
            _remove_wire(&session, wire.id);
            _finish(&session);
            return true;
        }

        void remove(graph_t *graph, const uint64_t *ids, uint32_t count, flow_t flow, list_t<edit_t> *edits)
        {
            if (!graph->_state || !count)
            {
                return;
            }
            _session_t session = _begin(graph, edits);
            list_t<uint64_t> sorted = {};
            list_init(&sorted, session.state->allocator, count);
            for (uint32_t at = 0; at < count; at++)
            {
                list_push(&sorted, ids[at]);
            }
            _sort_unique(&sorted);
            const element_t order[4] = {element_t::wire, element_t::node, element_t::port, element_t::joint};
            for (uint32_t kind = 0; kind < 4; kind++)
            {
                for (uint32_t at = 0; at < sorted.length; at++)
                {
                    uint64_t id = sorted.data[at];
                    const _locator_t *found = _locate(session.state, id);
                    if (!found || found->element != order[kind])
                    {
                        continue;
                    }
                    switch (order[kind])
                    {
                    case element_t::wire:
                        _remove_wire(&session, id);
                        break;
                    case element_t::node:
                        _remove_node(&session, id);
                        break;
                    case element_t::port:
                        _remove_port(&session, id);
                        break;
                    case element_t::joint:
                        _remove_joint(&session, flow, id);
                        break;
                    case element_t::none:
                        break;
                    }
                }
            }
            list_free(&sorted);
            _finish(&session);
        }

        // ---- a run tidied ------------------------------------------------------

        // Whether a bend stands on a stop: at a joint's point, at a port's place.
        static bool _stands_on(const _graph_t *state, flow_t flow, uint64_t stop, const joint_description_t &bend)
        {
            float64_t x = 0.0;
            float64_t y = 0.0;
            _stop_at(state, flow, stop, &x, &y);
            return bend.x == x && bend.y == y;
        }

        // **What a tidy closes a bend for** (the fold).
        enum class _untidy_t : uint32_t
        {
            tidy,      // nothing to close
            in_line,   // its two pieces go on along one axis, its neighbours either side of it
            no_length, // it stands on a neighbour, a piece of no length
            fold,      // its two pieces lie on one axis back over each other, its neighbours on one side of it
        };

        // What a bend is closed for, its two neighbours in `neighbours` and the one it stands on at `under`. A joint named
        // takes the three tests; a bend a tidy only reached takes no length and the fold, never in line - an untouched
        // point in line is one the person put there to divide the run.
        static _untidy_t _untidy(const _graph_t *state, flow_t flow, uint64_t id, bool named, uint64_t *neighbours, uint64_t *under)
        {
            *under = 0;
            if (!_bend(state, id))
            {
                return _untidy_t::tidy;
            }
            const joint_description_t *bend = _joint(state, id);
            const _ids_t *held = _wires_at(state, id);
            for (uint32_t side = 0; side < 2; side++)
            {
                const wire_description_t *wire = _wire(state, _ids_data(held)[side]);
                neighbours[side] = wire->from.id == id ? wire->to.id : wire->from.id;
            }
            for (uint32_t side = 0; side < 2; side++)
            {
                if (_stands_on(state, flow, neighbours[side], *bend))
                {
                    *under = neighbours[side];
                    return _untidy_t::no_length;
                }
            }
            uint32_t axis = _piece_axis(state, flow, neighbours[0], id);
            if (!axis || axis != _piece_axis(state, flow, neighbours[1], id))
            {
                return _untidy_t::tidy;
            }
            float64_t point = _along(*bend, axis);
            int32_t first = _side(state, flow, neighbours[0], axis, point);
            int32_t second = _side(state, flow, neighbours[1], axis, point);
            if (first == second)
            {
                return _untidy_t::fold;
            }
            return named ? _untidy_t::in_line : _untidy_t::tidy;
        }

        // The stops one piece from an endpoint - the far end of every wire at it - onto `out`.
        static void _push_neighbours(const _graph_t *state, uint64_t endpoint, list_t<uint64_t> *out)
        {
            const _ids_t *held = _wires_at(state, endpoint);
            for (uint32_t at = 0; held && at < held->count; at++)
            {
                const wire_description_t *wire = _wire(state, _ids_data(held)[at]);
                list_push(out, wire->from.id == endpoint ? wire->to.id : wire->from.id);
            }
        }

        // Whether the first `length` ids of a list, in ascending order, hold `id`.
        static bool _sorted_holds(const list_t<uint64_t> &list, uint32_t length, uint64_t id)
        {
            uint32_t low = 0;
            uint32_t high = length;
            while (low < high)
            {
                uint32_t middle = low + (high - low) / 2;
                if (list.data[middle] < id)
                {
                    low = middle + 1;
                }
                else
                {
                    high = middle;
                }
            }
            return low < length && list.data[low] == id;
        }

        void tidy(graph_t *graph, const uint64_t *ids, uint32_t count, flow_t flow, list_t<edit_t> *edits)
        {
            if (!graph->_state || !count)
            {
                return;
            }
            _session_t session = _begin(graph, edits);
            _graph_t *state = session.state;
            list_t<uint64_t> named = {};
            list_t<uint64_t> reached = {};
            list_t<uint64_t> order = {};
            list_init(&named, state->allocator, count);
            list_init(&reached, state->allocator);
            list_init(&order, state->allocator);
            // **every id reads something**: a joint itself and the bends a piece from it, a node the bends a
            // piece from its ports, a port the bends a piece from it, a wire the bends at its two ends
            for (uint32_t at = 0; at < count; at++)
            {
                uint64_t id = ids[at];
                const wire_description_t *wire = _wire(state, id);
                if (_joint(state, id))
                {
                    list_push(&named, id);
                    _push_neighbours(state, id, &reached);
                }
                else if (_node(state, id))
                {
                    const _ids_t *ports = _ports_at(state, id);
                    for (uint32_t port = 0; ports && port < ports->count; port++)
                    {
                        _push_neighbours(state, _ids_data(ports)[port], &reached);
                    }
                }
                else if (_port(state, id))
                {
                    _push_neighbours(state, id, &reached);
                }
                else if (wire)
                {
                    list_push(&reached, wire->from.id);
                    list_push(&reached, wire->to.id);
                }
            }
            // each closed up as any joint of two wires closes, never a step, in id order once a pass; again until a pass
            // closes none. A joint a bend closed up stood on is the gesture's too, the two having stood on one point; the
            // two neighbours of a bend closed as a fold or as no length are reached, the piece between them new
            for (bool closed = true; closed;)
            {
                closed = false;
                _sort_unique(&named);
                _sort_unique(&reached);
                uint32_t named_length = named.length;
                order.length = 0;
                for (uint32_t at = 0; at < named.length; at++)
                {
                    list_push(&order, named.data[at]);
                }
                for (uint32_t at = 0; at < reached.length; at++)
                {
                    list_push(&order, reached.data[at]);
                }
                _sort_unique(&order);
                for (uint32_t at = 0; at < order.length; at++)
                {
                    uint64_t id = order.data[at];
                    uint64_t neighbours[2] = {};
                    uint64_t under = 0;
                    _untidy_t untidy = _joint(state, id) ? _untidy(state, flow, id, _sorted_holds(named, named_length, id), neighbours, &under) : _untidy_t::tidy;
                    if (untidy == _untidy_t::tidy || !_close_up(&session, id))
                    {
                        continue;
                    }
                    closed = true;
                    if (untidy == _untidy_t::in_line)
                    {
                        continue; // its neighbours' pieces go on the way they went
                    }
                    for (uint32_t side = 0; side < 2; side++)
                    {
                        if (_joint(state, neighbours[side]))
                        {
                            list_push(&reached, neighbours[side]);
                        }
                    }
                    if (_joint(state, under))
                    {
                        list_push(&named, under);
                    }
                }
            }
            list_free(&order);
            list_free(&reached);
            list_free(&named);
            _finish(&session);
        }

        // ---- adds ---------------------------------------------------------------------------

        node_t add_node(graph_t *graph, const node_description_t &description, list_t<edit_t> *edits)
        {
            node_description_t record = description;
            record.id = _next_mint(graph->_state);
            if (!_record_valid(graph->_state, element_t::node, _flat(record)))
            {
                return {};
            }
            _session_t session = _begin(graph, edits);
            record.id = _mint(session.state);
            _add_flat(&session, element_t::node, _flat(record));
            _finish(&session);
            return {record.id};
        }

        port_t add_port(graph_t *graph, const port_description_t &description, list_t<edit_t> *edits)
        {
            port_description_t record = description;
            record.id = _next_mint(graph->_state);
            if (!_record_valid(graph->_state, element_t::port, _flat(record)))
            {
                return {};
            }
            _session_t session = _begin(graph, edits);
            record.id = _mint(session.state);
            record.name = _intern(session.state, description.name);
            record.kind = _intern(session.state, description.kind);
            _add_flat(&session, element_t::port, _flat(record));
            _finish(&session);
            return {record.id};
        }

        joint_t add_joint(graph_t *graph, const joint_description_t &description, list_t<edit_t> *edits)
        {
            joint_description_t record = description;
            record.id = _next_mint(graph->_state);
            if (!_record_valid(graph->_state, element_t::joint, _flat(record)))
            {
                return {};
            }
            _session_t session = _begin(graph, edits);
            record.id = _mint(session.state);
            _add_flat(&session, element_t::joint, _flat(record));
            _finish(&session);
            return {record.id};
        }

        // ---- moves and frames ------------------------------------------------------------------

        // The nodes and joints named, and every frame's members with it, transitively: a set kept as
        // a map on the graph's allocator, given back by the caller. A frame's members are the
        // adjacency's, so a frame named is a walk of what it holds.
        static void _gather(const _graph_t *state, const uint64_t *ids, uint32_t count, map_t<uint64_t, bool> *set)
        {
            list_t<uint64_t> frames = {};
            list_init(&frames, state->allocator);
            for (uint32_t at = 0; at < count; at++)
            {
                const node_description_t *node = _node(state, ids[at]);
                if ((node || _joint(state, ids[at])) && !map_has(set, ids[at]))
                {
                    map_set(set, ids[at], true);
                    if (node && node->is_frame)
                    {
                        list_push(&frames, node->id);
                    }
                }
            }
            for (uint32_t taken = 0; taken < frames.length; taken++)
            {
                const _ids_t *members = _members_at(state, frames.data[taken]);
                for (uint32_t at = 0; members && at < members->count; at++)
                {
                    uint64_t member = _ids_data(members)[at];
                    if (!map_has(set, member))
                    {
                        map_set(set, member, true);
                        const node_description_t *node = _node(state, member);
                        if (node && node->is_frame)
                        {
                            list_push(&frames, member);
                        }
                    }
                }
            }
            list_free(&frames);
        }

        // ---- a drawn path kept square (every run square) ------------------------------------------------
        // Which way a piece runs is `_piece_axis`'s, its stops where they stand, as the removals above read them.

        struct _shift_t // what a record moves by, and the place it is written at: a node's corner, a joint's point
        {
            float64_t dx, dy;
            float64_t x, y;
        };

        // **Where a coordinate that moves lands**: onto the anchor's new one where it equals the anchor's
        // old one, and by the delta otherwise - so what shares the anchor's coordinate keeps sharing it exactly, which
        // `value + (target - value)` does not near an axis's zero. The zero landing anchors nothing: the delta alone.
        struct _landing_t
        {
            uint64_t anchor;
            float64_t from_x, to_x;
            float64_t from_y, to_y;
        };

        static float64_t _landed_x(const _landing_t &landing, float64_t x, float64_t dx) { return landing.anchor && x == landing.from_x ? landing.to_x : x + dx; }

        static float64_t _landed_y(const _landing_t &landing, float64_t y, float64_t dy) { return landing.anchor && y == landing.from_y ? landing.to_y : y + dy; }

        struct _follow_t // where a bend goes, each axis set by the first stop that pulls it
        {
            float64_t x, y;
            bool x_set, y_set;
        };

        // **A jog a move makes**: where a line pulled across reaches a stop it cannot carry - a run's end
        // that stays, or one a delta of its own moves off the line - that stop stands and a joint moves with the line, a jog
        // between: `piece` the line's piece into `end`, `axis` the line's, `across` where the line stands across it now.
        struct _jog_t
        {
            uint64_t end, piece;
            uint32_t axis;
            float64_t across;
        };

        // The delta a run's stop moves by - a port its node's - or null.
        static const _shift_t *_stop_shift(const _graph_t *state, const map_t<uint64_t, _shift_t> &moved, uint64_t stop)
        {
            const port_description_t *port = _port(state, stop);
            return map_get(&moved, port ? port->node.id : stop);
        }

        // Where a stop stands on an axis once the move is written: a joint at its new place, a port where `place` puts it on
        // its node there - exactly, so what follows a port lands on its line as the readings read it.
        static float64_t _moved_along(const _graph_t *state, flow_t flow, const map_t<uint64_t, _shift_t> &moved, uint64_t stop, uint32_t axis)
        {
            const joint_description_t *joint = _joint(state, stop);
            if (joint)
            {
                const _shift_t *shift = map_get(&moved, stop);
                return axis == 1u ? (shift ? shift->x : joint->x) : (shift ? shift->y : joint->y);
            }
            const port_description_t *port = _port(state, stop);
            node_description_t node = *_node(state, port->node.id);
            const _shift_t *shift = map_get(&moved, node.id);
            if (shift)
            {
                node.x = shift->x;
                node.y = shift->y;
            }
            float64_t x = 0.0;
            float64_t y = 0.0;
            _port_at(node, *port, flow, &x, &y);
            return axis == 1u ? x : y;
        }

        // **Whether a run's end moves with a line pulled across it** (the test for an end): a joint
        // every other wire at which leaves it along the pull - each then only stretches - or none does, a loose end. A port
        // stays with its node. A wire the value draws no line for is routed again wherever its end goes, and holds none back.
        static bool _end_follows(const _graph_t *state, flow_t flow, uint64_t end, uint64_t piece, uint32_t axis)
        {
            if (!_joint(state, end))
            {
                return false;
            }
            const _ids_t *held = _wires_at(state, end);
            for (uint32_t at = 0; held && at < held->count; at++)
            {
                const wire_description_t *wire = _wire(state, _ids_data(held)[at]);
                if (wire->id == piece || wire->shape != shape_t::straight)
                {
                    continue;
                }
                if (_piece_axis(state, flow, end, wire->from.id == end ? wire->to.id : wire->from.id) != 3u - axis)
                {
                    return false;
                }
            }
            return true;
        }

        // The pull of the stop the run's offsets count from, which moves, out one way along the run: the bend beside it follows
        // across their segment by the part of the delta across it, and where that bend is in line - its two pieces on one
        // axis - so does the next, along the line through every such bend, to the first bend that is not,
        // which follows and slides along its other piece as any follower does. **What the line takes across is one
        // coordinate**: where the pulling stop now stands - a joint's written one, a port's new place on its
        // node - which the line shares, being on its axis, and keeps sharing exactly. **Where the line reaches a stop it
        // cannot carry, a jog** (in place of a slant): the run's end that stays, unless every other wire at it
        // leaves along the pull and it moves with the line (`_end_follows`); and a stop moved by a delta of its own off the
        // line - the line follows the first stop that pulls it in the run's order from its `from` end, as `_square_run`
        // pulls them, and the one further along makes its jog as an end that stands. A stop moved by the same delta as this
        // one stops the pull before it and makes nothing.
        static void _square_line(const _graph_t *state, flow_t flow, const map_t<uint64_t, _shift_t> &moved, const _around_t &run, int32_t way, const _shift_t &shift,
                                 map_t<uint64_t, _follow_t> *follows, list_t<_jog_t> *jogs)
        {
            uint32_t axis = _stop(run, way) ? _piece_axis(state, flow, _stop(run, 0), _stop(run, way)) : 0u; // nothing out past an open run's end
            if (!axis)
            {
                return; // a slanted segment, or one of no length, has no axis to follow across
            }
            float64_t across = _moved_along(state, flow, moved, _stop(run, 0), 3u - axis);
            int32_t reach = 0;
            for (int32_t step = 1;; step++)
            {
                uint64_t stop = _stop(run, way * step);
                uint64_t into = _piece(run, way > 0 ? step - 1 : -step); // the line's piece into `stop`
                const _shift_t *other = _stop_shift(state, moved, stop);
                if (other)
                {
                    bool own = other->dx != shift.dx || other->dy != shift.dy;
                    if (way > 0 && !run.ring && own && _moved_along(state, flow, moved, stop, 3u - axis) != across)
                    {
                        list_push(jogs, _jog_t{stop, into, axis, across});
                    }
                    break;
                }
                uint64_t beyond = _stop(run, way * (step + 1));
                if (!beyond)
                {
                    if (_end_follows(state, flow, stop, into, axis))
                    {
                        reach = step; // a loose end, a junction whose others leave along the pull: it moves with the line
                    }
                    else if (_stop_along(state, flow, stop, 3u - axis) != across)
                    {
                        list_push(jogs, _jog_t{stop, into, axis, across});
                    }
                    break;
                }
                reach = step;
                if (_piece_axis(state, flow, stop, beyond) != axis)
                {
                    break; // no bend in line: it follows, and the pull stops
                }
            }
            for (int32_t step = 1; step <= reach; step++)
            {
                const joint_description_t *bend = _joint(state, _stop(run, way * step));
                _follow_t *follow = map_get(follows, bend->id);
                _follow_t next = follow ? *follow : _follow_t{bend->x, bend->y, false, false};
                if ((axis & 1u) && !next.y_set)
                {
                    next.y = across;
                    next.y_set = true;
                }
                if ((axis & 2u) && !next.x_set)
                {
                    next.x = across;
                    next.x_set = true;
                }
                map_set(follows, bend->id, next);
            }
        }

        // One run's bends: its stops in order - its ends and its bends between, a ring's first again last - and its pieces.
        static void _square_run(const _graph_t *state, flow_t flow, const map_t<uint64_t, _shift_t> &moved, const _landing_t &landing, const list_t<uint64_t> &stops,
                                const list_t<uint64_t> &wires, map_t<uint64_t, _follow_t> *follows, list_t<_jog_t> *jogs)
        {
            uint32_t count = stops.length;
            if (count < 2)
            {
                return; // a run of one piece pulls too, to its far end
            }
            _around_t run = {&stops, &wires, 0, _bend(state, stops.data[0])};
            const _shift_t *head = run.ring ? nullptr : _stop_shift(state, moved, stops.data[0]);
            const _shift_t *tail = run.ring ? nullptr : _stop_shift(state, moved, stops.data[count - 1]);
            if (head && tail && head->dx == tail->dx && head->dy == tail->dy)
            {
                // both ends by one delta: whole - but a joint end's written coordinate first, along its line, which the
                // bends there share exactly, and every axis left by the delta as it lands
                for (uint32_t end = 0; end < 2; end++)
                {
                    run.at = end ? (int32_t)count - 1 : 0;
                    if (_joint(state, stops.data[run.at]))
                    {
                        _square_line(state, flow, moved, run, end ? -1 : 1, end ? *tail : *head, follows, jogs);
                    }
                }
                for (uint32_t at = 1; at + 1 < count; at++)
                {
                    const joint_description_t *bend = _joint(state, stops.data[at]);
                    if (map_has(&moved, bend->id))
                    {
                        continue;
                    }
                    _follow_t *follow = map_get(follows, bend->id);
                    _follow_t next = follow ? *follow : _follow_t{bend->x, bend->y, false, false};
                    next.x = next.x_set ? next.x : _landed_x(landing, bend->x, head->dx);
                    next.y = next.y_set ? next.y : _landed_y(landing, bend->y, head->dy);
                    next.x_set = true;
                    next.y_set = true;
                    map_set(follows, bend->id, next);
                }
                return;
            }
            // each stop that moves - an end, or a bend named - pulls the bends beside it, either way, round a ring too
            for (uint32_t at = 0; at < (run.ring ? count - 1 : count); at++)
            {
                const _shift_t *shift = _stop_shift(state, moved, stops.data[at]);
                run.at = (int32_t)at;
                for (int32_t way = -1; shift && way <= 1; way += 2)
                {
                    _square_line(state, flow, moved, run, way, *shift, follows, jogs);
                }
            }
        }

        // Where the bends of the runs that `movers` touch go, by joint id, under `moved` - each node's and joint's own delta and
        // written place, before any is applied - and `landing`: a node's runs through its ports, a joint's through it. And the
        // jogs the move makes, to be made once every place is written.
        static void _square_follows(const _graph_t *state, flow_t flow, const map_t<uint64_t, _shift_t> &moved, const _landing_t &landing, const list_t<uint64_t> &movers,
                                    map_t<uint64_t, _follow_t> *follows, list_t<_jog_t> *jogs)
        {
            map_t<uint64_t, bool> walked = {};
            map_init(&walked, state->allocator);
            list_t<uint64_t> endpoints = {};
            list_t<uint64_t> wires = {};
            list_t<uint64_t> stops = {};
            list_init(&endpoints, state->allocator);
            list_init(&wires, state->allocator);
            list_init(&stops, state->allocator);
            for (uint32_t index = 0; index < movers.length; index++)
            {
                endpoints.length = 0;
                if (_node(state, movers.data[index]))
                {
                    _copy_ids(_ports_at(state, movers.data[index]), &endpoints);
                }
                else
                {
                    list_push(&endpoints, movers.data[index]);
                }
                for (uint32_t at = 0; at < endpoints.length; at++)
                {
                    const _ids_t *held = _wires_at(state, endpoints.data[at]);
                    for (uint32_t wire = 0; held && wire < held->count; wire++)
                    {
                        uint64_t id = _ids_data(held)[wire];
                        run_t run = {};
                        wires.length = 0;
                        stops.length = 0;
                        if (map_has(&walked, id) || !_run_walk(state, id, &wires, &stops, &run))
                        {
                            continue;
                        }
                        for (uint32_t piece = 0; piece < wires.length; piece++)
                        {
                            map_set(&walked, wires.data[piece], true);
                        }
                        _square_run(state, flow, moved, landing, stops, wires, follows, jogs);
                    }
                }
            }
            list_free(&endpoints);
            list_free(&wires);
            list_free(&stops);
            map_free(&walked);
        }

        static uint64_t _endpoint_frame(const _graph_t *state, uint64_t endpoint);

        // **The jogs made**, once every place is written: at each, the end stays where it stands and a
        // joint goes where the line now meets the end's across - at a port behind a lead that stands, a lead's length out
        // along the port's normal (`ORTHOGONAL_LEAD`). The joints first, so the wires changed and made after them name joints
        // that are there; then the line's piece moved off the end onto the joint that moves, and the new pieces between,
        // the run's way round: each record touched once.
        static void _make_jogs(_session_t *session, flow_t flow, const list_t<_jog_t> &jogs)
        {
            _graph_t *state = session->state;
            for (uint32_t index = 0; index < jogs.length; index++)
            {
                const _jog_t &jog = jogs.data[index];
                float64_t end_x = 0.0;
                float64_t end_y = 0.0;
                side_t side = side_t::automatic;
                const port_description_t *port = _port(state, jog.end);
                if (port)
                {
                    _port_at(*_node(state, port->node.id), *port, flow, &end_x, &end_y, &side);
                }
                else
                {
                    _stop_at(state, flow, jog.end, &end_x, &end_y);
                }
                float64_t lead = (float64_t)ORTHOGONAL_LEAD;
                float64_t lead_x = end_x + (side == side_t::left ? -lead : (side == side_t::right ? lead : 0.0));
                float64_t lead_y = end_y + (side == side_t::top ? -lead : (side == side_t::bottom ? lead : 0.0));
                uint64_t frame = _endpoint_frame(state, jog.end);
                uint64_t chain[3] = {jog.end, 0, 0};
                uint32_t length = 1;
                if (port)
                {
                    joint_description_t stands = {};
                    stands.id = _mint(state);
                    stands.x = lead_x;
                    stands.y = lead_y;
                    stands.frame = node_t{frame};
                    _add_flat(session, element_t::joint, _flat(stands));
                    chain[length++] = stands.id;
                }
                joint_description_t moves = {};
                moves.id = _mint(state);
                moves.x = jog.axis == 1u ? lead_x : jog.across;
                moves.y = jog.axis == 1u ? jog.across : lead_y;
                moves.frame = node_t{frame};
                _add_flat(session, element_t::joint, _flat(moves));
                chain[length++] = moves.id;
                wire_description_t *piece = _wire(state, jog.piece);
                bool from_end = piece->from.id == jog.end;
                wire_description_t after = *piece;
                if (from_end)
                {
                    after.from = endpoint_t{moves.id};
                }
                else
                {
                    after.to = endpoint_t{moves.id};
                }
                _change_wire(session, piece, after);
                for (uint32_t link = 0; link + 1 < length; link++)
                {
                    wire_description_t made = {};
                    made.id = _mint(state);
                    made.from = endpoint_t{from_end ? chain[link] : chain[link + 1]};
                    made.to = endpoint_t{from_end ? chain[link + 1] : chain[link]};
                    made.shape = shape_t::straight;
                    _add_flat(session, element_t::wire, _flat(made));
                }
            }
        }

        // The ids the jogs mint: at a port a joint that stands, a joint that moves and the two pieces between; at a
        // joint the joint that moves and its piece.
        static uint64_t _jog_ids(const _graph_t *state, const list_t<_jog_t> &jogs)
        {
            uint64_t ids = 0;
            for (uint32_t index = 0; index < jogs.length; index++)
            {
                ids += _port(state, jogs.data[index].end) ? 4u : 2u;
            }
            return ids;
        }

        // What `move` and `move_to` share: the records named and their frames' members by dx, dy, each
        // coordinate as `landing` lands it, and the runs they touch kept square - their jogs made last. False,
        // nothing changed, where the landing's anchor is not among what moves.
        static bool _move(graph_t *graph, const uint64_t *ids, uint32_t count, float64_t dx, float64_t dy, const _landing_t &landing, flow_t flow, list_t<edit_t> *edits)
        {
            _session_t session = _begin(graph, edits);
            _graph_t *state = session.state;
            map_t<uint64_t, bool> set = {};
            map_init(&set, state->allocator);
            _gather(state, ids, count, &set);
            if (landing.anchor && !map_has(&set, landing.anchor))
            {
                map_free(&set);
                return false;
            }
            map_t<uint64_t, _shift_t> moved = {};
            map_t<uint64_t, _follow_t> follows = {};
            list_t<uint64_t> movers = {};
            list_t<_jog_t> jogs = {};
            map_init(&moved, state->allocator);
            map_init(&follows, state->allocator);
            list_init(&movers, state->allocator);
            list_init(&jogs, state->allocator);
            for (uint32_t index = 0; index < state->nodes.length; index++)
            {
                const node_description_t &node = state->nodes.data[index];
                if (node.id && map_has(&set, node.id))
                {
                    list_push(&movers, node.id);
                    map_set(&moved, node.id, _shift_t{dx, dy, _landed_x(landing, node.x, dx), _landed_y(landing, node.y, dy)});
                }
            }
            for (uint32_t index = 0; index < state->joints.length; index++)
            {
                const joint_description_t &joint = state->joints.data[index];
                if (joint.id && map_has(&set, joint.id))
                {
                    list_push(&movers, joint.id);
                    map_set(&moved, joint.id, _shift_t{dx, dy, _landed_x(landing, joint.x, dx), _landed_y(landing, joint.y, dy)});
                }
            }
            _square_follows(state, flow, moved, landing, movers, &follows, &jogs);
            bool room = _room(state, _jog_ids(state, jogs)); // a spent counter: the move refused whole, nothing changed
            if (!room)
            {
                list_free(&jogs);
                list_free(&movers);
                map_free(&follows);
                map_free(&moved);
                map_free(&set);
                return false;
            }
            for (uint32_t index = 0; index < state->nodes.length; index++)
            {
                node_description_t *node = &state->nodes.data[index];
                if (node->id && map_has(&set, node->id))
                {
                    node_description_t after = *node;
                    after.x = _landed_x(landing, node->x, dx);
                    after.y = _landed_y(landing, node->y, dy);
                    _change_node(&session, node, after);
                }
            }
            for (uint32_t index = 0; index < state->joints.length; index++)
            {
                joint_description_t *joint = &state->joints.data[index];
                const _follow_t *follow = joint->id ? map_get(&follows, joint->id) : nullptr;
                if (joint->id && (map_has(&set, joint->id) || follow))
                {
                    joint_description_t after = *joint;
                    after.x = follow ? follow->x : _landed_x(landing, joint->x, dx);
                    after.y = follow ? follow->y : _landed_y(landing, joint->y, dy);
                    _change_joint(&session, joint, after);
                }
            }
            _make_jogs(&session, flow, jogs);
            list_free(&jogs);
            list_free(&movers);
            map_free(&follows);
            map_free(&moved);
            map_free(&set);
            _finish(&session);
            return true;
        }

        void move(graph_t *graph, const uint64_t *ids, uint32_t count, float64_t dx, float64_t dy, flow_t flow, list_t<edit_t> *edits)
        {
            if (graph->_state && count && isfinite(dx) && isfinite(dy))
            {
                _move(graph, ids, count, dx, dy, {}, flow, edits);
            }
        }

        bool move_to(graph_t *graph, const uint64_t *ids, uint32_t count, uint64_t anchor, float64_t x, float64_t y, flow_t flow, list_t<edit_t> *edits)
        {
            const _graph_t *state = graph->_state;
            if (!state || !count || !isfinite(x) || !isfinite(y))
            {
                return false;
            }
            const node_description_t *node = _node(state, anchor);
            const joint_description_t *joint = node ? nullptr : _joint(state, anchor);
            if (!node && !joint)
            {
                return false; // a port, a wire or nothing: no place of its own to stand at
            }
            float64_t from_x = node ? node->x : joint->x;
            float64_t from_y = node ? node->y : joint->y;
            return _move(graph, ids, count, x - from_x, y - from_y, _landing_t{anchor, from_x, x, from_y, y}, flow, edits);
        }

        void carried(const graph_t &graph, const uint64_t *ids, uint32_t count, flow_t flow, list_t<uint64_t> *out)
        {
            const _graph_t *state = graph._state;
            if (!state || !count)
            {
                return;
            }
            map_t<uint64_t, bool> set = {};
            map_t<uint64_t, _shift_t> moved = {};
            map_t<uint64_t, _follow_t> follows = {};
            list_t<uint64_t> movers = {};
            list_t<uint64_t> taken = {};
            list_t<_jog_t> jogs = {}; // what a move would make: no record yet, nothing carried
            map_init(&set, state->allocator);
            map_init(&moved, state->allocator);
            map_init(&follows, state->allocator);
            list_init(&movers, state->allocator);
            list_init(&taken, state->allocator);
            list_init(&jogs, state->allocator);
            _gather(state, ids, count, &set);
            for (uint32_t slot = 0; map_next(&set, &slot); slot++)
            {
                uint64_t id = set.keys[slot];
                list_push(&movers, id);
                list_push(&taken, id);
                map_set(&moved, id, _shift_t{1.0, 1.0, 0.0, 0.0}); // across both axes: every follower on either, wherever it goes
            }
            _square_follows(state, flow, moved, {}, movers, &follows, &jogs);
            for (uint32_t slot = 0; map_next(&follows, &slot); slot++)
            {
                if (follows.values[slot].x_set || follows.values[slot].y_set)
                {
                    list_push(&taken, follows.keys[slot]);
                }
            }
            _sort_unique(&taken);
            for (uint32_t at = 0; at < taken.length; at++)
            {
                list_push(out, taken.data[at]);
            }
            list_free(&jogs);
            list_free(&taken);
            list_free(&movers);
            map_free(&follows);
            map_free(&moved);
            map_free(&set);
        }

        void _place(graph_t *graph, const separation_move_t *places, uint32_t count, flow_t flow, list_t<edit_t> *edits)
        {
            if (!graph->_state || !count)
            {
                return;
            }
            _session_t session = _begin(graph, edits);
            _graph_t *state = session.state;
            // the runs kept square as a move keeps them, each place by its own delta - and what follows a joint on that
            // joint's place as written; a line two places pull apart follows the first and jogs at the other
            map_t<uint64_t, _shift_t> moved = {};
            map_t<uint64_t, _follow_t> follows = {};
            list_t<uint64_t> movers = {};
            list_t<_jog_t> jogs = {};
            map_init(&moved, state->allocator);
            map_init(&follows, state->allocator);
            list_init(&movers, state->allocator);
            list_init(&jogs, state->allocator);
            for (uint32_t index = 0; index < count; index++)
            {
                const node_description_t *node = _node(state, places[index].id);
                const joint_description_t *joint = node ? nullptr : _joint(state, places[index].id);
                if (node || joint)
                {
                    list_push(&movers, places[index].id);
                    map_set(&moved, places[index].id,
                            _shift_t{places[index].x - (node ? node->x : joint->x), places[index].y - (node ? node->y : joint->y), places[index].x, places[index].y});
                }
            }
            _square_follows(state, flow, moved, {}, movers, &follows, &jogs);
            if (!_room(state, _jog_ids(state, jogs))) // a spent counter: the places refused whole, nothing changed
            {
                list_free(&jogs);
                list_free(&movers);
                map_free(&follows);
                map_free(&moved);
                return;
            }
            for (uint32_t index = 0; index < count; index++)
            {
                const separation_move_t &place = places[index];
                node_description_t *node = _node(state, place.id);
                if (node)
                {
                    node_description_t after = *node;
                    after.x = place.x;
                    after.y = place.y;
                    if (node->is_frame)
                    {
                        after.width = place.width;
                        after.height = place.height;
                    }
                    _change_node(&session, node, after);
                    continue;
                }
                joint_description_t *joint = _joint(state, place.id);
                if (joint)
                {
                    joint_description_t after = *joint;
                    after.x = place.x;
                    after.y = place.y;
                    _change_joint(&session, joint, after);
                }
            }
            for (uint32_t index = 0; index < state->joints.length; index++)
            {
                joint_description_t *joint = &state->joints.data[index];
                const _follow_t *follow = joint->id && !map_has(&moved, joint->id) ? map_get(&follows, joint->id) : nullptr;
                if (follow)
                {
                    joint_description_t after = *joint;
                    after.x = follow->x;
                    after.y = follow->y;
                    _change_joint(&session, joint, after);
                }
            }
            _make_jogs(&session, flow, jogs);
            list_free(&jogs);
            list_free(&movers);
            map_free(&follows);
            map_free(&moved);
            _finish(&session);
        }

        // ---- alignment --------------------------------------------------------

        struct _item_t // an item lined up: a node's or a frame's footprint, a joint's point
        {
            uint64_t id;
            float64_t x, y, width, height;
        };

        // The items named, in id order: nodes and joints, each once, but none whose frame is named at any depth - it moves
        // with that frame.
        static void _items(const _graph_t *state, const uint64_t *ids, uint32_t count, list_t<_item_t> *out)
        {
            list_t<uint64_t> sorted = {};
            list_init(&sorted, state->allocator, count);
            map_t<uint64_t, bool> named = {};
            map_init(&named, state->allocator);
            for (uint32_t at = 0; at < count; at++)
            {
                if (_node(state, ids[at]) || _joint(state, ids[at]))
                {
                    list_push(&sorted, ids[at]);
                    map_set(&named, ids[at], true);
                }
            }
            _sort_unique(&sorted);
            for (uint32_t at = 0; at < sorted.length; at++)
            {
                const node_description_t *node = _node(state, sorted.data[at]);
                const joint_description_t *joint = node ? nullptr : _joint(state, sorted.data[at]);
                bool carried = false;
                uint64_t frame = node ? node->frame.id : joint->frame.id;
                for (uint32_t step = 0; frame && !carried && step <= state->nodes.length; step++)
                {
                    carried = map_has(&named, frame);
                    frame = _node(state, frame)->frame.id;
                }
                if (!carried)
                {
                    list_push(out, node ? _item_t{node->id, node->x, node->y, (float64_t)node->width, (float64_t)node->height} : _item_t{joint->id, joint->x, joint->y, 0.0, 0.0});
                }
            }
            map_free(&named);
            list_free(&sorted);
        }

        // Each item put at its own place - `x`, `y` its corner - with what its frame holds carried by the same delta, the item
        // the anchor of it all: a coordinate equal to the item's lands on the item's new one. The separation's
        // places, made as one session.
        static void _items_place(graph_t *graph, const list_t<_item_t> &items, const list_t<float64_t> &x, const list_t<float64_t> &y, flow_t flow, list_t<edit_t> *edits)
        {
            _graph_t *state = graph->_state;
            list_t<separation_move_t> places = {};
            list_t<uint64_t> carried = {};
            map_t<uint64_t, bool> set = {};
            list_init(&places, state->allocator);
            list_init(&carried, state->allocator);
            map_init(&set, state->allocator);
            for (uint32_t index = 0; index < items.length; index++)
            {
                const _item_t &item = items.data[index];
                float64_t dx = x.data[index] - item.x;
                float64_t dy = y.data[index] - item.y;
                if (dx == 0.0 && dy == 0.0)
                {
                    continue;
                }
                _landing_t landing = {item.id, item.x, x.data[index], item.y, y.data[index]};
                map_clear(&set);
                _gather(state, &item.id, 1, &set);
                carried.length = 0;
                for (uint32_t slot = 0; map_next(&set, &slot); slot++)
                {
                    list_push(&carried, set.keys[slot]);
                }
                _sort_unique(&carried);
                for (uint32_t at = 0; at < carried.length; at++)
                {
                    uint64_t id = carried.data[at];
                    const node_description_t *node = _node(state, id);
                    const joint_description_t *joint = node ? nullptr : _joint(state, id);
                    float64_t from_x = node ? node->x : joint->x;
                    float64_t from_y = node ? node->y : joint->y;
                    separation_move_t place = {id, _landed_x(landing, from_x, dx), _landed_y(landing, from_y, dy), node ? node->width : 0.0f, node ? node->height : 0.0f};
                    list_push(&places, place);
                }
            }
            _place(graph, places.data, places.length, flow, edits);
            map_free(&set);
            list_free(&carried);
            list_free(&places);
        }

        void align(graph_t *graph, const uint64_t *ids, uint32_t count, alignment_t alignment, flow_t flow, list_t<edit_t> *edits)
        {
            if (!graph->_state || count < 2)
            {
                return;
            }
            _graph_t *state = graph->_state;
            list_t<_item_t> items = {};
            list_t<float64_t> x = {};
            list_t<float64_t> y = {};
            list_init(&items, state->allocator);
            list_init(&x, state->allocator);
            list_init(&y, state->allocator);
            _items(state, ids, count, &items);
            if (items.length >= 2)
            {
                // the selection's own bounds: its extreme edges, and its centre and middle
                float64_t left = items.data[0].x;
                float64_t top = items.data[0].y;
                float64_t right = items.data[0].x + items.data[0].width;
                float64_t bottom = items.data[0].y + items.data[0].height;
                for (uint32_t index = 1; index < items.length; index++)
                {
                    const _item_t &item = items.data[index];
                    left = minimum(left, item.x);
                    top = minimum(top, item.y);
                    right = maximum(right, item.x + item.width);
                    bottom = maximum(bottom, item.y + item.height);
                }
                float64_t center = left + (right - left) * 0.5;
                float64_t middle = top + (bottom - top) * 0.5;
                for (uint32_t index = 0; index < items.length; index++)
                {
                    const _item_t &item = items.data[index];
                    float64_t to_x = item.x;
                    float64_t to_y = item.y;
                    switch (alignment)
                    {
                    case alignment_t::left:
                        to_x = left;
                        break;
                    case alignment_t::center:
                        to_x = center - item.width * 0.5;
                        break;
                    case alignment_t::right:
                        to_x = right - item.width;
                        break;
                    case alignment_t::top:
                        to_y = top;
                        break;
                    case alignment_t::middle:
                        to_y = middle - item.height * 0.5;
                        break;
                    case alignment_t::bottom:
                        to_y = bottom - item.height;
                        break;
                    }
                    list_push(&x, to_x);
                    list_push(&y, to_y);
                }
                _items_place(graph, items, x, y, flow, edits);
            }
            list_free(&items);
            list_free(&x);
            list_free(&y);
        }

        // The items in the order of their left edges, ties by top edges and then by size; and the same down.
        static int _items_across(const void *first, const void *second)
        {
            const _item_t &a = *(const _item_t *)first;
            const _item_t &b = *(const _item_t *)second;
            const float64_t keys[4][2] = {{a.x, b.x}, {a.y, b.y}, {a.width, b.width}, {a.height, b.height}};
            for (uint32_t key = 0; key < 4; key++)
            {
                if (keys[key][0] != keys[key][1])
                {
                    return keys[key][0] < keys[key][1] ? -1 : 1;
                }
            }
            return 0;
        }

        static int _items_down(const void *first, const void *second)
        {
            const _item_t &a = *(const _item_t *)first;
            const _item_t &b = *(const _item_t *)second;
            const float64_t keys[4][2] = {{a.y, b.y}, {a.x, b.x}, {a.height, b.height}, {a.width, b.width}};
            for (uint32_t key = 0; key < 4; key++)
            {
                if (keys[key][0] != keys[key][1])
                {
                    return keys[key][0] < keys[key][1] ? -1 : 1;
                }
            }
            return 0;
        }

        void distribute(graph_t *graph, const uint64_t *ids, uint32_t count, axis_t axis, flow_t flow, list_t<edit_t> *edits)
        {
            if (!graph->_state || count < 3)
            {
                return;
            }
            _graph_t *state = graph->_state;
            list_t<_item_t> items = {};
            list_t<float64_t> x = {};
            list_t<float64_t> y = {};
            list_init(&items, state->allocator);
            list_init(&x, state->allocator);
            list_init(&y, state->allocator);
            _items(state, ids, count, &items);
            if (items.length >= 3)
            {
                bool across = axis == axis_t::across;
                qsort(items.data, items.length, sizeof(_item_t), across ? _items_across : _items_down);
                // the first and the last stand; the rest spaced between the first's start and the last's end
                const _item_t &first = items.data[0];
                const _item_t &last = items.data[items.length - 1];
                float64_t sizes = 0.0;
                for (uint32_t index = 0; index < items.length; index++)
                {
                    sizes += across ? items.data[index].width : items.data[index].height;
                }
                float64_t span = across ? last.x + last.width - first.x : last.y + last.height - first.y;
                float64_t gap = (span - sizes) / (float64_t)(items.length - 1);
                float64_t cursor = across ? first.x + first.width + gap : first.y + first.height + gap;
                for (uint32_t index = 0; index < items.length; index++)
                {
                    const _item_t &item = items.data[index];
                    bool stands = index == 0 || index + 1 == items.length;
                    list_push(&x, across && !stands ? cursor : item.x);
                    list_push(&y, !across && !stands ? cursor : item.y);
                    if (!stands)
                    {
                        cursor += (across ? item.width : item.height) + gap;
                    }
                }
                _items_place(graph, items, x, y, flow, edits);
            }
            list_free(&items);
            list_free(&x);
            list_free(&y);
        }

        bool set_frame(graph_t *graph, const uint64_t *ids, uint32_t count, node_t frame, list_t<edit_t> *edits)
        {
            const _graph_t *state = graph->_state;
            if (!state || !_frame_valid(state, 0, frame.id))
            {
                return false;
            }
            for (uint32_t index = 0; index < count; index++)
            {
                if (_node(state, ids[index]) && !_frame_valid(state, ids[index], frame.id))
                {
                    return false;
                }
            }
            _session_t session = _begin(graph, edits);
            map_t<uint64_t, bool> set = {};
            map_init(&set, session.state->allocator);
            for (uint32_t index = 0; index < count; index++)
            {
                map_set(&set, ids[index], true);
            }
            for (uint32_t index = 0; index < session.state->nodes.length; index++)
            {
                node_description_t *node = &session.state->nodes.data[index];
                if (node->id && map_has(&set, node->id))
                {
                    node_description_t after = *node;
                    after.frame = frame;
                    _change_node(&session, node, after);
                }
            }
            for (uint32_t index = 0; index < session.state->joints.length; index++)
            {
                joint_description_t *joint = &session.state->joints.data[index];
                if (joint->id && map_has(&set, joint->id))
                {
                    joint_description_t after = *joint;
                    after.frame = frame;
                    _change_joint(&session, joint, after);
                }
            }
            map_free(&set);
            _finish(&session);
            return true;
        }

        // ---- a node's fields ---------------------------------------------------------------------

        static bool _node_edit(graph_t *graph, node_t node, const node_description_t &after, list_t<edit_t> *edits)
        {
            if (!_record_valid(graph->_state, element_t::node, _flat(after)))
            {
                return false;
            }
            _session_t session = _begin(graph, edits);
            _change_node(&session, _node(session.state, node.id), after);
            _finish(&session);
            return true;
        }

        // The frame's footprint whole and nothing else: its members stay where they stand, which is
        // what a frame resized by its left or top edge is - its corner moves and what it holds does
        // not, where `move` would take the members with it.
        bool resize(graph_t *graph, node_t frame, float64_t x, float64_t y, float32_t width, float32_t height, list_t<edit_t> *edits)
        {
            const node_description_t *record = _node(graph->_state, frame.id);
            if (!record || !record->is_frame)
            {
                return false;
            }
            node_description_t after = *record;
            after.x = x;
            after.y = y;
            after.width = width;
            after.height = height;
            return _node_edit(graph, frame, after, edits);
        }

        bool set_collapsed(graph_t *graph, node_t node, bool collapsed, list_t<edit_t> *edits)
        {
            const node_description_t *record = _node(graph->_state, node.id);
            if (!record)
            {
                return false;
            }
            node_description_t after = *record;
            after.collapsed = collapsed;
            return _node_edit(graph, node, after, edits);
        }

        bool set_turn(graph_t *graph, node_t node, rotation_t turn, bool mirror, list_t<edit_t> *edits)
        {
            const node_description_t *record = _node(graph->_state, node.id);
            if (!record)
            {
                return false;
            }
            node_description_t after = *record;
            after.turn = turn;
            after.mirror = mirror;
            return _node_edit(graph, node, after, edits);
        }

        bool set_outline(graph_t *graph, node_t node, outline_t outline, list_t<edit_t> *edits)
        {
            const node_description_t *record = _node(graph->_state, node.id);
            if (!record)
            {
                return false;
            }
            node_description_t after = *record;
            after.outline = outline;
            return _node_edit(graph, node, after, edits); // a frame refused by the one rule: its members are its body
        }

        bool set_pinned(graph_t *graph, node_t node, bool pinned, list_t<edit_t> *edits)
        {
            const node_description_t *record = _node(graph->_state, node.id);
            if (!record)
            {
                return false;
            }
            node_description_t after = *record;
            after.pinned = pinned;
            return _node_edit(graph, node, after, edits);
        }

        // ---- a port's fields ---------------------------------------------------------------------

        bool set_port(graph_t *graph, port_t port, const port_description_t &description, list_t<edit_t> *edits)
        {
            const port_description_t *record = _port(graph->_state, port.id);
            if (!record || !description.name || !description.name[0])
            {
                return false;
            }
            _graph_t *state = graph->_state;
            port_description_t after = *record;
            after.side = description.side;
            after.placement = description.placement;
            after.direction = description.direction;
            after.capacity = description.capacity;
            // a name and a kind compared as text, so asking the same again interns nothing
            after.name = strcmp(record->name, description.name) == 0 ? record->name : nullptr;
            const char *kind = description.kind && description.kind[0] ? description.kind : nullptr;
            bool same_kind = (!kind && !record->kind) || (kind && record->kind && strcmp(kind, record->kind) == 0);
            after.kind = same_kind ? record->kind : nullptr;
            element_description_t check = _flat(after);
            check.name = after.name ? after.name : description.name;
            if (!_record_valid(state, element_t::port, check))
            {
                return false;
            }
            _session_t session = _begin(graph, edits);
            if (!after.name)
            {
                after.name = _intern(session.state, description.name);
            }
            if (!same_kind)
            {
                after.kind = _intern(session.state, kind);
            }
            _change_port(&session, _port(session.state, port.id), after);
            _finish(&session);
            return true;
        }

        bool set_offset(graph_t *graph, port_t port, float32_t offset, list_t<edit_t> *edits)
        {
            const port_description_t *record = _port(graph->_state, port.id);
            if (!record || record->placement != placement_t::at)
            {
                return false; // a row or spaced port's offset is the view's to write back
            }
            port_description_t after = *record;
            after.offset = offset;
            if (!_record_valid(graph->_state, element_t::port, _flat(after)))
            {
                return false;
            }
            _session_t session = _begin(graph, edits);
            _change_port(&session, _port(session.state, port.id), after);
            _finish(&session);
            return true;
        }

        // ---- wires ------------------------------------------------------------------------------

        connection_t can_connect(const graph_t &graph, endpoint_t from, endpoint_t to)
        {
            return graph._state ? _wire_valid(graph._state, from, to, 0, 0) : connection_t::missing;
        }

        wire_t connect(graph_t *graph, endpoint_t from, endpoint_t to, shape_t shape, list_t<edit_t> *edits)
        {
            wire_description_t record = {};
            record.id = _next_mint(graph->_state);
            record.from = from;
            record.to = to;
            record.shape = shape;
            _wire_orient(graph->_state, &record.from, &record.to);
            if (!_record_valid(graph->_state, element_t::wire, _flat(record)))
            {
                return {};
            }
            _session_t session = _begin(graph, edits);
            record.id = _mint(session.state);
            _add_flat(&session, element_t::wire, _flat(record));
            _finish(&session);
            return {record.id};
        }

        // The ends a wire would have with one of them moved.
        static void _reconnected(const wire_description_t &record, wire_end_t end, endpoint_t endpoint, endpoint_t *from, endpoint_t *to)
        {
            *from = end == wire_end_t::from ? endpoint : record.from;
            *to = end == wire_end_t::to ? endpoint : record.to;
        }

        connection_t can_reconnect(const graph_t &graph, wire_t wire, wire_end_t end, endpoint_t endpoint)
        {
            const wire_description_t *record = _wire(graph._state, wire.id);
            if (!record)
            {
                return connection_t::missing;
            }
            endpoint_t from = {};
            endpoint_t to = {};
            _reconnected(*record, end, endpoint, &from, &to);
            return _wire_valid(graph._state, from, to, wire.id, 0);
        }

        bool reconnect(graph_t *graph, wire_t wire, wire_end_t end, endpoint_t endpoint, list_t<edit_t> *edits)
        {
            if (can_reconnect(*graph, wire, end, endpoint) != connection_t::connects)
            {
                return false;
            }
            _session_t session = _begin(graph, edits);
            wire_description_t *record = _wire(session.state, wire.id);
            wire_description_t after = *record;
            _reconnected(*record, end, endpoint, &after.from, &after.to);
            _wire_orient(session.state, &after.from, &after.to);
            _change_wire(&session, record, after);
            _finish(&session);
            return true;
        }

        bool set_shape(graph_t *graph, wire_t wire, shape_t shape, list_t<edit_t> *edits)
        {
            const wire_description_t *record = _wire(graph->_state, wire.id);
            if (!record)
            {
                return false;
            }
            wire_description_t after = *record;
            after.shape = shape;
            if (!_record_valid(graph->_state, element_t::wire, _flat(after)))
            {
                return false;
            }
            _session_t session = _begin(graph, edits);
            _change_wire(&session, _wire(session.state, wire.id), after);
            _finish(&session);
            return true;
        }

        joint_t split(graph_t *graph, wire_t wire, float64_t x, float64_t y, list_t<edit_t> *edits)
        {
            if (!_wire(graph->_state, wire.id) || !isfinite(x) || !isfinite(y) || !_room(graph->_state, 2))
            {
                return {};
            }
            _session_t session = _begin(graph, edits);
            _graph_t *state = session.state;
            // the joint first, so the wire changed after it names a joint that is there
            joint_description_t joint = {};
            joint.id = _mint(state);
            joint.x = x;
            joint.y = y;
            _add_flat(&session, element_t::joint, _flat(joint));
            wire_description_t *record = _wire(state, wire.id);
            endpoint_t far = record->to;
            shape_t shape = record->shape;
            wire_description_t after = *record;
            after.to = endpoint_t{joint.id};
            _change_wire(&session, record, after);
            wire_description_t second = {};
            second.id = _mint(state);
            second.from = endpoint_t{joint.id};
            second.to = far;
            second.shape = shape;
            _add_flat(&session, element_t::wire, _flat(second));
            _finish(&session);
            return {joint.id};
        }

        // ---- a route owned, and released -------------------------------------

        // The frame an endpoint stands in: a port its node's, a joint its own.
        static uint64_t _endpoint_frame(const _graph_t *state, uint64_t endpoint)
        {
            const port_description_t *port = _port(state, endpoint);
            const node_description_t *node = port ? _node(state, port->node.id) : nullptr;
            const joint_description_t *joint = node ? nullptr : _joint(state, endpoint);
            return node ? node->frame.id : (joint ? joint->frame.id : 0);
        }

        bool own(graph_t *graph, wire_t wire, const route_point_t *points, uint32_t count, list_t<edit_t> *edits)
        {
            const wire_description_t *record = graph->_state ? _wire(graph->_state, wire.id) : nullptr;
            if (!record || !_room(graph->_state, 2 * (uint64_t)count))
            {
                return false;
            }
            for (uint32_t at = 0; at < count; at++)
            {
                if (!isfinite(points[at].x) || !isfinite(points[at].y))
                {
                    return false;
                }
            }
            _session_t session = _begin(graph, edits);
            _graph_t *state = session.state;
            uint64_t from_frame = _endpoint_frame(state, record->from.id);
            node_t frame = {from_frame == _endpoint_frame(state, record->to.id) ? from_frame : 0};
            // the bends first, so the wires changed and added after them name joints that are there
            list_t<uint64_t> bends = {};
            list_init(&bends, state->allocator);
            for (uint32_t at = 0; at < count; at++)
            {
                joint_description_t bend = {};
                bend.id = _mint(state);
                bend.x = points[at].x;
                bend.y = points[at].y;
                bend.frame = frame;
                _add_flat(&session, element_t::joint, _flat(bend));
                list_push(&bends, bend.id);
            }
            wire_description_t *changed = _wire(state, wire.id);
            endpoint_t far = changed->to;
            wire_description_t after = *changed;
            after.shape = shape_t::straight;
            after.to = count ? endpoint_t{bends.data[0]} : far;
            _change_wire(&session, changed, after);
            for (uint32_t at = 0; at < count; at++)
            {
                wire_description_t piece = {};
                piece.id = _mint(state);
                piece.from = endpoint_t{bends.data[at]};
                piece.to = at + 1 < count ? endpoint_t{bends.data[at + 1]} : far;
                piece.shape = shape_t::straight;
                _add_flat(&session, element_t::wire, _flat(piece));
            }
            list_free(&bends);
            _finish(&session);
            return true;
        }

        wire_t release(graph_t *graph, wire_t wire, shape_t shape, list_t<edit_t> *edits)
        {
            _graph_t *state = graph->_state;
            if (!state)
            {
                return {};
            }
            list_t<uint64_t> wires = {};
            list_t<uint64_t> stops = {};
            list_init(&wires, state->allocator);
            list_init(&stops, state->allocator);
            run_t run = {};
            endpoint_t from = {};
            endpoint_t to = {};
            bool joins = _known(shape) && _run_walk(state, wire.id, &wires, &stops, &run);
            if (joins)
            {
                // the wire it makes asked as connect asks, the run's two end wires not counted
                from = run.from;
                to = run.to;
                joins = _wire_valid(state, from, to, wires.data[0], wires.data[wires.length - 1]) == connection_t::connects;
            }
            if (!joins)
            {
                list_free(&wires);
                list_free(&stops);
                return {};
            }
            _session_t session = _begin(graph, edits);
            for (uint32_t at = 1; at < wires.length; at++)
            {
                _remove_wire(&session, wires.data[at]);
            }
            _wire_orient(state, &from, &to);
            wire_description_t *kept = _wire(state, run.id);
            wire_description_t after = *kept;
            after.from = from;
            after.to = to;
            after.shape = shape;
            _change_wire(&session, kept, after);
            for (uint32_t at = 1; at + 1 < stops.length; at++)
            {
                element_description_t was = _flat(*_joint(state, stops.data[at]));
                _hole(state, stops.data[at]);
                _tell(&session, element_t::joint, was, element_description_t{});
            }
            list_free(&wires);
            list_free(&stops);
            _finish(&session);
            return {run.id};
        }

        // ---- the write-backs ---------------------------------------------------------------------

        bool write_size(graph_t *graph, node_t node, float32_t width, float32_t height)
        {
            node_description_t *record = _node(graph->_state, node.id);
            if (!record || record->is_frame)
            {
                return false; // a frame's size is the person's, by resize
            }
            // the open footprint is the size where the node is open, so it is written with it there
            // and kept while it is shut
            node_description_t after = *record;
            after.width = width;
            after.height = height;
            after.open_width = record->collapsed ? record->open_width : width;
            after.open_height = record->collapsed ? record->open_height : height;
            if (!_record_valid(graph->_state, element_t::node, _flat(after)))
            {
                return false;
            }
            if (_differs(record->width, after.width) || _differs(record->height, after.height) || _differs(record->open_width, after.open_width) ||
                _differs(record->open_height, after.open_height))
            {
                _replace_node(graph->_state, record, after);
                graph->_state->version++;
            }
            return true;
        }

        bool write_offset(graph_t *graph, port_t port, float32_t offset)
        {
            port_description_t *record = _port(graph->_state, port.id);
            if (!record || record->placement == placement_t::at)
            {
                return false; // an `at` port's place is the app's, by set_offset
            }
            port_description_t after = *record;
            after.written_offset = offset;
            if (!_record_valid(graph->_state, element_t::port, _flat(after)))
            {
                return false;
            }
            if (_differs(record->written_offset, offset))
            {
                _replace_port(graph->_state, record, after);
                graph->_state->version++;
            }
            return true;
        }

        // ---- undo and redo -----------------------------------------------------------------------

        // One event written one way - its `target` side made true of the value - and left unsettled:
        // a record put back goes in at the end of its list and one taken out leaves a hole, each
        // asked of the value the events before it left.
        static bool _apply_one(_graph_t *state, const edit_t &edit, bool backwards)
        {
            const element_description_t &from_side = backwards ? edit.after : edit.before;
            const element_description_t &to_side = backwards ? edit.before : edit.after;
            if (edit.element == element_t::none || (!from_side.id && !to_side.id))
            {
                return false;
            }
            if (!to_side.id)
            {
                // a removal: the record there, of its kind, and named by nothing
                const _locator_t *at = _locate(state, from_side.id);
                if (!at || at->element != edit.element || _named(state, from_side.id))
                {
                    return false;
                }
                _hole(state, from_side.id);
                return true;
            }
            if (!from_side.id)
            {
                // an add: the id free and the record standing on what is there. An id at or past the
                // counter was never minted in this graph, so it is unique, and the counter goes past it -
                // a journal of events replayed onto a copy saved before them
                if (_locate(state, to_side.id) || !_record_valid(state, edit.element, to_side))
                {
                    return false;
                }
                if (to_side.id >= state->next)
                {
                    state->next = to_side.id + 1;
                }
                switch (edit.element)
                {
                case element_t::node:
                    _insert_node(state, _node_of(to_side));
                    break;
                case element_t::port:
                {
                    // the names by text into this graph's table: an event may be another graph's -
                    // a copy kept for undo - whose table goes when that graph does
                    port_description_t record = _port_of(to_side);
                    record.name = _intern(state, record.name);
                    record.kind = _intern(state, record.kind);
                    _insert_port(state, record);
                    break;
                }
                case element_t::joint:
                    _insert_joint(state, _joint_of(to_side));
                    break;
                case element_t::wire:
                    _insert_wire(state, _wire_of(to_side));
                    break;
                case element_t::none:
                    break;
                }
                return true;
            }
            // a change: the fields the event changed, and nothing else
            if (from_side.id != to_side.id)
            {
                return false;
            }
            const _locator_t *at = _locate(state, to_side.id);
            if (!at || at->element != edit.element)
            {
                return false;
            }
            element_description_t record = {};
            switch (edit.element)
            {
            case element_t::node:
                record = _flat(state->nodes.data[at->index]);
                break;
            case element_t::port:
                record = _flat(state->ports.data[at->index]);
                break;
            case element_t::joint:
                record = _flat(state->joints.data[at->index]);
                break;
            case element_t::wire:
                record = _flat(state->wires.data[at->index]);
                break;
            case element_t::none:
                break;
            }
            _apply_fields(edit.element, edit.before, edit.after, to_side, &record);
            if (edit.element == element_t::port && record.node.id != state->ports.data[at->index].node.id)
            {
                return false;
            }
            // a name the event wrote is the event's pointer, into the table of the graph that made it:
            // taken by its text into this one's (the comparison above stays by pointer, both sides of
            // one event being one table's)
            if (edit.element == element_t::port && edit.before.name != edit.after.name)
            {
                record.name = _intern(state, record.name);
            }
            if (edit.element == element_t::port && edit.before.kind != edit.after.kind)
            {
                record.kind = _intern(state, record.kind);
            }
            if (!_record_valid(state, edit.element, record))
            {
                return false;
            }
            switch (edit.element)
            {
            case element_t::node:
                _replace_node(state, &state->nodes.data[at->index], _node_of(record));
                break;
            case element_t::port:
                _replace_port(state, &state->ports.data[at->index], _port_of(record));
                break;
            case element_t::joint:
                _replace_joint(state, &state->joints.data[at->index], _joint_of(record));
                break;
            case element_t::wire:
                _replace_wire(state, &state->wires.data[at->index], _wire_of(record));
                break;
            case element_t::none:
                break;
            }
            return true;
        }

        // **A group, all or nothing**: each event asked of the value the ones before it left, and a
        // refusal puts back every one the group applied, newest first, so the value and its version
        // are what they were. The lists settle once, at the end, and the version moves once.
        static bool _apply_group(graph_t *graph, const edit_t *edits, uint32_t count, bool backwards)
        {
            _graph_t *state = graph->_state;
            if (!count)
            {
                return true;
            }
            if (!state)
            {
                return false; // the zero graph holds nothing to change or take out, and its counter refuses every id put back
            }
            uint64_t counter = state->next; // what a refusal puts back with the rest
            for (uint32_t step = 0; step < count; step++)
            {
                if (!_apply_one(state, edits[backwards ? count - 1 - step : step], backwards))
                {
                    for (uint32_t back = step; back > 0; back--)
                    {
                        bool restored = _apply_one(state, edits[backwards ? count - back : back - 1], !backwards);
                        PYCO_ASSERT(restored); // each was applied to the very value this puts back
                    }
                    state->next = counter;
                    _graph_settle(state);
                    return false;
                }
            }
            _graph_settle(state);
            state->version++;
            return true;
        }

        bool undo(graph_t *graph, const edit_t &edit) { return _apply_group(graph, &edit, 1, true); }
        bool redo(graph_t *graph, const edit_t &edit) { return _apply_group(graph, &edit, 1, false); }
        bool undo(graph_t *graph, const edit_t *edits, uint32_t count) { return _apply_group(graph, edits, count, true); }
        bool redo(graph_t *graph, const edit_t *edits, uint32_t count) { return _apply_group(graph, edits, count, false); }

        // ---- the whole value checked -------------------------------------------------------------

        template <typename T>
        static bool _list_sound(const _graph_t *state, const list_t<T> &list, element_t element, uint32_t *records)
        {
            for (uint32_t index = 0; index < list.length; index++)
            {
                uint64_t id = list.data[index].id;
                const _locator_t *at = _locate(state, id);
                if (!id || id >= state->next || (index && list.data[index - 1].id >= id) || !at || at->element != element || at->index != index)
                {
                    return false;
                }
            }
            *records += list.length;
            return true;
        }

        static bool _ids_hold(const _ids_t *ids, uint64_t id)
        {
            if (!ids)
            {
                return false;
            }
            const uint64_t *data = _ids_data(ids);
            for (uint32_t at = 0; at < ids->count; at++)
            {
                if (data[at] == id)
                {
                    return true;
                }
            }
            return false;
        }

        // One map of the adjacency against the records: each set non-empty, sorted and once each, and
        // every id in it a record that says it stands there. The links counted, for the other way.
        static bool _adjacency_sound(const _graph_t *state, const map_t<uint64_t, _ids_t> &map, uint32_t which, uint64_t *links)
        {
            for (uint32_t slot = 0; map_next(&map, &slot); slot++)
            {
                uint64_t key = map.keys[slot];
                const _ids_t *ids = &map.values[slot];
                const uint64_t *data = _ids_data(ids);
                if (!key || !ids->count || (ids->capacity && ids->capacity < ids->count) || (!ids->capacity && ids->count > PYCO_COUNT_OF(ids->held)))
                {
                    return false;
                }
                for (uint32_t at = 0; at < ids->count; at++)
                {
                    if (at && data[at - 1] >= data[at])
                    {
                        return false;
                    }
                    bool says = false;
                    if (which == 0)
                    {
                        const wire_description_t *wire = _wire(state, data[at]);
                        says = wire && (wire->from.id == key || wire->to.id == key);
                    }
                    else if (which == 1)
                    {
                        const port_description_t *port = _port(state, data[at]);
                        says = port && port->node.id == key;
                    }
                    else
                    {
                        const node_description_t *node = _node(state, data[at]);
                        const joint_description_t *joint = _joint(state, data[at]);
                        says = (node && node->frame.id == key) || (joint && joint->frame.id == key);
                    }
                    if (!says)
                    {
                        return false;
                    }
                }
                *links += ids->count;
            }
            return true;
        }

        bool _graph_check(const graph_t &graph)
        {
            const _graph_t *state = graph._state;
            if (!state)
            {
                return true;
            }
            for (uint32_t kind = 0; kind < 4; kind++)
            {
                if (state->tail_from[kind] != _NO_TAIL)
                {
                    return false;
                }
            }
            uint32_t records = 0;
            if (state->holes || !_list_sound(state, state->nodes, element_t::node, &records) || !_list_sound(state, state->ports, element_t::port, &records) ||
                !_list_sound(state, state->joints, element_t::joint, &records) || !_list_sound(state, state->wires, element_t::wire, &records) || records != state->ids.length)
            {
                return false;
            }
            // the adjacency both ways: every link a record's, and every record linked where it says
            uint64_t links = 0;
            uint64_t said = 0;
            if (!_adjacency_sound(state, state->wires_at, 0, &links) || !_adjacency_sound(state, state->ports_at, 1, &links) ||
                !_adjacency_sound(state, state->members_at, 2, &links))
            {
                return false;
            }
            for (uint32_t index = 0; index < state->nodes.length; index++)
            {
                const node_description_t &node = state->nodes.data[index];
                if (!_record_valid(state, element_t::node, _flat(node)) || (node.frame.id && !_ids_hold(_members_at(state, node.frame.id), node.id)))
                {
                    return false;
                }
                said += node.frame.id ? 1 : 0;
            }
            for (uint32_t index = 0; index < state->ports.length; index++)
            {
                const port_description_t &port = state->ports.data[index];
                if (!_record_valid(state, element_t::port, _flat(port)) || !_ids_hold(_ports_at(state, port.node.id), port.id))
                {
                    return false;
                }
                said++;
            }
            for (uint32_t index = 0; index < state->joints.length; index++)
            {
                const joint_description_t &joint = state->joints.data[index];
                if (!_record_valid(state, element_t::joint, _flat(joint)) || (joint.frame.id && !_ids_hold(_members_at(state, joint.frame.id), joint.id)))
                {
                    return false;
                }
                said += joint.frame.id ? 1 : 0;
            }
            for (uint32_t index = 0; index < state->wires.length; index++)
            {
                const wire_description_t &wire = state->wires.data[index];
                if (!_record_valid(state, element_t::wire, _flat(wire)) || !_ids_hold(_wires_at(state, wire.from.id), wire.id) || !_ids_hold(_wires_at(state, wire.to.id), wire.id))
                {
                    return false;
                }
                said += 2;
            }
            if (links != said)
            {
                return false;
            }
            for (uint32_t index = 0; index < state->selection.length; index++)
            {
                uint64_t id = state->selection.data[index];
                const _locator_t *at = _locate(state, id);
                if ((index && state->selection.data[index - 1] >= id) || !at || at->element == element_t::port)
                {
                    return false;
                }
            }
            const _locator_t *active = _locate(state, state->active);
            return !state->active || (active && active->element != element_t::port);
        }
    } // namespace diagram
} // namespace pyco
