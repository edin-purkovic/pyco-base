// markers.cpp - the app's marker - a probe, a value label - an item the app
// declares in the canvas's content, standing at a point of the diagram or at a distance along a
// wire's route as this frame draws it, placed by the anchor so that it rides its wire in the
// frame a node is dragged; and the two doors that answer from the routes the last frame drew.
//
// **Which of its points stands there is the layout's to place, not the anchor's**: the anchored box is
// of no size, a column aligning its child across, holding a row of no height aligning the app's box
// across - so a box whose size is its words is centred on the point by the solve, where the anchor,
// which is answered no size of its own, could not.

#include "internal.h"

namespace pyco
{
    namespace ui
    {
        static vector2_t _diagram_marker_place(void *user_data, builder_t builder, element_t element)
        {
            PYCO_UNUSED(element);
            const _diagram_marker_t *marker = (const _diagram_marker_t *)user_data;
            const _diagram_pass_t &pass = *marker->pass;
            _diagram_point_t at = {marker->x, marker->y};
            if (marker->wire)
            {
                // the wire's route as this frame draws it: its ends' ports are placed by now, declared
                // after their nodes and before this
                list_t<_diagram_point_t> route = {};
                list_init(&route, allocator_temporary(), 64);
                _diagram_route_wires(builder, pass); // the first reader of a route in the frame routes it
                if (_diagram_wire_route(pass, marker->wire, &route))
                {
                    _diagram_route_point(route.data, route.length, marker->along, &at);
                }
            }
            return {(float32_t)(at.x - pass.origin_x), (float32_t)(at.y - pass.origin_y)};
        }

        item_t begin_diagram_marker(builder_t builder, diagram_view_t *view, const diagram_marker_options_t &options, source_t source)
        {
            _diagram_pass_t *pass = view ? (_diagram_pass_t *)view->_frame._pass : nullptr;
            if (!pass || pass->node_open || !options.box.id)
            {
                set_error("ui::begin_diagram_marker: between begin_diagram and end_diagram, outside a node, with the box's id");
                if (pass)
                {
                    pass->markers_refused++;
                }
                return {};
            }
            if (!pass->laid)
            {
                // a frame the view has not laid - its first: nothing stands anywhere yet, and the marker
                // answers nothing and declares nothing, as `diagram_seen` answers no node; its end pairs
                pass->markers_refused++;
                return {};
            }
            source = options.source.file ? options.source : source;
            _diagram_marker_t *marker = allocate_struct<_diagram_marker_t>(frame_allocator(builder)); // the anchor is called inside the solve
            *marker = {pass, options.x, options.y, options.wire.id, options.along};
            box_t at = {};
            at.position = position_t::absolute;
            at.width = fixed(0.0f);
            at.height = fixed(0.0f);
            at.direction = direction_t::column;
            at.align_x = options.align_x;
            at.anchor = {_diagram_marker_place, marker};
            at.source = source;
            begin_box(builder, at, source);
            box_t across = {};
            across.height = fixed(0.0f);
            across.direction = direction_t::row;
            across.align_y = options.align_y;
            across.source = source;
            begin_box(builder, across, source);
            box_t mine = options.box;
            if (options.upright)
            {
                mine.zoom = (mine.zoom > 0.0f ? mine.zoom : 1.0f) / pass->zoom; // at the interface's size: the product of the content's zoom and this
            }
            mine.source = mine.source.file ? mine.source : source;
            pass->markers_open++;
            return begin_item(builder, mine, options.item, source);
        }

        void end_diagram_marker(builder_t builder, diagram_view_t *view)
        {
            _diagram_pass_t *pass = view ? (_diagram_pass_t *)view->_frame._pass : nullptr;
            if (pass && pass->markers_refused)
            {
                pass->markers_refused--; // its begin declared nothing
                return;
            }
            if (!pass || !pass->markers_open)
            {
                set_error("ui::end_diagram_marker: no marker is open");
                return;
            }
            end_box(builder); // the app's box
            end_box(builder); // the row that aligns it down
            end_box(builder); // the column that aligns it across, at the point
            pass->markers_open--;
        }

