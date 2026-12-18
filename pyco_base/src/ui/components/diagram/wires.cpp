// wires.cpp - a wire's route - one function for the drawing, the hit, the
// marquee, the preview, a marker's place and the doors (the `_bar_geometry` rule) - the routes
// drawn and kept for the frame after, and where a point stands along one.
//
// **A route is a polyline in units**, from a wire's `from` end to its `to` end: a curve leaving
// each end along its side's normal, its handles a share of the distance with a floor, flattened to
// a quarter of a device pixel at this frame's scale; a straight line; or an orthogonal run, an L, a
// Z or a U from the sides - or, where the view routes (routing.cpp), the router's route
// for an orthogonal wire whose ends stand as their records say. An end is a port - where its anchor placed it
// this frame, gathered where its node is drawn as its header, `place()` of the record where its
// node is not declared - or a joint, at its record, with no side: a joint leaves along the flow and
// is arrived at from behind it, so a reroute point carries a curve through without a kink.

#include "internal.h"

namespace pyco
{
    namespace ui
    {
        static constexpr float64_t DIAGRAM_FLATNESS = 0.25; // device pixels a flattened curve may stand off the curve

        static _diagram_point_t _diagram_normal(diagram::side_t side)
        {
            switch (side)
            {
            case diagram::side_t::left:
                return {-1.0, 0.0};
            case diagram::side_t::right:
                return {1.0, 0.0};
            case diagram::side_t::top:
                return {0.0, -1.0};
            case diagram::side_t::bottom:
                return {0.0, 1.0};
            case diagram::side_t::automatic:
                break;
            }
            return {0.0, 0.0};
        }

        // The flow's way: what a joint leaves along and is arrived at against.
        static _diagram_point_t _diagram_forward(const _diagram_pass_t &pass)
        {
            return pass.options.flow == diagram::flow_t::down ? _diagram_point_t{0.0, 1.0} : _diagram_point_t{1.0, 0.0};
        }

        bool _diagram_end_point(const _diagram_pass_t &pass, uint64_t endpoint, _diagram_point_t *at, diagram::side_t *side)
        {
            diagram::element_t kind = diagram::element(*pass.graph, endpoint);
            if (kind == diagram::element_t::joint)
            {
                diagram::joint_description_t joint = {};
                diagram::describe(*pass.graph, diagram::joint_t{endpoint}, &joint);
                float32_t no_width = 0.0f;
                float32_t no_height = 0.0f;
                _diagram_eased(pass, endpoint, &joint.x, &joint.y, &no_width, &no_height); // where it is drawn: on its way with its frame
                *at = {joint.x, joint.y};
                *side = diagram::side_t::automatic;
                return true;
            }
            if (kind != diagram::element_t::port)
            {
                return false;
            }
            const uint32_t *index = pass.ports.length ? map_get(&pass.port_index, endpoint) : nullptr;
            if (index && pass.ports.data[*index]->placed)
            {
                *at = pass.ports.data[*index]->at;
                *side = pass.ports.data[*index]->side;
                return true;
            }
            diagram::port_place_t place = {};
            if (!diagram::place(*pass.graph, diagram::port_t{endpoint}, pass.options.flow, &place))
            {
                return false;
            }
            *at = {place.x, place.y};
            *side = place.side;
            return true;
        }

        static void _diagram_push(list_t<_diagram_point_t> *out, _diagram_point_t point)
        {
            if (out->length)
            {
                const _diagram_point_t &last = out->data[out->length - 1];
                if (last.x == point.x && last.y == point.y)
                {
                    return;
                }
                if (out->length >= 2)
                {
                    // three in a line: the middle one says nothing
                    const _diagram_point_t &before = out->data[out->length - 2];
                    bool along_x = before.y == last.y && last.y == point.y && ((last.x - before.x) * (point.x - last.x) >= 0.0);
                    bool along_y = before.x == last.x && last.x == point.x && ((last.y - before.y) * (point.y - last.y) >= 0.0);
                    if (along_x || along_y)
                    {
                        out->data[out->length - 1] = point;
                        return;
                    }
                }
            }
            list_push(out, point);
        }

