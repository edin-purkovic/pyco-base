// pen.cpp - the pen. Under `tool = wire` a person draws a wire point by point, and what is drawn is a
// run of straight wires through bends - diagram::own's value - standing exactly where it was put down.
//
// **A drawing** begins at a click on a port, a joint, a wire - a junction made there - or the ground, a loose end made
// there. From its last point to the pointer an elbow of two segments is previewed: the axis the pointer moved along
// first leads, `/` flips it, and Shift draws a single free segment instead. Each click puts the elbow down - a bend at
// its corner and one at the click, or one where the two line up - and a click on a port, a joint or a wire ends the
// drawing there, a double click at the pointer, a loose end. Backspace takes the last point back and Escape puts the
// drawing down undrawn: **nothing is made until it ends**, so the whole drawing is one group under one `committed`,
// and what the run connects is asked as a connection asks - `can_connect`, then the app's `accepts` - a port that
// refuses never ending it. Its points snap where the view snaps; a port's is its record's place, which the run's
// first segment is square with.

#include "internal.h"

namespace pyco
{
    namespace ui
    {
        // The elbow from `from` to `to`: true and its corner where the two do not line up and Shift asks for no elbow.
        static bool _diagram_pen_corner(const _diagram_state_t &state, _diagram_point_t from, _diagram_point_t to, bool free, _diagram_point_t *corner)
        {
            if (free || from.x == to.x || from.y == to.y)
            {
                return false;
            }
            uint32_t lead = state.pen_lead ? state.pen_lead : (fabs(to.x - from.x) >= fabs(to.y - from.y) ? 1u : 2u);
            bool across = (lead == 1) != state.pen_flipped;
            *corner = across ? _diagram_point_t{to.x, from.y} : _diagram_point_t{from.x, to.y};
            return true;
        }

        static void _diagram_pen_push(_diagram_state_t *state, _diagram_point_t point)
        {
            const _diagram_point_t *last = state->pen_points.length ? &state->pen_points.data[state->pen_points.length - 1] : nullptr;
            if (!last || last->x != point.x || last->y != point.y)
            {
                list_push(&state->pen_points, point);
            }
        }

        static void _diagram_pen_reset(_diagram_state_t *state)
        {
            state->pen = false;
            state->pen_start = 0;
            state->pen_wire = 0;
            state->pen_lead = 0;
            state->pen_flipped = false;
            list_clear(&state->pen_points);
        }

        // **Where a click of the pen stands**: on a port, its record's place; on a joint, its record; on a wire, the point of
        // it nearest the pointer; anywhere else the pointer, on a guide's line on an axis where one snaps and on the grid
        // on the other - Command setting both aside - the guides drawn while a drawing is under way.
        // `kind` what it is on.
        static _diagram_point_t _diagram_pen_point(_diagram_pass_t *pass_out, const _diagram_pass_t *before, const diagram_hit_t &hit, _diagram_point_t pointer, uint32_t modifiers,
                                                   diagram::element_t *kind)
        {
            const _diagram_pass_t &pass = *pass_out;
            *kind = hit.element;
            if (hit.element == diagram::element_t::port)
            {
                diagram::port_place_t place = {};
                if (diagram::place(*pass.graph, diagram::port_t{hit.id}, pass.options.flow, &place))
                {
                    return {place.x, place.y};
                }
            }
            if (hit.element == diagram::element_t::joint)
            {
                diagram::joint_description_t joint = {};
                if (diagram::describe(*pass.graph, diagram::joint_t{hit.id}, &joint))
                {
                    return {joint.x, joint.y};
                }
            }
            if (hit.element == diagram::element_t::wire)
            {
                return {hit.x, hit.y};
            }
            *kind = diagram::element_t::none; // the ground, or a node's body: a point
            if (modifiers & DIAGRAM_COMMAND)
            {
                return pointer;
            }
            _diagram_point_t point = {_diagram_snap(pass, pointer.x), _diagram_snap(pass, pointer.y)};
            _diagram_point_t guided = {};
            bool across = false;
            bool down = false;
            _diagram_pen_guide(pass_out, before, pointer, pass.state->pen, &across, &down, &guided);
            return {across ? guided.x : point.x, down ? guided.y : point.y};
        }