        // ---- the doors: from the routes the last frame drew -----------------------------------------------

        // An element of the frame `last` declared, as that frame drew it: its rectangle in units.
        static bool _diagram_drawn_box(builder_t builder, const _diagram_pass_t &last, const element_result_t &content, uint64_t element, _diagram_box_t *box)
        {
            element_result_t drawn = element ? element_result(builder, element) : element_result_t{};
            if (!drawn.present || !(drawn.scale > 0.0f))
            {
                return false;
            }
            float64_t per_unit = (float64_t)drawn.scale;
            box->left = last.origin_x + (float64_t)(drawn.rectangle.x - content.rectangle.x) / per_unit;
            box->top = last.origin_y + (float64_t)(drawn.rectangle.y - content.rectangle.y) / per_unit;
            box->right = box->left + (float64_t)drawn.rectangle.width / per_unit;
            box->bottom = box->top + (float64_t)drawn.rectangle.height / per_unit;
            return true;
        }

        static bool _diagram_box_holds(const _diagram_box_t &box, float64_t x, float64_t y) { return x >= box.left && y >= box.top && x <= box.right && y <= box.bottom; }

        bool _diagram_hit(builder_t builder, const _diagram_pass_t *last, const _diagram_drawn_t &drawn, float64_t x, float64_t y, float64_t reach, diagram_hit_t *hit)
        {
            *hit = {};
            element_result_t content = last ? element_result(builder, last->content_id) : element_result_t{};
            if (last && content.present)
            {
                for (uint32_t index = last->declared_count; index > 0; index--)
                {
                    const _diagram_declared_t &declared = last->declared[index - 1];
                    // its ports over it, the later declared over the earlier: each its mark, the port's size a side
                    float64_t half = (float64_t)DIAGRAM_PORT_SIZE * 0.5;
                    for (uint32_t port_at = declared.ports_end; port_at > declared.ports_first; port_at--)
                    {
                        const _diagram_port_t &port = *last->ports.data[port_at - 1];
                        if (port.item && port.placed && fabs(port.at.x - x) <= half && fabs(port.at.y - y) <= half)
                        {
                            *hit = {diagram::element_t::port, port.port, x, y, 0.0, 0.0};
                            return true;
                        }
                    }
                    // its labels under its ports, each its node's: a press on "R1" is on R1
                    for (uint32_t label_at = declared.labels_end; label_at > declared.labels_first && label_at <= last->labels.length; label_at--)
                    {
                        _diagram_box_t words = {};
                        if (_diagram_drawn_box(builder, *last, content, last->labels.data[label_at - 1]->item, &words) && _diagram_box_holds(words, x, y))
                        {
                            *hit = {diagram::element_t::node, declared.node, x, y, 0.0, 0.0};
                            return true;
                        }
                    }
                    _diagram_box_t footprint = {};
                    if (!_diagram_drawn_box(builder, *last, content, declared.box, &footprint))
                    {
                        continue;
                    }
                    bool on = false;
                    diagram::node_description_t record = {};
                    if (!declared.frame && diagram::describe(*last->graph, diagram::node_t{declared.node}, &record) && record.outline != diagram::outline_t::none)
                    {
                        // a shaped node by its outline, as the core's hot takes it: a point in its
                        // footprint's empty corners is what lies under it
                        record.x = footprint.left;
                        record.y = footprint.top;
                        record.width = (float32_t)(footprint.right - footprint.left);
                        record.height = (float32_t)(footprint.bottom - footprint.top);
                        on = diagram::outline_holds(record, x, y);
                    }
                    else if (!declared.frame)
                    {
                        on = _diagram_box_holds(footprint, x, y);
                    }
                    else
                    {
                        // a frame: its header, and the band either side of its border that resizes it
                        _diagram_box_t header = {};
                        on = _diagram_drawn_box(builder, *last, content, declared.header, &header) && _diagram_box_holds(header, x, y);
                        if (!on && last->edits)
                        {
                            float64_t band = (float64_t)DIAGRAM_RESIZE_GRAB / (float64_t)last->zoom;
                            _diagram_box_t grown = {footprint.left - band, footprint.top - band, footprint.right + band, footprint.bottom + band};
                            bool inner = x > footprint.left + band && y > footprint.top + band && x < footprint.right - band && y < footprint.bottom - band;
                            on = _diagram_box_holds(grown, x, y) && !inner;
                        }
                    }
                    if (on)
                    {
                        *hit = {diagram::element_t::node, declared.node, x, y, 0.0, 0.0};
                        return true;
                    }
                }
                // the joints, under every node: each its mark, the size it was declared at
                for (uint32_t index = last->joints.length; index > 0; index--)
                {
                    const _diagram_joint_declared_t &joint = last->joints.data[index - 1];
                    float64_t half = (float64_t)joint.size * 0.5;
                    if (fabs(joint.x - x) <= half && fabs(joint.y - y) <= half)
                    {
                        *hit = {diagram::element_t::joint, joint.joint, x, y, 0.0, 0.0};
                        return true;
                    }
                }
            }
            return _diagram_wire_at(drawn, x, y, reach, hit);
        }