        void _diagram_route(const _diagram_pass_t &pass, _diagram_point_t from, diagram::side_t from_side, _diagram_point_t to, diagram::side_t to_side, diagram::shape_t shape, list_t<_diagram_point_t> *out)
        {
            _diagram_point_t forward = _diagram_forward(pass);
            _diagram_point_t leave = _diagram_normal(from_side);
            _diagram_point_t arrive = _diagram_normal(to_side);
            if (shape == diagram::shape_t::straight)
            {
                _diagram_push(out, from);
                _diagram_push(out, to);
                return;
            }
            if (shape == diagram::shape_t::curve)
            {
                if (leave.x == 0.0 && leave.y == 0.0)
                {
                    leave = forward; // a joint or a free end leaves along the flow
                }
                if (arrive.x == 0.0 && arrive.y == 0.0)
                {
                    arrive = {-forward.x, -forward.y}; // ... and is arrived at from behind it
                }
                float64_t distance = sqrt((to.x - from.x) * (to.x - from.x) + (to.y - from.y) * (to.y - from.y));
                float64_t reach = maximum((float64_t)DIAGRAM_CURVE_SHARE * distance, (float64_t)DIAGRAM_CURVE_FLOOR);
                _diagram_point_t c0 = {from.x + leave.x * reach, from.y + leave.y * reach};
                _diagram_point_t c1 = {to.x + arrive.x * reach, to.y + arrive.y * reach};
                // flattened to a quarter of a device pixel: a cubic's chords stand off it by at most
                // 3/4 of its second difference over the square of their count
                float64_t per_unit = (float64_t)pass.points * (float64_t)pass.zoom;
                float64_t first = sqrt((from.x - 2.0 * c0.x + c1.x) * (from.x - 2.0 * c0.x + c1.x) + (from.y - 2.0 * c0.y + c1.y) * (from.y - 2.0 * c0.y + c1.y));
                float64_t second = sqrt((c0.x - 2.0 * c1.x + to.x) * (c0.x - 2.0 * c1.x + to.x) + (c0.y - 2.0 * c1.y + to.y) * (c0.y - 2.0 * c1.y + to.y));
                float64_t bend = maximum(first, second) * per_unit;
                uint32_t pieces = (uint32_t)clamp(ceil(sqrt(0.75 * bend / DIAGRAM_FLATNESS)), 1.0, 256.0);
                for (uint32_t piece = 0; piece <= pieces; piece++)
                {
                    float64_t t = (float64_t)piece / (float64_t)pieces;
                    float64_t u = 1.0 - t;
                    float64_t a = u * u * u;
                    float64_t b = 3.0 * u * u * t;
                    float64_t c = 3.0 * u * t * t;
                    float64_t d = t * t * t;
                    _diagram_point_t point = {a * from.x + b * c0.x + c * c1.x + d * to.x, a * from.y + b * c0.y + c * c1.y + d * to.y};
                    if (piece == pieces)
                    {
                        point = to; // the end exactly, whatever the sum rounds to
                    }
                    if (!out->length || out->data[out->length - 1].x != point.x || out->data[out->length - 1].y != point.y)
                    {
                        list_push(out, point);
                    }
                }
                return;
            }
            // orthogonal: out of each port along its normal by a lead, then an L, a Z or a U
            float64_t lead = DIAGRAM_ORTHOGONAL_LEAD;
            _diagram_point_t a0 = {from.x + leave.x * lead, from.y + leave.y * lead};
            _diagram_point_t a1 = {to.x + arrive.x * lead, to.y + arrive.y * lead};
            if (leave.x == 0.0 && leave.y == 0.0)
            {
                // a joint: the axis it is further along
                float64_t dx = a1.x - a0.x;
                float64_t dy = a1.y - a0.y;
                leave = fabs(dx) >= fabs(dy) ? _diagram_point_t{dx >= 0.0 ? 1.0 : -1.0, 0.0} : _diagram_point_t{0.0, dy >= 0.0 ? 1.0 : -1.0};
            }
            if (arrive.x == 0.0 && arrive.y == 0.0)
            {
                float64_t dx = a0.x - a1.x;
                float64_t dy = a0.y - a1.y;
                arrive = fabs(dx) >= fabs(dy) ? _diagram_point_t{dx >= 0.0 ? 1.0 : -1.0, 0.0} : _diagram_point_t{0.0, dy >= 0.0 ? 1.0 : -1.0};
            }
            _diagram_push(out, from);
            _diagram_push(out, a0);
            bool across_out = leave.x != 0.0;
            bool across_in = arrive.x != 0.0;
            if (across_out && across_in)
            {
                float64_t middle = (a0.x + a1.x) * 0.5;
                if ((middle - a0.x) * leave.x >= 0.0 && (middle - a1.x) * arrive.x >= 0.0)
                {
                    _diagram_push(out, {middle, a0.y}); // a Z: the turn half way, ahead of both leads
                    _diagram_push(out, {middle, a1.y});
                }
                else
                {
                    float64_t level = (a0.y + a1.y) * 0.5;
                    _diagram_push(out, {a0.x, level}); // a U: back between the two
                    _diagram_push(out, {a1.x, level});
                }
            }
            else if (!across_out && !across_in)
            {
                float64_t middle = (a0.y + a1.y) * 0.5;
                if ((middle - a0.y) * leave.y >= 0.0 && (middle - a1.y) * arrive.y >= 0.0)
                {
                    _diagram_push(out, {a0.x, middle});
                    _diagram_push(out, {a1.x, middle});
                }
                else
                {
                    float64_t level = (a0.x + a1.x) * 0.5;
                    _diagram_push(out, {level, a0.y});
                    _diagram_push(out, {level, a1.y});
                }
            }
            else if (across_out)
            {
                _diagram_push(out, {a1.x, a0.y}); // an L: along the way it left, then the way it arrives
            }
            else
            {
                _diagram_push(out, {a0.x, a1.y});
            }
            _diagram_push(out, a1);
            _diagram_push(out, to);
        }

        bool _diagram_wire_route(const _diagram_pass_t &pass, uint64_t wire, list_t<_diagram_point_t> *out)
        {
            diagram::wire_description_t record = {};
            if (!diagram::describe(*pass.graph, diagram::wire_t{wire}, &record))
            {
                return false;
            }
            if (_diagram_routed_route(pass, record, out))
            {
                return true;
            }
            _diagram_point_t from = {};
            _diagram_point_t to = {};
            diagram::side_t from_side = diagram::side_t::automatic;
            diagram::side_t to_side = diagram::side_t::automatic;
            if (!_diagram_end_point(pass, record.from.id, &from, &from_side) || !_diagram_end_point(pass, record.to.id, &to, &to_side))
            {
                return false;
            }
            // below the header's zoom a wire is straight between its ends' gathered points: the
            // nodes are their headers, and a shape is detail nobody can see
            diagram::shape_t shape = pass.zoom < pass.options.header_zoom ? diagram::shape_t::straight : record.shape;
            _diagram_route(pass, from, from_side, to, to_side, shape, out);
            return true;
        }

        static float64_t _diagram_length(const _diagram_point_t *points, uint32_t count)
        {
            float64_t length = 0.0;
            for (uint32_t index = 1; index < count; index++)
            {
                length += sqrt((points[index].x - points[index - 1].x) * (points[index].x - points[index - 1].x) + (points[index].y - points[index - 1].y) * (points[index].y - points[index - 1].y));
            }
            return length;
        }

        bool _diagram_route_point(const _diagram_point_t *points, uint32_t count, float64_t along, _diagram_point_t *at)
        {
            if (!count)
            {
                return false;
            }
            float64_t walked = 0.0;
            for (uint32_t index = 1; index < count; index++)
            {
                float64_t dx = points[index].x - points[index - 1].x;
                float64_t dy = points[index].y - points[index - 1].y;
                float64_t piece = sqrt(dx * dx + dy * dy);
                if (walked + piece >= along && piece > 0.0)
                {
                    float64_t share = clamp((along - walked) / piece, 0.0, 1.0);
                    *at = {points[index - 1].x + dx * share, points[index - 1].y + dy * share};
                    return true;
                }
                walked += piece;
            }
            *at = along <= 0.0 ? points[0] : points[count - 1];
            return true;
        }

        // The point of a route nearest a point, how far along the route it is, and how far off.
        static void _diagram_nearest_on(const _diagram_point_t *points, uint32_t count, float64_t x, float64_t y, _diagram_point_t *nearest, float64_t *along, float64_t *distance)
        {
            *distance = INFINITY;
            float64_t walked = 0.0;
            for (uint32_t index = 0; index + 1 < count || (count == 1 && index == 0); index++)
            {
                _diagram_point_t a = points[index];
                _diagram_point_t b = count == 1 ? a : points[index + 1];
                float64_t dx = b.x - a.x;
                float64_t dy = b.y - a.y;
                float64_t piece = sqrt(dx * dx + dy * dy);
                float64_t share = piece > 0.0 ? clamp(((x - a.x) * dx + (y - a.y) * dy) / (piece * piece), 0.0, 1.0) : 0.0;
                _diagram_point_t at = {a.x + dx * share, a.y + dy * share};
                float64_t off = sqrt((x - at.x) * (x - at.x) + (y - at.y) * (y - at.y));
                if (off < *distance)
                {
                    *distance = off;
                    *nearest = at;
                    *along = walked + piece * share;
                }
                walked += piece;
                if (count == 1)
                {
                    break;
                }
            }
        }

        bool _diagram_wire_at(const _diagram_drawn_t &drawn, float64_t x, float64_t y, float64_t tolerance, diagram_hit_t *hit)
        {
            float64_t best = tolerance;
            bool found = false;
            for (uint32_t index = 0; index < drawn.routes.length; index++)
            {
                const _diagram_route_t &route = drawn.routes.data[index];
                if (x < route.bounds.left - tolerance || x > route.bounds.right + tolerance || y < route.bounds.top - tolerance || y > route.bounds.bottom + tolerance)
                {
                    continue;
                }
                _diagram_point_t nearest = {};
                float64_t along = 0.0;
                float64_t distance = 0.0;
                _diagram_nearest_on(drawn.points.data + route.first, route.count, x, y, &nearest, &along, &distance);
                if (distance <= best)
                {
                    best = distance;
                    found = true;
                    *hit = {diagram::element_t::wire, route.wire, nearest.x, nearest.y, along, route.length};
                }
            }
            return found;
        }