        // **What the run would connect, asked as a connection is**: two ports through can_connect and the app's `accepts`, a
        // port and a joint through can_connect; a point made is a joint, which takes any wire.
        static bool _diagram_pen_connects(const _diagram_pass_t &pass, uint64_t start, uint64_t end)
        {
            if (!start || !end)
            {
                return true;
            }
            if (start == end || diagram::can_connect(*pass.graph, diagram::endpoint_t{start}, diagram::endpoint_t{end}) != diagram::connection_t::connects)
            {
                return false;
            }
            bool ports = diagram::element(*pass.graph, start) == diagram::element_t::port && diagram::element(*pass.graph, end) == diagram::element_t::port;
            return !ports || !pass.options.accepts || pass.options.accepts(pass.options.user_data, diagram::port_t{start}, diagram::port_t{end});
        }

        // An end of the run made: an endpoint there, or a joint - split onto a wire, or a loose end - at the point.
        static uint64_t _diagram_pen_end(_diagram_pass_t *pass, uint64_t endpoint, uint64_t wire, _diagram_point_t point, list_t<diagram::edit_t> *events)
        {
            if (endpoint)
            {
                return endpoint;
            }
            if (wire)
            {
                return diagram::split(pass->graph, diagram::wire_t{wire}, point.x, point.y, events).id;
            }
            diagram::joint_description_t joint = {};
            joint.x = point.x;
            joint.y = point.y;
            return diagram::add_joint(pass->graph, joint, events).id;
        }

        // **The drawing ended at `end_point`** - on `end` (a port or a joint), on `end_wire`, or a loose end: its elbow put
        // down to there, then every record made as one group - the start's junction or loose end, the bends, the end's, then
        // the straight wires in order, then the run tidied - and told under `committed`. False, nothing made, where the run
        // would connect what a connection may not, or end on the wire it began on.
        static bool _diagram_pen_finish(builder_t builder, _diagram_pass_t *pass, uint64_t end, uint64_t end_wire, _diagram_point_t end_point, bool free, diagram_event_t *event)
        {
            _diagram_state_t *state = pass->state;
            if (!_diagram_pen_connects(*pass, state->pen_start, end) || (end_wire && end_wire == state->pen_wire))
            {
                return false;
            }
            _diagram_point_t corner = {};
            if (_diagram_pen_corner(*state, state->pen_points.data[state->pen_points.length - 1], end_point, free, &corner))
            {
                _diagram_pen_push(state, corner);
            }
            _diagram_pen_push(state, end_point);
            if (state->pen_points.length < 2)
            {
                return false; // ended where it began: nothing drawn
            }
            list_t<diagram::edit_t> events = {};
            list_init(&events, allocator_temporary());
            list_t<uint64_t> stops = {};
            list_init(&stops, allocator_temporary());
            uint32_t last = state->pen_points.length - 1;
            list_push(&stops, _diagram_pen_end(pass, state->pen_start, state->pen_wire, state->pen_points.data[0], &events));
            for (uint32_t at = 1; at < last; at++)
            {
                diagram::joint_description_t bend = {};
                bend.x = state->pen_points.data[at].x;
                bend.y = state->pen_points.data[at].y;
                list_push(&stops, diagram::add_joint(pass->graph, bend, &events).id);
            }
            list_push(&stops, _diagram_pen_end(pass, end, end_wire, state->pen_points.data[last], &events));
            bool made = stops.data[0] && stops.data[stops.length - 1];
            for (uint32_t at = 0; made && at + 1 < stops.length; at++)
            {
                made = diagram::connect(pass->graph, diagram::endpoint_t{stops.data[at]}, diagram::endpoint_t{stops.data[at + 1]}, diagram::shape_t::straight, &events).id != 0;
            }
            if (!made)
            {
                diagram::undo(pass->graph, events.data, events.length); // a capacity the checks above did not see: nothing made
                return false;
            }
            // **the run tidied**: its bends going on in line or standing on a neighbour, and a joint it
            // starts or ends at that it made one, closed up in its group
            diagram::tidy(pass->graph, stops.data, stops.length, pass->options.flow, &events);
            _diagram_tell(builder, events.data, events.length, event);
            _diagram_pen_reset(state);
            return true;
        }