        bool diagram_hit_at(builder_t builder, const diagram_view_t &view, float64_t x, float64_t y, float32_t tolerance_points, diagram_hit_t *hit)
        {
            *hit = {};
            const _diagram_pass_t *last = _diagram_last_pass(builder, view._frame.canvas_id);
            const _diagram_state_t *state = view._frame.canvas_id ? (const _diagram_state_t *)ui::state(builder, view._frame.canvas_id, _diagram_state_kind(context(builder))) : nullptr;
            if (!last || !state || !state->drawn || !(last->zoom > 0.0f))
            {
                return false;
            }
            return _diagram_hit(builder, last, *state->drawn, x, y, (float64_t)tolerance_points / (float64_t)last->zoom, hit);
        }

        bool diagram_wire_point(builder_t builder, const diagram_view_t &view, diagram::wire_t wire, float64_t along, float64_t *x, float64_t *y)
        {
            const _diagram_state_t *state = view._frame.canvas_id ? (const _diagram_state_t *)ui::state(builder, view._frame.canvas_id, _diagram_state_kind(context(builder))) : nullptr;
            const _diagram_route_t *route = state && state->drawn ? _diagram_drawn_route(*state->drawn, wire.id) : nullptr;
            _diagram_point_t at = {};
            if (!route || !_diagram_route_point(state->drawn->points.data + route->first, route->count, along, &at))
            {
                return false;
            }
            *x = at.x;
            *y = at.y;
            return true;
        }

        bool diagram_wire_route(builder_t builder, const diagram_view_t &view, diagram::wire_t wire, list_t<diagram::route_point_t> *out)
        {
            const _diagram_state_t *state = view._frame.canvas_id ? (const _diagram_state_t *)ui::state(builder, view._frame.canvas_id, _diagram_state_kind(context(builder))) : nullptr;
            const _diagram_route_t *route = state && state->drawn ? _diagram_drawn_route(*state->drawn, wire.id) : nullptr;
            if (!route)
            {
                return false;
            }
            for (uint32_t point = 0; point < route->count; point++)
            {
                const _diagram_point_t &at = state->drawn->points.data[route->first + point];
                list_push(out, diagram::route_point_t{at.x, at.y});
            }
            return true;
        }

        bool diagram_wire_drawn(builder_t builder, const diagram_view_t &view, diagram::wire_t wire, diagram_wire_look_t *out)
        {
            const _diagram_state_t *state = view._frame.canvas_id ? (const _diagram_state_t *)ui::state(builder, view._frame.canvas_id, _diagram_state_kind(context(builder))) : nullptr;
            const _diagram_route_t *route = state && state->drawn ? _diagram_drawn_route(*state->drawn, wire.id) : nullptr;
            if (!route)
            {
                return false;
            }
            *out = route->look;
            return true;
        }
    } // namespace ui
} // namespace pyco