        const _diagram_route_t *_diagram_drawn_route(const _diagram_drawn_t &drawn, uint64_t wire)
        {
            for (uint32_t index = 0; index < drawn.routes.length; index++)
            {
                if (drawn.routes.data[index].wire == wire)
                {
                    return &drawn.routes.data[index];
                }
            }
            return nullptr;
        }

        // ---- the look ------------------------------------------------------------------------------------

        uint32_t _diagram_kind_index(_diagram_pass_t *pass, const char *kind)
        {
            if (!kind || !pass->kind_count)
            {
                return UINT32_MAX;
            }
            uint64_t key = (uint64_t)(uintptr_t)kind; // interned by the graph: one pointer a name
            const uint32_t *known = map_get(&pass->kind_of, key);
            if (known)
            {
                return *known;
            }
            uint32_t index = UINT32_MAX;
            for (uint32_t entry = 0; entry < pass->kind_count && index == UINT32_MAX; entry++)
            {
                index = pass->kinds[entry].name && strcmp(pass->kinds[entry].name, kind) == 0 ? entry : UINT32_MAX;
            }
            map_set(&pass->kind_of, key, index);
            return index;
        }

        // The kind an end gives a wire: its port's, a joint's none.
        static uint32_t _diagram_end_kind(_diagram_pass_t *pass, uint64_t endpoint)
        {
            diagram::port_description_t port = {};
            return diagram::describe(*pass->graph, diagram::port_t{endpoint}, &port) ? _diagram_kind_index(pass, port.kind) : UINT32_MAX;
        }

        // **A wire's look, resolved**: field by field, the wire's own word where it gives
        // one, then its `from` end's kind, then `diagram.wire`'s look - and with `wire_run`, where the wire gives no paint, a
        // run from that kind's paint to its `to` end's, laid over the route's bounds. The flow is the wire's alone, its period
        // and its paint resolved: `diagram.flow`'s look, else the wire's paint mixed halfway to the theme's text, a run's two
        // ends each. `said_paint`: the paint is the app's word, the wire's or its kind's.
        diagram_wire_look_t _diagram_wire_resolved(builder_t builder, _diagram_pass_t *pass, uint32_t from_kind, uint32_t to_kind, const diagram_wire_look_t *own, const _diagram_point_t *route,
                                                   uint32_t count, bool *said_paint)
        {
            const theme_t &tokens = theme(builder);
            style_t look = _diagram_look(builder, "diagram.wire", control_state_t::normal, {.border = solid(tokens.text_muted), .border_width = points(DIAGRAM_WIRE_WIDTH)});
            diagram_wire_look_t resolved = {};
            resolved.paint = look.border;
            resolved.width = look.border_width.set ? look.border_width.value : DIAGRAM_WIRE_WIDTH;
            bool said = false;
            if (from_kind < pass->kind_count)
            {
                const diagram_kind_t &kind = pass->kinds[from_kind];
                said = kind.paint.kind != paint_kind_t::unset;
                resolved.paint = said ? kind.paint : resolved.paint;
                resolved.width = kind.width > 0.0f ? kind.width : resolved.width;
                resolved.dash = kind.dash;
                resolved.gap = kind.gap;
            }
            bool own_paint = own && own->paint.kind != paint_kind_t::unset;
            if (!own_paint && pass->options.wire_run && from_kind != to_kind && count)
            {
                paint_t end_paint = look.border;
                if (to_kind < pass->kind_count && pass->kinds[to_kind].paint.kind != paint_kind_t::unset)
                {
                    end_paint = pass->kinds[to_kind].paint;
                }
                // a run from one end's paint to the other's, laid over the stroke's bounds from end to end
                float64_t left = INFINITY;
                float64_t top = INFINITY;
                float64_t right = -INFINITY;
                float64_t bottom = -INFINITY;
                for (uint32_t index = 0; index < count; index++)
                {
                    left = minimum(left, route[index].x);
                    top = minimum(top, route[index].y);
                    right = maximum(right, route[index].x);
                    bottom = maximum(bottom, route[index].y);
                }
                float64_t span_x = maximum(right - left, 1.0e-9);
                float64_t span_y = maximum(bottom - top, 1.0e-9);
                resolved.paint = gradient(resolved.paint.color, end_paint.color, {(float32_t)((route[0].x - left) / span_x), (float32_t)((route[0].y - top) / span_y)},
                                          {(float32_t)((route[count - 1].x - left) / span_x), (float32_t)((route[count - 1].y - top) / span_y)});
            }
            if (own)
            {
                resolved.paint = own_paint ? own->paint : resolved.paint;
                resolved.width = own->width > 0.0f ? own->width : resolved.width;
                if (own->dash > 0.0f)
                {
                    resolved.dash = own->dash;
                    resolved.gap = own->gap;
                }
                said = said || own_paint;
                if (own->flow.speed != 0.0f)
                {
                    resolved.flow = own->flow;
                    resolved.flow.period = own->flow.period > 0.0f ? own->flow.period : DIAGRAM_FLOW_PERIOD;
                    if (own->flow.paint.kind == paint_kind_t::unset)
                    {
                        paint_t mixed = resolved.paint;
                        mixed.color = mixed.color * 0.5f + tokens.text * 0.5f;
                        mixed.color_end = mixed.color_end * 0.5f + tokens.text * 0.5f;
                        resolved.flow.paint = _diagram_look(builder, "diagram.flow", control_state_t::normal, {.border = mixed}).border;
                    }
                }
            }
            if (said_paint)
            {
                *said_paint = said;
            }
            return resolved;
        }