        void _diagram_pen(builder_t builder, _diagram_pass_t *pass, const _diagram_pass_t *before, const item_t &canvas, const _diagram_pointer_t &at, diagram_event_t *event)
        {
            _diagram_state_t *state = pass->state;
            if (pass->options.tool != diagram_tool_t::wire || !pass->edits)
            {
                if (state->pen)
                {
                    _diagram_pen_reset(state); // the tool put down mid-drawing: nothing was made
                }
                return;
            }
            // a left click, and a double click, on anything of the view's own - read where it was let go
            bool clicked = canvas.clicked && canvas.button == POINTER_BUTTON_LEFT;
            bool twice = canvas.double_clicked && canvas.button == POINTER_BUTTON_LEFT;
            for (uint32_t index = 0; before && index < before->ports.length; index++)
            {
                item_t item = before->ports.data[index]->item ? interaction(builder, before->ports.data[index]->item) : item_t{};
                clicked = clicked || (item.clicked && item.button == POINTER_BUTTON_LEFT);
                twice = twice || (item.double_clicked && item.button == POINTER_BUTTON_LEFT);
            }
            for (uint32_t index = 0; before && index < before->joints.length; index++)
            {
                item_t item = interaction(builder, before->joints.data[index].item);
                clicked = clicked || (item.clicked && item.button == POINTER_BUTTON_LEFT);
                twice = twice || (item.double_clicked && item.button == POINTER_BUTTON_LEFT);
            }
            for (uint32_t index = 0; before && index < before->declared_count; index++)
            {
                item_t item = interaction(builder, before->declared[index].item);
                clicked = clicked || (item.clicked && item.button == POINTER_BUTTON_LEFT);
                twice = twice || (item.double_clicked && item.button == POINTER_BUTTON_LEFT);
            }
            _diagram_point_t pointer = _diagram_exact_pointer(*pass, at);
            diagram_hit_t hit = {};
            _diagram_hit(builder, before, *state->drawn, pointer.x, pointer.y, (float64_t)DIAGRAM_WIRE_GRAB / (float64_t)pass->zoom, &hit);
            diagram::element_t kind = diagram::element_t::none;
            _diagram_point_t point = _diagram_pen_point(pass, before, hit, pointer, at.modifiers, &kind);
            bool free = (at.modifiers & application::MODIFIER_SHIFT) != 0;
            uint64_t on = kind == diagram::element_t::port || kind == diagram::element_t::joint ? hit.id : 0;
            uint64_t on_wire = kind == diagram::element_t::wire ? hit.id : 0;
            if (at.over)
            {
                set_cursor(context(builder), application::cursor_t::crosshair);
            }
            if (!state->pen)
            {
                if (clicked && !twice) // a double click's second click begins nothing: its first may have ended a drawing there
                {
                    // begun: on a port, a joint, a wire - a junction there - or the ground, a loose end there
                    state->pen = true;
                    state->pen_start = on;
                    state->pen_wire = on_wire;
                    state->pen_lead = 0;
                    state->pen_flipped = false;
                    list_clear(&state->pen_points);
                    list_push(&state->pen_points, point);
                }
                return;
            }
            // the elbow's lead: the axis the pointer moves along first, off the last point by a few window points
            _diagram_point_t last = state->pen_points.data[state->pen_points.length - 1];
            float64_t off = (float64_t)DIAGRAM_WIRE_GRAB / (float64_t)pass->zoom;
            if (!state->pen_lead && (fabs(pointer.x - last.x) > off || fabs(pointer.y - last.y) > off))
            {
                state->pen_lead = fabs(pointer.x - last.x) >= fabs(pointer.y - last.y) ? 1u : 2u;
            }
            if (twice && !on && !on_wire)
            {
                // a double click: ended where it stands, a loose end - its first click put a point there already
                if (state->pen_points.length > 1 && state->pen_points.data[state->pen_points.length - 1].x == point.x && state->pen_points.data[state->pen_points.length - 1].y == point.y)
                {
                    state->pen_points.length--;
                }
                _diagram_pen_finish(builder, pass, 0, 0, point, free, event);
            }
            else if (clicked && (on || on_wire))
            {
                _diagram_pen_finish(builder, pass, on, on_wire, point, free, event); // ended on a port, a joint or a wire - or refused there
            }
            else if (clicked)
            {
                // put down: the elbow's corner, then the click
                _diagram_point_t corner = {};
                if (_diagram_pen_corner(*state, last, point, free, &corner))
                {
                    _diagram_pen_push(state, corner);
                }
                _diagram_pen_push(state, point);
                state->pen_lead = 0;
            }
            if (state->pen)
            {
                pass->pen_previewed = true;
                pass->pen_target = point;
                pass->pen_free = free;
                bool port = kind == diagram::element_t::port;
                pass->pen_on = port && _diagram_pen_connects(*pass, state->pen_start, on) ? on : 0; // the elbow follows the pointer, whose moves wake their frames: a drawing at rest asks none
            }
        }