        // A route into the content's own points, cut into dashes by gaps where it is dashed - a point
        // that is no number is a gap to add_stroke. A dash that goes on round a corner is one run.
        static uint32_t _diagram_stroke_points(const _diagram_pass_t &pass, const _diagram_point_t *route, uint32_t count, float32_t dash, float32_t gap, list_t<vector2_t> *out)
        {
            list_clear(out);
            if (!(dash > 0.0f) || !(gap > 0.0f))
            {
                for (uint32_t index = 0; index < count; index++)
                {
                    list_push(out, vector2_t{(float32_t)(route[index].x - pass.origin_x), (float32_t)(route[index].y - pass.origin_y)});
                }
                return out->length;
            }
            float64_t period = (float64_t)dash + (float64_t)gap;
            float64_t walked = 0.0;
            bool in_dash = false;
            for (uint32_t index = 1; index < count; index++)
            {
                _diagram_point_t a = route[index - 1];
                _diagram_point_t b = route[index];
                float64_t piece = sqrt((b.x - a.x) * (b.x - a.x) + (b.y - a.y) * (b.y - a.y));
                float64_t at = 0.0;
                while (at < piece)
                {
                    float64_t phase = fmod(walked + at, period);
                    bool dashing = phase < (float64_t)dash;
                    float64_t step = minimum(piece - at, dashing ? (float64_t)dash - phase : period - phase);
                    step = step > 1.0e-12 ? step : piece - at; // a phase on a boundary to the last bit: on to the piece's end
                    if (dashing)
                    {
                        if (!in_dash)
                        {
                            if (out->length)
                            {
                                list_push(out, vector2_t{NAN, NAN});
                            }
                            float64_t share = at / piece;
                            list_push(out, vector2_t{(float32_t)(a.x + (b.x - a.x) * share - pass.origin_x), (float32_t)(a.y + (b.y - a.y) * share - pass.origin_y)});
                            in_dash = true;
                        }
                        float64_t share = (at + step) / piece;
                        list_push(out, vector2_t{(float32_t)(a.x + (b.x - a.x) * share - pass.origin_x), (float32_t)(a.y + (b.y - a.y) * share - pass.origin_y)});
                        in_dash = phase + step < (float64_t)dash; // the dash goes on into the next piece
                    }
                    else
                    {
                        in_dash = false;
                    }
                    at += step;
                }
                walked += piece;
            }
            return out->length;
        }

        void _diagram_stroke_route(builder_t builder, _diagram_pass_t *pass, render_buffer_t buffer, const _diagram_point_t *route, uint32_t count, const diagram_wire_look_t &look, bool selected,
                                   bool hovered, bool to_port)
        {
            if (count < 2)
            {
                return;
            }
            paint_t paint = look.paint;
            float32_t width = look.width;
            float32_t dash = look.dash;
            float32_t gap = look.gap;
            if (selected)
            {
                paint = _diagram_look(builder, "diagram.selection", control_state_t::normal, {.border = solid(theme(builder).accent)}).border;
            }
            if (hovered)
            {
                width *= 1.5f;
            }
            list_t<vector2_t> stroke = {};
            list_init(&stroke, allocator_temporary(), count + 2);
            uint32_t length = _diagram_stroke_points(*pass, route, count, dash, gap, &stroke);
            add_stroke(buffer, stroke.data, length, {.width = points(width), .cap = shapes::cap_t::round, .join = shapes::join_t::round, .paint = paint});
            if (pass->options.arrow && to_port)
            {
                // at the `to` end, along the last piece - where that end is a port: a joint, a reroute
                // point or a junction, is no end of a run, and has no direction of its own
                _diagram_point_t tip = route[count - 1];
                _diagram_point_t back = route[count - 2];
                float64_t dx = tip.x - back.x;
                float64_t dy = tip.y - back.y;
                float64_t piece = sqrt(dx * dx + dy * dy);
                if (piece > 0.0)
                {
                    dx /= piece;
                    dy /= piece;
                    float64_t size = (float64_t)DIAGRAM_ARROW;
                    vector2_t arrow[3] = {
                        {(float32_t)(tip.x - pass->origin_x), (float32_t)(tip.y - pass->origin_y)},
                        {(float32_t)(tip.x - dx * size - dy * size * 0.5 - pass->origin_x), (float32_t)(tip.y - dy * size + dx * size * 0.5 - pass->origin_y)},
                        {(float32_t)(tip.x - dx * size + dy * size * 0.5 - pass->origin_x), (float32_t)(tip.y - dy * size - dx * size * 0.5 - pass->origin_y)},
                    };
                    add_convex(buffer, arrow, 3, paint.kind == paint_kind_t::gradient ? solid(paint.color_end) : paint);
                }
            }
        }

        // ---- a flow ------------------------------------------------------------

        // A distance along a polyline - `along` its points' running lengths - and the unit way the piece there runs; `segment`
        // the piece to look from, moved on, as the distances asked go on growing.
        static _diagram_point_t _diagram_flow_at(const _diagram_point_t *route, const float64_t *along, uint32_t count, float64_t at, uint32_t *segment, _diagram_point_t *way)
        {
            while (*segment + 2 < count && along[*segment + 1] < at)
            {
                (*segment)++;
            }
            const _diagram_point_t &a = route[*segment];
            const _diagram_point_t &b = route[*segment + 1];
            float64_t piece = along[*segment + 1] - along[*segment];
            float64_t share = piece > 0.0 ? (at - along[*segment]) / piece : 0.0;
            *way = piece > 0.0 ? _diagram_point_t{(b.x - a.x) / piece, (b.y - a.y) / piece} : _diagram_point_t{1.0, 0.0};
            return {a.x + (b.x - a.x) * share, a.y + (b.y - a.y) * share};
        }

        // Whether a mark from `start` to `end` along a route keeps clear of every span given - a hop's, pairs of distances.
        static bool _diagram_flow_clear(const float64_t *spans, uint32_t span_count, float64_t start, float64_t end)
        {
            for (uint32_t span = 0; span < span_count; span++)
            {
                if (end > spans[span * 2] && start < spans[span * 2 + 1])
                {
                    return false;
                }
            }
            return true;
        }

        // **A flow's pattern over a drawn route**: `from` the distance along the wire - its run's - at the route's first
        // point, and `way` +1 where the route runs as the run does, -1 where it runs back. Its marks stand at the distances
        // where `distance - time * speed / motion_scale` is a whole number of periods, laid in one pass along the polyline -
        // dashes the half period after each, beads and chevrons at each - and those outside `view` left out. **A mark that
        // reaches into a crossing's span is not laid**: `spans`, pairs of distances along the
        // route, a hop's arc wide, where the router knows another net crosses it - a bead there reads as a junction. Answers the time its pattern next
        // moves a quarter of a device pixel: infinity where it stands still or is too small to draw.
        static float64_t _diagram_flow_draw(builder_t builder, const _diagram_pass_t &pass, render_buffer_t buffer, const _diagram_point_t *route, uint32_t count, const diagram_wire_look_t &look,
                                            float64_t from, float64_t way, const _diagram_box_t &view, const float64_t *spans, uint32_t span_count, float64_t *first_mark, uint32_t *laid,
                                            uint32_t *held)
        {
            *first_mark = 0.0;
            *laid = 0;
            *held = 0;
            const diagram_flow_t &flow = look.flow;
            float64_t period = (float64_t)flow.period;
            float64_t per_unit = (float64_t)pass.points * (float64_t)pass.zoom; // device pixels a unit
            if (flow.speed == 0.0f || count < 2 || !(period * per_unit >= (float64_t)DIAGRAM_FLOW_FLOOR))
            {
                return INFINITY;
            }
            // **the phase moves at the times it asks for and at no other** - a frame nobody asked for changes nothing: the frame
            // clock taken in whole steps of a quarter of a device pixel's travel, the step this frame stands in the one value
            // the phase and the next request are both made of. Still at motion 0: its phase at time 0
            float32_t scale = motion_scale(builder);
            float64_t now = time(builder);
            float64_t step = 0.0;
            float64_t steps = 0.0;
            if (scale > 0.0f)
            {
                step = 0.25 / (fabs((float64_t)flow.speed) / (float64_t)scale * per_unit);
                steps = floor(now / step);
                while ((steps + 1.0) * step <= now)
                {
                    steps += 1.0;
                }
                while (steps * step > now)
                {
                    steps -= 1.0;
                }
            }
            float64_t travelled = steps * step * (float64_t)flow.speed / (scale > 0.0f ? (float64_t)scale : 1.0);
            float64_t *along = allocate_array<float64_t>(allocator_temporary(), count);
            along[0] = 0.0;
            for (uint32_t index = 1; index < count; index++)
            {
                float64_t dx = route[index].x - route[index - 1].x;
                float64_t dy = route[index].y - route[index - 1].y;
                along[index] = along[index - 1] + sqrt(dx * dx + dy * dy);
            }
            float64_t length = along[count - 1];
            // the first mark at or after the route's start: where `from + way * at - travelled` is a whole number of periods
            float64_t first = fmod(way * (travelled - from), period);
            first = first < 0.0 ? first + period : first;
            *first_mark = first;
            float64_t half = period * 0.5;
            float64_t pointing = way * (flow.speed > 0.0f ? 1.0 : -1.0); // the pattern's way along the route
            float32_t width = look.width;
            float64_t reach = (float64_t)width * (float64_t)DIAGRAM_FLOW_CHEVRON + half; // how far a mark stands from its point
            list_t<vector2_t> marks = {};
            list_init(&marks, allocator_temporary(), 64);
            uint32_t segment = 0;
            _diagram_point_t tangent = {};
            // a dash is the half period after its mark the way the run goes: before it along the route where the route runs back,
            // so a mark up to half a period past either end may still have a dash on it
            for (float64_t at = first - period; at < length + half; at += period)
            {
                if (flow.pattern == diagram_pattern_t::dashes)
                {
                    float64_t start = maximum(way > 0.0 ? at : at - half, 0.0);
                    float64_t end = minimum(way > 0.0 ? at + half : at, length);
                    if (end <= start)
                    {
                        continue;
                    }
                    if (!_diagram_flow_clear(spans, span_count, start, end))
                    {
                        (*held)++;
                        continue;
                    }
                    _diagram_point_t point = _diagram_flow_at(route, along, count, start, &segment, &tangent);
                    if (point.x < view.left - reach || point.x > view.right + reach || point.y < view.top - reach || point.y > view.bottom + reach)
                    {
                        continue;
                    }
                    if (marks.length)
                    {
                        list_push(&marks, vector2_t{NAN, NAN});
                    }
                    list_push(&marks, vector2_t{(float32_t)(point.x - pass.origin_x), (float32_t)(point.y - pass.origin_y)});
                    (*laid)++;
                    for (uint32_t corner = segment + 1; corner + 1 < count && along[corner] < end; corner++)
                    {
                        list_push(&marks, vector2_t{(float32_t)(route[corner].x - pass.origin_x), (float32_t)(route[corner].y - pass.origin_y)}); // round a corner
                    }
                    uint32_t ending = segment;
                    _diagram_point_t last = _diagram_flow_at(route, along, count, end, &ending, &tangent);
                    list_push(&marks, vector2_t{(float32_t)(last.x - pass.origin_x), (float32_t)(last.y - pass.origin_y)});
                    continue;
                }
                if (at < 0.0 || at > length)
                {
                    continue;
                }
                float64_t extent = (float64_t)width * (flow.pattern == diagram_pattern_t::dots ? (float64_t)DIAGRAM_FLOW_DOT : (float64_t)DIAGRAM_FLOW_CHEVRON) * 0.5;
                if (!_diagram_flow_clear(spans, span_count, at - extent, at + extent))
                {
                    (*held)++;
                    continue;
                }
                _diagram_point_t point = _diagram_flow_at(route, along, count, at, &segment, &tangent);
                if (point.x < view.left - reach || point.x > view.right + reach || point.y < view.top - reach || point.y > view.bottom + reach)
                {
                    continue;
                }
                if (marks.length)
                {
                    list_push(&marks, vector2_t{NAN, NAN});
                }
                (*laid)++;
                if (flow.pattern == diagram_pattern_t::dots)
                {
                    list_push(&marks, vector2_t{(float32_t)(point.x - pass.origin_x), (float32_t)(point.y - pass.origin_y)}); // a point under a round cap: a bead
                    continue;
                }
                // a chevron: its tip ahead of the mark the way the pattern goes, its arms behind it either side
                float64_t size = (float64_t)width * (float64_t)DIAGRAM_FLOW_CHEVRON * 0.5;
                _diagram_point_t ahead = {tangent.x * pointing * size, tangent.y * pointing * size};
                _diagram_point_t side = {-ahead.y, ahead.x};
                list_push(&marks, vector2_t{(float32_t)(point.x - ahead.x + side.x - pass.origin_x), (float32_t)(point.y - ahead.y + side.y - pass.origin_y)});
                list_push(&marks, vector2_t{(float32_t)(point.x + ahead.x - pass.origin_x), (float32_t)(point.y + ahead.y - pass.origin_y)});
                list_push(&marks, vector2_t{(float32_t)(point.x - ahead.x - side.x - pass.origin_x), (float32_t)(point.y - ahead.y - side.y - pass.origin_y)});
            }
            if (marks.length)
            {
                float32_t stroke_width = flow.pattern == diagram_pattern_t::dots ? width * DIAGRAM_FLOW_DOT : width;
                shapes::cap_t cap = flow.pattern == diagram_pattern_t::dashes ? shapes::cap_t::butt : shapes::cap_t::round;
                add_stroke(buffer, marks.data, marks.length, {.width = points(stroke_width), .cap = cap, .join = shapes::join_t::round, .paint = flow.paint});
            }
            if (!(scale > 0.0f))
            {
                return INFINITY; // still: nothing to ask
            }
            return (steps + 1.0) * step;
        }

        // ---- the joints -----------------------------------------------------------------------------------