        bool _diagram_pen_key(builder_t builder, _diagram_pass_t *pass, const key_event_t &key, diagram_event_t *event)
        {
            PYCO_UNUSED(builder); // the keys change only the drawing, which is the view's own
            _diagram_state_t *state = pass->state;
            if (!state->pen)
            {
                return false;
            }
            switch (key.key)
            {
            case application::key_t::escape:
                _diagram_pen_reset(state); // put down undrawn: nothing was made
                event->cancelled = true;
                return true;
            case application::key_t::backspace:
                if (state->pen_points.length > 1)
                {
                    state->pen_points.length--; // the last point taken back
                    state->pen_lead = 0;
                }
                return true;
            case application::key_t::slash:
                state->pen_flipped = !state->pen_flipped;
                return true;
            default:
                return false;
            }
        }

        static void _diagram_pen_draw(void *user_data, builder_t builder, element_t element)
        {
            _diagram_pass_t *pass = (_diagram_pass_t *)user_data;
            const _diagram_state_t &state = *pass->state;
            if (!state.pen || !state.pen_points.length)
            {
                return;
            }
            list_t<_diagram_point_t> drawing = {};
            list_init(&drawing, allocator_temporary(), state.pen_points.length + 2);
            for (uint32_t at = 0; at < state.pen_points.length; at++)
            {
                list_push(&drawing, state.pen_points.data[at]);
            }
            _diagram_point_t corner = {};
            if (_diagram_pen_corner(state, state.pen_points.data[state.pen_points.length - 1], pass->pen_target, pass->pen_free, &corner))
            {
                list_push(&drawing, corner);
            }
            list_push(&drawing, pass->pen_target);
            // the content's points, which this box's are: in `diagram.selection`'s paint
            _diagram_stroke_route(builder, pass, element_render(builder, element), drawing.data, drawing.length,
                                  _diagram_wire_resolved(builder, pass, UINT32_MAX, UINT32_MAX, nullptr, drawing.data, drawing.length), true, false, false);
        }

        // As the connection's preview: a box of no size at the content's corner, its drawing past its own rectangle.
        void _diagram_pen_preview(builder_t builder, _diagram_pass_t *pass)
        {
            if (!pass->pen_previewed)
            {
                return;
            }
            box_t preview = {};
            preview.id = "pen";
            preview.position = position_t::absolute;
            preview.width = fixed(0.0f);
            preview.height = fixed(0.0f);
            preview.placed = {_diagram_pen_draw, pass};
            preview.source = pass->source;
            ui::box(builder, preview, pass->source);
        }
    } // namespace ui
} // namespace pyco