        // **A joint is an item at its record's point**, under the nodes as the wires it stands on are:
        // a reroute point a dot, a junction of three wires or more half again as large. Selected,
        // moved, nudged and deleted as a node is; culled to the view as a node is. **A run's joints**:
        // a bend is drawn as nothing but its wires - its item there all the same,
        // hit and dragged - but under the pointer or selected, when it is drawn as a joint is; a loose
        // end, a joint holding one straight wire, a small open square in `diagram.loose_end`'s look.
        void _diagram_declare_joints(builder_t builder, _diagram_pass_t *pass)
        {
            float64_t margin = (float64_t)pass->options.margin / (float64_t)pass->zoom;
            _diagram_box_t view = {pass->x - margin, pass->y - margin, pass->x + (float64_t)pass->viewport.x / (float64_t)pass->zoom + margin,
                                   pass->y + (float64_t)pass->viewport.y / (float64_t)pass->zoom + margin};
            const theme_t &tokens = theme(builder);
            uint32_t count = 0;
            const diagram::joint_description_t *joints = diagram::joint_list(*pass->graph, &count);
            for (uint32_t index = 0; index < count; index++)
            {
                diagram::joint_description_t joint = joints[index];
                float32_t no_width = 0.0f;
                float32_t no_height = 0.0f;
                _diagram_eased(*pass, joint.id, &joint.x, &joint.y, &no_width, &no_height); // where it is drawn: on its way with its frame
                if (joint.x < view.left || joint.x > view.right || joint.y < view.top || joint.y > view.bottom)
                {
                    continue;
                }
                uint32_t held_wires = diagram::wire_count(*pass->graph, diagram::endpoint_t{joint.id});
                bool junction = held_wires >= 3;
                float32_t size = junction ? DIAGRAM_JOINT_SIZE * 1.5f : DIAGRAM_JOINT_SIZE;
                bool selected = diagram::selected(*pass->graph, joint.id);
                bool loose = false;
                if (held_wires == 1)
                {
                    list_t<diagram::wire_t> held = {};
                    list_init(&held, allocator_temporary());
                    diagram::wires_of(*pass->graph, diagram::endpoint_t{joint.id}, &held);
                    diagram::wire_description_t only = {};
                    loose = held.length == 1 && diagram::describe(*pass->graph, held.data[0], &only) && only.shape == diagram::shape_t::straight;
                }
                bool unseen = diagram::is_bend(*pass->graph, diagram::joint_t{joint.id}) && !selected && pass->hovered_joint != joint.id;
                box_t dot = {};
                dot.id = "joint";
                dot.key = joint.id;
                dot.position = position_t::absolute;
                dot.offset = {(float32_t)(joint.x - pass->origin_x) - size * 0.5f, (float32_t)(joint.y - pass->origin_y) - size * 0.5f};
                dot.width = fixed(size);
                dot.height = fixed(size);
                dot.style = _diagram_look(builder, "diagram.joint", control_state_t::normal, {.fill = solid(tokens.text_muted), .corner_radius = pill()});
                if (loose)
                {
                    dot.style = _diagram_look(builder, "diagram.loose_end", control_state_t::normal, {.border = solid(tokens.text_muted), .border_width = points(1.5f)});
                }
                if (unseen)
                {
                    dot.style = {};
                }
                if (selected)
                {
                    dot.style = merge_style(dot.style, _diagram_look(builder, "diagram.selection", control_state_t::normal, {.border = solid(tokens.accent), .border_width = pixels(DIAGRAM_SELECTION_WIDTH)}));
                }
                dot.source = pass->source;
                item_options_t taking = {};
                taking.buttons = POINTER_BUTTON_LEFT | POINTER_BUTTON_RIGHT;
                taking.drag = pass->moves || (pass->options.interactions & DIAGRAM_SELECT);
                taking.edge_scroll = true;
                taking.cursor = application::cursor_t::pointer;
                item_t held = item(builder, dot, taking, pass->source);
                list_push(&pass->joints, {joint.id, held.id, joint.x, joint.y, size});
            }
        }

        // **The router's marks over the routes drawn on it**: a hop on the wire running across
        // a crossing of two nets - a bump DIAGRAM_HOP points either side and above, held within the
        // wire's grab - and a dot where one net's wires part. Drawn over the route and never into it:
        // the hit, `along` and `length` read the route. Only a mark of a wire this frame drew on the
        // router's route, in the view - `routed` its drawn route's index - and in that wire's look as it
        // resolved, a run of two kinds' paints its first.
        static void _diagram_marks_draw(builder_t builder, _diagram_pass_t *pass, render_buffer_t buffer, const map_t<uint64_t, uint32_t> &routed, const _diagram_box_t &view)
        {
            uint32_t count = 0;
            const diagram::route_mark_t *marks = diagram::route_marks(pass->state->routing->router, &count);
            float64_t bump = minimum((float64_t)DIAGRAM_HOP, (float64_t)DIAGRAM_WIRE_GRAB / (float64_t)pass->zoom);
            constexpr uint32_t ARC_PIECES = 8;
            vector2_t arc[ARC_PIECES + 1] = {};
            for (uint32_t index = 0; index < count; index++)
            {
                const diagram::route_mark_t &mark = marks[index];
                bool hop = mark.kind == diagram::route_mark_kind_t::hop;
                const uint32_t *drawn_index = map_get(&routed, mark.connector);
                if ((hop ? !pass->options.hops : !pass->options.dots) || !drawn_index)
                {
                    continue;
                }
                if (mark.x < view.left || mark.x > view.right || mark.y < view.top || mark.y > view.bottom)
                {
                    continue;
                }
                const _diagram_route_t &drawn = pass->state->drawn->routes.data[*drawn_index];
                paint_t paint = drawn.look.paint.kind == paint_kind_t::gradient ? solid(drawn.look.paint.color) : drawn.look.paint;
                float32_t width = drawn.look.width;
                bool selected = diagram::selected(*pass->graph, mark.connector);
                if (selected)
                {
                    paint = _diagram_look(builder, "diagram.selection", control_state_t::normal, {.border = solid(theme(builder).accent)}).border;
                }
                if (pass->hovered_wire == mark.connector)
                {
                    width *= 1.5f;
                }
                if (hop)
                {
                    // a half circle over the crossing, from its left to its right, above the line
                    for (uint32_t piece = 0; piece <= ARC_PIECES; piece++)
                    {
                        float64_t angle = 3.14159265358979323846 * (float64_t)piece / (float64_t)ARC_PIECES;
                        arc[piece] = {(float32_t)(mark.x - bump * cos(angle) - pass->origin_x), (float32_t)(mark.y - bump * sin(angle) - pass->origin_y)};
                    }
                    add_stroke(buffer, arc, ARC_PIECES + 1, {.width = points(width), .cap = shapes::cap_t::round, .join = shapes::join_t::round, .paint = paint});
                }
                else
                {
                    // a dot is drawn as a joint is, `diagram.joint`'s look, filled with its wire's paint: the
                    // kind's where it says one (the app's word) or the selection's, else the look's fill, else the wire's
                    style_t dot = _diagram_look(builder, "diagram.joint", control_state_t::normal, {.fill = paint, .corner_radius = pill()});
                    if (selected || drawn.said_paint)
                    {
                        dot.fill = paint;
                    }
                    float32_t size = DIAGRAM_JOINT_SIZE;
                    add_rect(buffer, {(float32_t)(mark.x - pass->origin_x) - size * 0.5f, (float32_t)(mark.y - pass->origin_y) - size * 0.5f, size, size}, dot);
                }
            }
        }

        // A straight wire's place in its run: the run it is asked by, the distance along the run at its
        // `from` end's point, and which way it runs along it.
        struct _diagram_piece_t
        {
            uint64_t run;
            float64_t from;
            float64_t way; // +1 where it runs as the run does, -1 where back
        };

        // What the app said of an id this frame.
        struct _diagram_said_t
        {
            bool said;
            diagram_wire_look_t look;
        };

        // A straight wire's run walked once and each piece's place in it set: its stops from its `from` end, each piece as long
        // as the drawn points of its two stops stand apart. A wire no run holds is a run of its own.
        static void _diagram_pieces_walk(const _diagram_pass_t &pass, uint64_t wire, map_t<uint64_t, _diagram_piece_t> *pieces)
        {
            list_t<diagram::wire_t> wires = {};
            list_init(&wires, allocator_temporary());
            diagram::run_t run = {};
            if (!diagram::run_of(*pass.graph, diagram::wire_t{wire}, &wires, &run))
            {
                map_set(pieces, wire, _diagram_piece_t{wire, 0.0, 1.0});
                return;
            }
            uint64_t stop = run.from.id;
            float64_t walked = 0.0;
            for (uint32_t index = 0; index < wires.length; index++)
            {
                diagram::wire_description_t record = {};
                diagram::describe(*pass.graph, wires.data[index], &record);
                bool forward = record.from.id == stop;
                uint64_t next = forward ? record.to.id : record.from.id;
                _diagram_point_t here = {};
                _diagram_point_t there = {};
                diagram::side_t side = diagram::side_t::automatic;
                _diagram_end_point(pass, stop, &here, &side);
                _diagram_end_point(pass, next, &there, &side);
                float64_t piece = sqrt((there.x - here.x) * (there.x - here.x) + (there.y - here.y) * (there.y - here.y));
                map_set(pieces, record.id, _diagram_piece_t{run.id, forward ? walked : walked + piece, forward ? 1.0 : -1.0});
                walked += piece;
                stop = next;
            }
        }

        // **Every wire this frame's view holds, drawn and kept** (the content's `placed`): under the
        // nodes, each on its route through the one door - the router's where it answers, else from
        // this frame's port places - and each route kept on the state for the frame after's hit and
        // the doors, with the obstacles it was drawn among. A wire on the router's route is drawn
        // where that route's bounds meet the view grown by the margin; any other where the bounds of
        // its ends, grown by how far a curve may bulge, do. A wire picked up by its end is the
        // preview's to draw. The router's marks over them last. **Each in its own look**: the app's
        // word asked once a frame of each id drawn - a run's piece by its run's - resolved, kept on the route, and a flow
        // drawn over it; and a frame asked for the fastest pattern drawn moving, never where none is.
        void _diagram_wires_draw(builder_t builder, _diagram_pass_t *pass, render_buffer_t buffer)
        {
            _diagram_drawn_t *drawn = pass->state->drawn;
            list_clear(&drawn->routes);
            list_clear(&drawn->points);
            drawn->zoom = pass->zoom;
            uint64_t version = diagram::version(*pass->graph);
            if (drawn->obstacles_graph != pass->graph || drawn->obstacles_version != version)
            {
                list_clear(&drawn->obstacles);
                if (diagram::route_input(*pass->graph, _diagram_router_options(*pass), &drawn->obstacles, nullptr))
                {
                    drawn->obstacles_graph = pass->graph;
                    drawn->obstacles_version = version;
                    drawn->obstacles_refused = false;
                }
                else
                {
                    // **Their room refused**: none this frame, which is marked short, and asked again
                    // the next - said once until they are had
                    mark_refused(builder);
                    request_frame(builder);
                    if (!drawn->obstacles_refused)
                    {
                        set_error("ui: diagram_view: the room for the obstacles the wires are drawn among was refused: they are asked again next frame");
                        drawn->obstacles_refused = true;
                    }
                }
            }
            float64_t margin = (float64_t)pass->options.margin / (float64_t)pass->zoom;
            _diagram_box_t view = {pass->x - margin, pass->y - margin, pass->x + (float64_t)pass->viewport.x / (float64_t)pass->zoom + margin,
                                   pass->y + (float64_t)pass->viewport.y / (float64_t)pass->zoom + margin};
            uint32_t count = 0;
            const diagram::wire_description_t *wires = diagram::wire_list(*pass->graph, &count);
            list_t<_diagram_point_t> route = {};
            list_init(&route, allocator_temporary(), 64);
            map_t<uint64_t, uint32_t> routed = {}; // the wires drawn on the router's routes, by their drawn route: their marks drawn over them
            map_init(&routed, allocator_temporary());
            map_t<uint64_t, _diagram_piece_t> pieces_along = {}; // a straight wire's place in its run, its run walked once
            map_init(&pieces_along, allocator_temporary());
            map_t<uint64_t, _diagram_said_t> said = {}; // what the app said of an id this frame
            map_init(&said, allocator_temporary());
            float64_t soonest = INFINITY; // the frame the fastest pattern drawn moving asks for
            // **the crossings the router knows**, hops drawn or not: a flow keeps their spans clear
            // for either wire, the one across and the one down, since a still bead on a crossing reads as a junction. Its
            // marks stand sorted by kind - the hops, its crossing sites, first - and then along x
            const diagram::route_mark_t *sites = nullptr;
            uint32_t site_count = 0;
            if (pass->options.wire_look && pass->state->routing)
            {
                uint32_t mark_count = 0;
                sites = diagram::route_marks(pass->state->routing->router, &mark_count);
                while (site_count < mark_count && sites[site_count].kind == diagram::route_mark_kind_t::hop)
                {
                    site_count++;
                }
            }
            float64_t bump = minimum((float64_t)DIAGRAM_HOP, (float64_t)DIAGRAM_WIRE_GRAB / (float64_t)pass->zoom); // as a hop's arc stands
            list_t<float64_t> spans = {};
            list_init(&spans, allocator_temporary());
            // **a run's marks over its pieces**: the router names a run by its id, its first wire's, and
            // holds it where its records stand - so a straight wire drawn names its run, drawn on the router's points where
            // every stop of it stands as its record says. Each run walked once, where marks are drawn at all
            map_t<uint64_t, uint64_t> run_of = {}; // a straight wire's run, where that run stands as its records say
            map_init(&run_of, allocator_temporary());
            if (pass->options.overlaps.wires && (pass->options.hops || pass->options.dots))
            {
                list_t<diagram::wire_t> pieces = {};
                list_init(&pieces, allocator_temporary());
                map_t<uint64_t, bool> walked = {};
                map_init(&walked, allocator_temporary());
                for (uint32_t index = 0; index < count; index++)
                {
                    diagram::run_t run = {};
                    pieces.length = 0;
                    if (wires[index].shape != diagram::shape_t::straight || map_has(&walked, wires[index].id) || !diagram::run_of(*pass->graph, diagram::wire_t{wires[index].id}, &pieces, &run))
                    {
                        continue;
                    }
                    bool held = true;
                    for (uint32_t piece = 0; piece < pieces.length; piece++)
                    {
                        diagram::wire_description_t record = {};
                        diagram::describe(*pass->graph, pieces.data[piece], &record);
                        held = held && _diagram_end_held(*pass, record.from.id) && _diagram_end_held(*pass, record.to.id);
                        map_set(&walked, pieces.data[piece].id, true);
                    }
                    for (uint32_t piece = 0; held && piece < pieces.length; piece++)
                    {
                        map_set(&run_of, pieces.data[piece].id, run.id);
                    }
                }
            }
            for (uint32_t index = 0; index < count; index++)
            {
                const diagram::wire_description_t &wire = wires[index];
                if (wire.id == pass->connect_wire && pass->connecting)
                {
                    continue; // picked up by its end: the preview draws it where the hand has it
                }
                list_clear(&route);
                bool on_route = _diagram_routed_route(*pass, wire, &route);
                uint64_t marked_as = 0; // the id its marks name it by, where it is drawn on the router's points
                if (on_route)
                {
                    bool meets = false;
                    for (uint32_t point = 0; point + 1 < route.length && !meets; point++)
                    {
                        const _diagram_point_t &a = route.data[point];
                        const _diagram_point_t &b = route.data[point + 1];
                        meets = minimum(a.x, b.x) <= view.right && maximum(a.x, b.x) >= view.left && minimum(a.y, b.y) <= view.bottom && maximum(a.y, b.y) >= view.top;
                    }
                    if (!meets)
                    {
                        continue;
                    }
                    marked_as = wire.id;
                }
                else
                {
                    _diagram_point_t from = {};
                    _diagram_point_t to = {};
                    diagram::side_t from_side = diagram::side_t::automatic;
                    diagram::side_t to_side = diagram::side_t::automatic;
                    if (!_diagram_end_point(*pass, wire.from.id, &from, &from_side) || !_diagram_end_point(*pass, wire.to.id, &to, &to_side))
                    {
                        continue;
                    }
                    float64_t distance = sqrt((to.x - from.x) * (to.x - from.x) + (to.y - from.y) * (to.y - from.y));
                    float64_t bulge = maximum((float64_t)DIAGRAM_CURVE_SHARE * distance, (float64_t)DIAGRAM_CURVE_FLOOR) + (float64_t)DIAGRAM_ORTHOGONAL_LEAD;
                    if (minimum(from.x, to.x) - bulge > view.right || maximum(from.x, to.x) + bulge < view.left || minimum(from.y, to.y) - bulge > view.bottom ||
                        maximum(from.y, to.y) + bulge < view.top)
                    {
                        continue;
                    }
                    diagram::shape_t shape = pass->zoom < pass->options.header_zoom ? diagram::shape_t::straight : wire.shape;
                    _diagram_route(*pass, from, from_side, to, to_side, shape, &route);
                    const uint64_t *run = wire.shape == diagram::shape_t::straight ? map_get(&run_of, wire.id) : nullptr;
                    marked_as = run ? *run : 0;
                }
                if (route.length < 2)
                {
                    continue;
                }
                // the app's word, of the wire or of its run, once a frame
                diagram_wire_look_t asked_look = {};
                bool asked_said = false;
                float64_t flow_from = 0.0;
                float64_t flow_way = 1.0;
                if (pass->options.wire_look)
                {
                    uint64_t asked = wire.id;
                    if (wire.shape == diagram::shape_t::straight)
                    {
                        if (!map_has(&pieces_along, wire.id))
                        {
                            _diagram_pieces_walk(*pass, wire.id, &pieces_along);
                        }
                        _diagram_piece_t piece = *map_get(&pieces_along, wire.id);
                        asked = piece.run;
                        flow_from = piece.from;
                        flow_way = piece.way;
                    }
                    if (!map_has(&said, asked))
                    {
                        _diagram_said_t answer = {};
                        answer.said = pass->options.wire_look(pass->options.user_data, diagram::wire_t{asked}, &answer.look);
                        map_set(&said, asked, answer);
                    }
                    _diagram_said_t answer = *map_get(&said, asked);
                    asked_said = answer.said;
                    asked_look = answer.look;
                }
                bool said_paint = false;
                diagram_wire_look_t look = _diagram_wire_resolved(builder, pass, _diagram_end_kind(pass, wire.from.id), _diagram_end_kind(pass, wire.to.id), asked_said ? &asked_look : nullptr,
                                                                  route.data, route.length, &said_paint);
                _diagram_route_t kept = {wire.id, wire.from.id, wire.to.id, drawn->points.length, route.length, _diagram_length(route.data, route.length), {INFINITY, INFINITY, -INFINITY, -INFINITY}, look, said_paint, flow_from, flow_way, 0.0, 0, 0};
                for (uint32_t point = 0; point < route.length; point++)
                {
                    list_push(&drawn->points, route.data[point]);
                    kept.bounds.left = minimum(kept.bounds.left, route.data[point].x);
                    kept.bounds.top = minimum(kept.bounds.top, route.data[point].y);
                    kept.bounds.right = maximum(kept.bounds.right, route.data[point].x);
                    kept.bounds.bottom = maximum(kept.bounds.bottom, route.data[point].y);
                }
                list_push(&drawn->routes, kept);
                if (marked_as)
                {
                    map_set(&routed, marked_as, drawn->routes.length - 1);
                }
                bool selected = diagram::selected(*pass->graph, wire.id);
                bool hovered = pass->hovered_wire == wire.id;
                _diagram_stroke_route(builder, pass, buffer, route.data, route.length, look, selected, hovered, diagram::element(*pass->graph, wire.to.id) == diagram::element_t::port);
                if (look.flow.speed != 0.0f)
                {
                    // the spans of the crossings on this route: the sites within its bounds - the first by halving, the sites
                    // standing in x order - that stand on it
                    _diagram_route_t &laying = drawn->routes.data[drawn->routes.length - 1];
                    spans.length = 0;
                    uint32_t low = 0;
                    uint32_t high = site_count;
                    while (low < high)
                    {
                        uint32_t middle = low + (high - low) / 2;
                        if (sites[middle].x < laying.bounds.left - bump)
                        {
                            low = middle + 1;
                        }
                        else
                        {
                            high = middle;
                        }
                    }
                    for (uint32_t site = low; site < site_count && sites[site].x <= laying.bounds.right + bump; site++)
                    {
                        if (sites[site].y < laying.bounds.top - bump || sites[site].y > laying.bounds.bottom + bump)
                        {
                            continue;
                        }
                        _diagram_point_t nearest = {};
                        float64_t along = 0.0;
                        float64_t distance = 0.0;
                        _diagram_nearest_on(route.data, route.length, sites[site].x, sites[site].y, &nearest, &along, &distance);
                        if (distance <= bump * 0.5)
                        {
                            list_push(&spans, along - bump);
                            list_push(&spans, along + bump);
                        }
                    }
                    soonest = minimum(soonest, _diagram_flow_draw(builder, *pass, buffer, route.data, route.length, look, flow_from, flow_way, view, spans.data, spans.length / 2, &laying.flow_first,
                                                                  &laying.flow_marks, &laying.flow_held));
                }
            }
            if ((pass->options.hops || pass->options.dots) && routed.length)
            {
                _diagram_marks_draw(builder, pass, buffer, routed, view);
            }
            // **a frame only for a pattern drawn moving**: asked by this frame's drawing, never standing
            if (soonest < INFINITY)
            {
                request_frame_at(builder, soonest, pass->source);
            }
        }
    } // namespace ui
} // namespace pyco
