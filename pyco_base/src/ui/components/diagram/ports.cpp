// ports.cpp - the ports. Every port is an item the view declares in the canvas's
// content after its node - straddling the node's border uncut, over it - placed by the anchor
// from this frame's rectangles: a `row` port level with the row the app named for it, a `spaced` one
// spread along its side as drawn, an `at` one at the app's offset, each through the value's own
// mapping of a node's turn and mirror (diagram::place). A node drawn as its header gathers its
// connected ports to one point a drawn side. And connecting: a port is the source of a payload that
// names the graph, the view and the port - or, picked up by its end, a wire - and declares itself a
// target only where the drag in flight is one it takes; a drop connects, replaces or reconnects, one
// group under one `committed`; let go over nothing, the app is told where.

#include "internal.h"

namespace pyco
{
    namespace ui
    {
        static const char *const DIAGRAM_PORT_FORMATS[1] = {DIAGRAM_PORT_FORMAT.text};

        static bool _diagram_read_payload(const void *data, size_t size, _diagram_payload_t *out)
        {
            if (!data || size != sizeof(_diagram_payload_t))
            {
                return false;
            }
            memcpy(out, data, sizeof(_diagram_payload_t));
            return true;
        }

        // ---- the row a port stands beside ---------------------------------------------------------------

        void diagram_port(builder_t builder, diagram_view_t *view, diagram::port_t port, const diagram_port_options_t &options, source_t source)
        {
            _diagram_pass_t *pass = view ? (_diagram_pass_t *)view->_frame._pass : nullptr;
            if (!pass || !pass->node_open)
            {
                set_error("ui::diagram_port: inside a node's body only - after the row's control, between begin_diagram_node and end_diagram_node");
                return;
            }
            PYCO_UNUSED(source);
            uint64_t row = element_id(builder, last(builder));
            if (!row || row == pass->node_box_open || row == pass->node_body_open)
            {
                // an anonymous control with no named ancestor nearer than the node: no row to stand by
                diagnose(builder, diagnostic_kind_t::row_not_named,
                         "ui::diagram_port: the control before it answers the node itself or its body - name the row's control; the port stands spaced on its side");
                row = 0;
            }
            list_push(&pass->rows, {port.id, row, options.inside});
        }

        // ---- where a port stands this frame ----------------------------------------------------------

        // The node as this frame laid it out, units: its record with the footprint its box was given.
        bool _diagram_drawn_node(builder_t builder, const _diagram_pass_t &pass, uint64_t node_box, diagram::node_description_t *node)
        {
            element_result_t content = element_result(builder, pass.content_id);
            element_result_t box = element_result(builder, node_box);
            if (!content.present || !box.present || !(box.scale > 0.0f))
            {
                return false;
            }
            float64_t per_unit = (float64_t)box.scale;
            node->x = pass.origin_x + (float64_t)(box.rectangle.x - content.rectangle.x) / per_unit;
            node->y = pass.origin_y + (float64_t)(box.rectangle.y - content.rectangle.y) / per_unit;
            node->width = (float32_t)((float64_t)box.rectangle.width / per_unit);
            node->height = (float32_t)((float64_t)box.rectangle.height / per_unit);
            return true;
        }

        // **The port's anchor**: its offset along its side as unturned worked out from this
        // frame's rectangles, and its place from that through the value's own mapping - the record's
        // turn and mirror over the footprint drawn this frame.
        static vector2_t _diagram_port_place(void *user_data, builder_t builder, element_t element)
        {
            PYCO_UNUSED(element);
            _diagram_port_t *port = (_diagram_port_t *)user_data;
            const _diagram_pass_t &pass = *port->pass;
            diagram::node_description_t node = {};
            diagram::port_description_t record = {};
            diagram::describe(*pass.graph, diagram::node_t{port->node}, &node);
            diagram::describe(*pass.graph, diagram::port_t{port->port}, &record);
            if (!_diagram_drawn_node(builder, pass, port->node_box, &node))
            {
                // its node is not where this frame can say: the record's place
                diagram::port_place_t placed = {};
                diagram::place(*pass.graph, diagram::port_t{port->port}, pass.options.flow, &placed);
                port->at = {placed.x, placed.y};
                port->side = placed.side;
                port->placed = true;
                return {(float32_t)(placed.x - pass.origin_x) - DIAGRAM_PORT_SIZE * 0.5f, (float32_t)(placed.y - pass.origin_y) - DIAGRAM_PORT_SIZE * 0.5f};
            }
            // the offset along the side: the side's mapping is affine in it, so it is read back through
            // the same function, which keeps a turned or mirrored node's ports where the value says - the
            // side's own, with no outline, whose meet bends with its shape; the point is then
            // placed on the outline
            diagram::node_description_t side = node;
            side.outline = diagram::outline_t::none;
            diagram::port_place_t start = diagram::place(side, record, pass.options.flow, 0.0);
            diagram::port_place_t unit = diagram::place(side, record, pass.options.flow, 1.0);
            float64_t along_x = unit.x - start.x;
            float64_t along_y = unit.y - start.y;
            bool vertical = start.side == diagram::side_t::left || start.side == diagram::side_t::right;
            // the side's length, which is the drawn footprint's along the side as drawn
            float64_t length = vertical ? (float64_t)node.height : (float64_t)node.width;
            float64_t offset = 0.0;
            if (port->placement == diagram::placement_t::at)
            {
                offset = (float64_t)record.offset;
            }
            else if (port->row)
            {
                element_result_t row = element_result(builder, port->row);
                element_result_t content = element_result(builder, pass.content_id);
                if (row.present && content.present && row.scale > 0.0f)
                {
                    float64_t per_unit = (float64_t)row.scale;
                    // its middle, held into its node's body as this frame solved it: a body closing
                    // under `revealed()` is cut, and its edge carries the port up to the header. The
                    // body's rectangle and never the row's clip, which is every ancestor's and so the
                    // canvas's view too: a row scrolled out at the view's edge keeps its port beside it
                    float64_t middle_x = (float64_t)(row.rectangle.x + row.rectangle.width * 0.5f);
                    float64_t middle_y = (float64_t)(row.rectangle.y + row.rectangle.height * 0.5f);
                    element_result_t body = element_result(builder, child_id(port->node_box, "body"));
                    if (body.present)
                    {
                        middle_x = clamp(middle_x, (float64_t)body.rectangle.x, (float64_t)(body.rectangle.x + body.rectangle.width));
                        middle_y = clamp(middle_y, (float64_t)body.rectangle.y, (float64_t)(body.rectangle.y + body.rectangle.height));
                    }
                    float64_t x = pass.origin_x + (middle_x - (float64_t)content.rectangle.x) / per_unit;
                    float64_t y = pass.origin_y + (middle_y - (float64_t)content.rectangle.y) / per_unit;
                    offset = (x - start.x) * along_x + (y - start.y) * along_y;
                }
            }
            else
            {
                offset = length * (float64_t)(port->spaced + 1) / (float64_t)(port->spaced_of + 1);
            }
            diagram::port_place_t placed = diagram::place(node, record, pass.options.flow, offset);
            _diagram_point_t at = {placed.x, placed.y};
            // held to the footprint drawn this frame - a body closing under motion carries an `at`
            // port past its edge with it
            at.x = clamp(at.x, node.x, node.x + (float64_t)node.width);
            at.y = clamp(at.y, node.y, node.y + (float64_t)node.height);
            if (port->inside)
            {
                // Blueprint's: inside the border by the port's own size
                _diagram_point_t normal = placed.side == diagram::side_t::left    ? _diagram_point_t{-1.0, 0.0}
                                          : placed.side == diagram::side_t::right ? _diagram_point_t{1.0, 0.0}
                                          : placed.side == diagram::side_t::top   ? _diagram_point_t{0.0, -1.0}
                                                                                  : _diagram_point_t{0.0, 1.0};
                at.x -= normal.x * (float64_t)DIAGRAM_PORT_SIZE;
                at.y -= normal.y * (float64_t)DIAGRAM_PORT_SIZE;
            }
            port->offset = offset;
            port->at = at;
            port->side = placed.side;
            port->placed = true;
            return {(float32_t)(at.x - pass.origin_x) - DIAGRAM_PORT_SIZE * 0.5f, (float32_t)(at.y - pass.origin_y) - DIAGRAM_PORT_SIZE * 0.5f};
        }

        // A side's gather point on a node drawn as its header: left and right at the header's middle
        // height on the box's edge, top at its top middle, bottom at the drawn box's bottom middle -
        // written into each of that side's gathered ports.
        struct _diagram_gather_t
        {
            _diagram_pass_t *pass;
            uint64_t node, node_box, header;
            diagram::side_t side;
            uint32_t first, end; // the node's ports in the pass: declared together, after it
        };

        static constexpr float32_t DIAGRAM_GATHER_SIZE = 8.0f; // points of a gathered side's mark

        static vector2_t _diagram_gather_place(void *user_data, builder_t builder, element_t element)
        {
            PYCO_UNUSED(element);
            _diagram_gather_t *gather = (_diagram_gather_t *)user_data;
            _diagram_pass_t *pass = gather->pass;
            element_result_t content = element_result(builder, pass->content_id);
            element_result_t box = element_result(builder, gather->node_box);
            element_result_t header = element_result(builder, gather->header);
            if (!content.present || !box.present || !(box.scale > 0.0f))
            {
                return {};
            }
            float64_t per_unit = (float64_t)box.scale;
            float64_t left = pass->origin_x + (float64_t)(box.rectangle.x - content.rectangle.x) / per_unit;
            float64_t top = pass->origin_y + (float64_t)(box.rectangle.y - content.rectangle.y) / per_unit;
            float64_t right = left + (float64_t)box.rectangle.width / per_unit;
            float64_t bottom = top + (float64_t)box.rectangle.height / per_unit;
            float64_t middle = header.present ? pass->origin_y + (float64_t)(header.rectangle.y + header.rectangle.height * 0.5f - content.rectangle.y) / per_unit : (top + bottom) * 0.5;
            _diagram_point_t at = {};
            switch (gather->side)
            {
            case diagram::side_t::left:
                at = {left, middle};
                break;
            case diagram::side_t::right:
                at = {right, middle};
                break;
            case diagram::side_t::top:
                at = {(left + right) * 0.5, top};
                break;
            default:
                at = {(left + right) * 0.5, bottom};
                break;
            }
            for (uint32_t index = gather->first; index < gather->end; index++)
            {
                _diagram_port_t *port = pass->ports.data[index];
                if (port->gathered && port->side == gather->side)
                {
                    port->at = at;
                    port->placed = true;
                }
            }
            return {(float32_t)(at.x - pass->origin_x) - DIAGRAM_GATHER_SIZE * 0.5f, (float32_t)(at.y - pass->origin_y) - DIAGRAM_GATHER_SIZE * 0.5f};
        }

        // ---- connecting ------------------------------------------------------------------------------

        // What the drag in flight is to this view, read once at begin_diagram: a connection of this
        // graph's, from which port, and whether it is a wire picked up.
        void _diagram_connecting(builder_t builder, _diagram_pass_t *pass, const _diagram_pass_t *before)
        {
            pass->connecting = false;
            pass->connect_over = 0;
            const drag_payload_t *payload = drag_payload(builder);
            const void *data = nullptr;
            size_t size = 0;
            _diagram_payload_t said = {};
            if (!payload || payload->ended || !drag_data(builder, DIAGRAM_PORT_FORMAT.text, &data, &size) || !_diagram_read_payload(data, size, &said))
            {
                return;
            }
            if (said.graph != (uint64_t)(uintptr_t)pass->graph)
            {
                return; // another graph's: nothing here connects to it
            }
            pass->connecting = true;
            pass->connect_from = said.port;
            pass->connect_wire = said.wire;
            pass->connect_end = said.end;
            if (said.wire)
            {
                // a wire picked up: the end that stays is what the new one is from
                diagram::wire_description_t wire = {};
                if (diagram::describe(*pass->graph, diagram::wire_t{said.wire}, &wire))
                {
                    pass->connect_from = said.end == (uint32_t)diagram::wire_end_t::to ? wire.from.id : wire.to.id;
                }
            }
            // the port a release now would end at: what the core says the drag is over, where it is one
            // of the ports the frame before declared - lit by this frame's, and the preview's end
            drag_place_t place = drag_place(builder);
            for (uint32_t index = 0; before && place.over && index < before->ports.length; index++)
            {
                pass->connect_over = before->ports.data[index]->item == place.over ? before->ports.data[index]->port : pass->connect_over;
            }
        }

        // A port of capacity one holding a wire: the one a drop replaces the wire of.
        static bool _diagram_full_one(const diagram::graph_t &graph, uint64_t port)
        {
            diagram::port_description_t record = {};
            return diagram::describe(graph, diagram::port_t{port}, &record) && record.capacity == diagram::capacity_t::one && diagram::wire_count(graph, diagram::endpoint_t{port}) > 0;
        }

        // **Whether a release over a port takes a connecting drag - one function for the port lit
        // and the drop** (the dock's rule: what is lit is what a release takes). The value's answer,
        // a full port of one being the target's to give up - its wire replaced - and then the app's
        // `accepts`, asked with the end that stays. `from` is that end: the port dragged from, or for
        // a wire picked up its other end.
        static bool _diagram_answer(const _diagram_pass_t &pass, uint64_t from, uint64_t wire, uint32_t end, uint64_t target, bool *replaces)
        {
            *replaces = false;
            if (target == from || diagram::element(*pass.graph, target) != diagram::element_t::port)
            {
                return false;
            }
            diagram::connection_t answer = wire ? diagram::can_reconnect(*pass.graph, diagram::wire_t{wire}, (diagram::wire_end_t)end, diagram::endpoint_t{target})
                                                : diagram::can_connect(*pass.graph, diagram::endpoint_t{from}, diagram::endpoint_t{target});
            if (answer == diagram::connection_t::full && _diagram_full_one(*pass.graph, target) && (wire || !_diagram_full_one(*pass.graph, from)))
            {
                answer = diagram::connection_t::connects; // the target's wire goes, the drag's comes
                *replaces = true;
            }
            if (answer != diagram::connection_t::connects)
            {
                return false;
            }
            if (pass.options.accepts && diagram::element(*pass.graph, from) == diagram::element_t::port)
            {
                return pass.options.accepts(pass.options.user_data, diagram::port_t{from}, diagram::port_t{target});
            }
            return true;
        }

        // Would a release of the drag in flight here end at this port?
        static bool _diagram_takes(const _diagram_pass_t &pass, uint64_t port)
        {
            bool replaces = false;
            return pass.connecting && _diagram_answer(pass, pass.connect_from, pass.connect_wire, pass.connect_end, port, &replaces);
        }

        // The payload a port's drag carries: a new connection from it - or, from a connected port of
        // capacity one, its wire picked up by that end.
        static void _diagram_port_payload(const _diagram_pass_t &pass, uint64_t port, _diagram_payload_t *out)
        {
            *out = {(uint64_t)(uintptr_t)pass.graph, pass.canvas_id, port, 0, 0};
            diagram::port_description_t record = {};
            if (!diagram::describe(*pass.graph, diagram::port_t{port}, &record) || record.capacity != diagram::capacity_t::one)
            {
                return;
            }
            list_t<diagram::wire_t> wires = {};
            list_init(&wires, allocator_temporary());
            diagram::wires_of(*pass.graph, diagram::endpoint_t{port}, &wires);
            if (wires.length == 1)
            {
                diagram::wire_description_t wire = {};
                diagram::describe(*pass.graph, wires.data[0], &wire);
                out->wire = wire.id;
                out->end = wire.to.id == port ? (uint32_t)diagram::wire_end_t::to : (uint32_t)diagram::wire_end_t::from;
            }
        }

        // ---- the ports declared, after their node ---------------------------------------------------------

        void _diagram_declare_ports(builder_t builder, _diagram_pass_t *pass, const _diagram_declared_t &declared, source_t source)
        {
            list_t<diagram::port_t> ports = {};
            list_init(&ports, allocator_temporary());
            diagram::ports_of(*pass->graph, diagram::node_t{declared.node}, &ports);
            if (!ports.length)
            {
                list_clear(&pass->rows);
                return;
            }
            diagram::node_description_t node = {};
            diagram::describe(*pass->graph, diagram::node_t{declared.node}, &node);
            const theme_t &tokens = theme(builder);
            // a side's spaced ports in id order, each its place among them
            uint32_t spaced_on[5] = {};
            uint32_t first = pass->ports.length;
            bool gathered_side[5] = {};
            for (uint32_t index = 0; index < ports.length; index++)
            {
                diagram::port_description_t record = {};
                diagram::describe(*pass->graph, ports.data[index], &record);
                diagram::side_t side = diagram::place(node, record, pass->options.flow, 0.0).side;
                bool connected = diagram::wire_count(*pass->graph, diagram::endpoint_t{record.id}) > 0;
                bool acted_on = record.id == pass->dropped_port || record.id == pass->picked_port; // a drop told on it, or its connection picked up, this frame
                if ((declared.gathered ? !connected : (pass->options.hide_unconnected && !connected)) && !acted_on)
                {
                    continue; // drawn as its header, its unconnected ports are not drawn; nor, where the app says so, an expanded node's
                }
                uint64_t row = 0;
                bool inside = false;
                for (uint32_t named = 0; named < pass->rows.length; named++)
                {
                    if (pass->rows.data[named].port == record.id)
                    {
                        row = pass->rows.data[named].row;
                        inside = pass->rows.data[named].inside;
                    }
                }
                _diagram_port_t *port = allocate_struct<_diagram_port_t>(frame_allocator(builder)); // its own allocation: the anchor called inside the solve keeps this address
                *port = {};
                port->pass = pass;
                port->port = record.id;
                port->node = declared.node;
                port->node_box = declared.box;
                port->header = declared.header;
                port->row = record.placement == diagram::placement_t::row ? row : 0;
                port->placement = record.placement == diagram::placement_t::row && !port->row ? diagram::placement_t::spaced : record.placement; // a row nobody named: spaced on its side
                port->inside = inside;
                port->side = side;
                port->gathered = declared.gathered;
                port->held = declared.sized && !declared.gathered && !declared.easing; // and its node stands at its record: on its way, its wires from their drawn ends
                port->kind = _diagram_kind_index(pass, record.kind);
                port->pin = declared.symbol;
                if (port->placement == diagram::placement_t::spaced && !port->gathered)
                {
                    port->spaced = spaced_on[(uint32_t)side]++;
                }
                if (port->gathered)
                {
                    gathered_side[(uint32_t)side] = true;
                }
                map_set(&pass->port_index, record.id, pass->ports.length);
                list_push(&pass->ports, port);
            }
            for (uint32_t index = first; index < pass->ports.length; index++)
            {
                _diagram_port_t *port = pass->ports.data[index];
                port->spaced_of = spaced_on[(uint32_t)port->side];
            }
            // the ports, each an item over its node
            bool connects = pass->edits && pass->options.tool == diagram_tool_t::select;
            for (uint32_t index = first; index < pass->ports.length; index++)
            {
                _diagram_port_t *port = pass->ports.data[index];
                if (port->gathered && port->port != pass->dropped_port && port->port != pass->picked_port)
                {
                    continue;
                }
                const diagram_kind_t *kind = port->kind < pass->kind_count ? &pass->kinds[port->kind] : nullptr;
                bool takes = connects && _diagram_takes(*pass, port->port);
                bool lit = (takes && pass->connect_over == port->port) || pass->pen_on == port->port; // what a release now would end at - or the pen's click: what is lit is what it takes
                control_state_t state = lit ? control_state_t::hovered : control_state_t::normal;
                style_t look = {};
                bool figure = false;
                paint_t tint = {};
                if (port->pin)
                {
                    // a symbol's pin: its drawing is the symbol's, so nothing at rest, and lit the ring
                    look = _diagram_look(builder, "diagram.pin", state, lit ? style_t{.border = solid(tokens.accent), .border_width = pixels(2.0f), .corner_radius = pill()} : style_t{});
                }
                else
                {
                    // **the app's word, then the look, then the flat**: the kind's paint over `diagram.port`'s
                    look = _diagram_look(builder, "diagram.port", state, {.fill = solid(tokens.text_muted), .border = solid(lit ? tokens.accent : tokens.background), .border_width = pixels(lit ? 2.0f : 1.0f), .corner_radius = pill()});
                    if (kind && kind->paint.kind != paint_kind_t::unset)
                    {
                        look.fill = kind->paint;
                    }
                    // a kind's figure is its mark, in the paint its box would have had: at rest nothing else, lit the ring round it
                    figure = kind && kind->figures;
                    if (figure)
                    {
                        tint = look.fill;
                        look = lit ? style_t{.border = look.border, .border_width = look.border_width, .corner_radius = look.corner_radius} : style_t{};
                    }
                }
                box_t mark = {};
                mark.id = "port";
                mark.key = port->port;
                mark.position = position_t::absolute;
                mark.width = fixed(DIAGRAM_PORT_SIZE);
                mark.height = fixed(DIAGRAM_PORT_SIZE);
                mark.style = look;
                mark.anchor = {_diagram_port_place, port};
                mark.source = source;
                item_options_t taking = {};
                taking.buttons = POINTER_BUTTON_LEFT | POINTER_BUTTON_RIGHT;
                taking.no_blur = true; // the keyboard stays the canvas's
                taking.cursor = application::cursor_t::pointer;
                drag_source_t from = {};
                application::clipboard_flavor_t flavor = {};
                if (connects)
                {
                    _diagram_payload_t *bytes = allocate_struct<_diagram_payload_t>(frame_allocator(builder));
                    _diagram_port_payload(*pass, port->port, bytes);
                    flavor = {DIAGRAM_PORT_FORMAT.text, bytes, sizeof(_diagram_payload_t)};
                    from.flavors = &flavor;
                    from.flavor_count = 1;
                    from.operations = application::DROP_LINK;
                    from.put_back = true; // over its own port a connection is put back, held or carried: nothing lit, nothing told
                    taking.drag_source = &from;
                }
                drop_target_t onto = {DIAGRAM_PORT_FORMATS, 1, application::DROP_LINK};
                if (takes)
                {
                    taking.drop_target = &onto;
                    taking.no_drop_highlight = true; // the port lit is its own look, and the preview runs to it
                }
                item_t made = item(builder, mark, taking, source);
                port->item = made.id;
                if (figure)
                {
                    bool wired = diagram::wire_count(*pass->graph, diagram::endpoint_t{port->port}) > 0; // hollow, then filled
                    add_icon(element_render(builder, made.element), *kind->figures, wired ? kind->icon_wired : kind->icon, {0.0f, 0.0f, DIAGRAM_PORT_SIZE, DIAGRAM_PORT_SIZE}, rotation_t::none, false, tint);
                }
            }
            // a node drawn as its header: one mark a side its connected ports gather to
            for (uint32_t side = 1; side < 5; side++)
            {
                if (!gathered_side[side])
                {
                    continue;
                }
                _diagram_gather_t *gather = allocate_struct<_diagram_gather_t>(frame_allocator(builder));
                *gather = {pass, declared.node, declared.box, declared.header, (diagram::side_t)side, first, pass->ports.length};
                box_t mark = {};
                mark.id = "gather";
                mark.key = declared.node * 8u + side;
                mark.position = position_t::absolute;
                mark.width = fixed(DIAGRAM_GATHER_SIZE);
                mark.height = fixed(DIAGRAM_GATHER_SIZE);
                mark.style = _diagram_look(builder, "diagram.port", control_state_t::normal, {.fill = solid(tokens.text_muted), .border = solid(tokens.background), .border_width = pixels(1.0f), .corner_radius = pill()});
                mark.anchor = {_diagram_gather_place, gather};
                mark.source = source;
                ui::box(builder, mark, source);
            }
            list_clear(&pass->rows);
        }

        // ---- what a port's item did, read by the next frame's input ------------------------------------

        // A connection let go over nothing, or put down there: the app is told where, and a wire
        // picked up is removed.
        static void _diagram_dropped_on_nothing(builder_t builder, _diagram_pass_t *pass, uint64_t port, const _diagram_payload_t &payload, const _diagram_pointer_t &at, diagram_event_t *event)
        {
            _diagram_point_t told = _diagram_exact_pointer(*pass, at);
            event->wire_dropped = true;
            event->dropped_from = {port};
            event->x = told.x;
            event->y = told.y;
            if (payload.wire && diagram::element(*pass->graph, payload.wire) == diagram::element_t::wire)
            {
                list_t<diagram::edit_t> events = {};
                list_init(&events, allocator_temporary());
                if (diagram::remove(pass->graph, diagram::wire_t{payload.wire}, &events))
                {
                    event->dropped_wire = {payload.wire};
                    _diagram_tell(builder, events.data, events.length, event); // a single edit: a group of its own, as a drop's, Alt and a click's and the keys' are
                }
            }
        }

        // A drop on a port: a new connection - replacing a full port of one's wire - or a wire picked
        // up put down here, each one group under one `committed`; asked again at the drop by the one
        // function that lit the port, so a drop the graph or the app no longer takes changes nothing.
        static void _diagram_dropped_on(builder_t builder, _diagram_pass_t *pass, uint64_t target, const _diagram_payload_t &payload, diagram_event_t *event)
        {
            uint64_t from = payload.port;
            diagram::wire_description_t picked = {};
            if (payload.wire)
            {
                if (!diagram::describe(*pass->graph, diagram::wire_t{payload.wire}, &picked))
                {
                    return;
                }
                from = payload.end == (uint32_t)diagram::wire_end_t::to ? picked.from.id : picked.to.id;
            }
            bool replaces = false;
            if (!_diagram_answer(*pass, from, payload.wire, payload.end, target, &replaces))
            {
                return;
            }
            list_t<diagram::edit_t> events = {};
            list_init(&events, allocator_temporary());
            if (replaces)
            {
                list_t<diagram::wire_t> held = {};
                list_init(&held, allocator_temporary());
                diagram::wires_of(*pass->graph, diagram::endpoint_t{target}, &held);
                for (uint32_t index = 0; index < held.length; index++)
                {
                    diagram::remove(pass->graph, held.data[index], &events);
                }
            }
            bool done = payload.wire ? diagram::reconnect(pass->graph, diagram::wire_t{payload.wire}, (diagram::wire_end_t)payload.end, diagram::endpoint_t{target}, &events)
                                     : diagram::connect(pass->graph, diagram::endpoint_t{payload.port}, diagram::endpoint_t{target}, pass->options.wire_shape, &events).id != 0;
            PYCO_ASSERT(done);                                         // what the answer took, the value takes: the two read one graph in one frame
            _diagram_tell(builder, events.data, events.length, event); // a single edit: a group of its own
        }

        void _diagram_ports_input(builder_t builder, _diagram_pass_t *pass, const _diagram_pass_t *before, const _diagram_pointer_t &at, diagram_event_t *event)
        {
            if (!before)
            {
                return;
            }
            bool alt = (at.modifiers & application::MODIFIER_ALT) != 0;
            for (uint32_t index = 0; index < before->ports.length; index++)
            {
                const _diagram_port_t &port = *before->ports.data[index];
                if (!port.item || diagram::element(*pass->graph, port.port) != diagram::element_t::port)
                {
                    continue;
                }
                item_t item = interaction(builder, port.item);
                _diagram_payload_t payload = {};
                if (item.dropped)
                {
                    pass->dropped_port = port.port; // **the item the input acts on is declared in the frame it acts in** (the lists' rule): its node forced, its item declared however its node is drawn
                }
                if (item.dropped && _diagram_read_payload(item.drop.data, item.drop.size, &payload) && payload.graph == (uint64_t)(uintptr_t)pass->graph && pass->edits)
                {
                    _diagram_dropped_on(builder, pass, port.port, payload, event);
                }
                bool connects = pass->edits && pass->options.tool == diagram_tool_t::select;
                if (!connects)
                {
                    continue;
                }
                _diagram_port_payload(*pass, port.port, &payload);
                if (item.drag_ended && item.released && item.drop_operation == 0 && !item.drag_put_back)
                {
                    _diagram_dropped_on_nothing(builder, pass, port.port, payload, at, event); // let go over nothing - over its own port it is put back (`put_back`, the core's word), and nothing is told
                }
                if (item.drag_refused)
                {
                    // a carried connection put down on nothing: ended as a held one let go there
                    _diagram_dropped_on_nothing(builder, pass, port.port, payload, at, event);
                    drag_cancel(builder);
                }
                if (item.clicked && item.button == POINTER_BUTTON_LEFT)
                {
                    if (alt)
                    {
                        // Alt and a click: its wires removed, one group
                        list_t<diagram::wire_t> wires = {};
                        list_init(&wires, allocator_temporary());
                        diagram::wires_of(*pass->graph, diagram::endpoint_t{port.port}, &wires);
                        list_t<diagram::edit_t> events = {};
                        list_init(&events, allocator_temporary());
                        for (uint32_t wire = 0; wire < wires.length; wire++)
                        {
                            diagram::remove(pass->graph, wires.data[wire], &events);
                        }
                        _diagram_tell(builder, events.data, events.length, event);
                    }
                    else
                    {
                        drag_pick_up(builder, port.item); // a click picks its connection up, carried: the next left press puts it down - and with a drag in flight, the core begins nothing
                        pass->picked_port = port.port;    // ... from an item this frame declares: the lists' rule, as for a drop
                    }
                }
            }
        }

        // ---- the preview: the wire under the hand, over the nodes -----------------------------------------

        static void _diagram_preview_draw(void *user_data, builder_t builder, element_t element)
        {
            _diagram_pass_t *pass = (_diagram_pass_t *)user_data;
            if (!pass->connecting)
            {
                return;
            }
            _diagram_point_t from = {};
            diagram::side_t from_side = diagram::side_t::automatic;
            if (!_diagram_end_point(*pass, pass->connect_from, &from, &from_side))
            {
                return;
            }
            _diagram_point_t to = {};
            diagram::side_t to_side = diagram::side_t::automatic;
            if (!pass->connect_over || !_diagram_end_point(*pass, pass->connect_over, &to, &to_side))
            {
                // the hand's place, through this frame's content
                drag_place_t place = drag_place(builder);
                element_result_t content = element_result(builder, pass->content_id);
                if (!place.in_flight || !place.inside || !content.present || !(content.scale > 0.0f))
                {
                    return;
                }
                float64_t window_x = (float64_t)place.point.x * (float64_t)pass->points;
                float64_t window_y = (float64_t)place.point.y * (float64_t)pass->points;
                to = {pass->origin_x + (window_x - (float64_t)content.rectangle.x) / (float64_t)content.scale, pass->origin_y + (window_y - (float64_t)content.rectangle.y) / (float64_t)content.scale};
                to_side = diagram::side_t::automatic;
            }
            // drawn from where the wire is held: a wire picked up by its `from` end runs from the hand
            bool backwards = pass->connect_wire && pass->connect_end == (uint32_t)diagram::wire_end_t::from;
            list_t<_diagram_point_t> route = {};
            list_init(&route, allocator_temporary(), 64);
            diagram::shape_t shape = pass->options.wire_shape;
            bool to_port = true; // its `to` end a port lit, or the hand that will name one
            if (pass->connect_wire)
            {
                diagram::wire_description_t wire = {};
                if (diagram::describe(*pass->graph, diagram::wire_t{pass->connect_wire}, &wire))
                {
                    shape = wire.shape;
                    to_port = !backwards || diagram::element(*pass->graph, wire.to.id) == diagram::element_t::port; // held by its `from` end: its `to` is the wire's own
                }
            }
            if (backwards)
            {
                _diagram_route(*pass, to, to_side, from, from_side, shape, &route);
            }
            else
            {
                _diagram_route(*pass, from, from_side, to, to_side, shape, &route);
            }
            // the content's points, which this box's are: it stands at the content's corner
            diagram::port_description_t record = {};
            uint32_t kind = diagram::describe(*pass->graph, diagram::port_t{pass->connect_from}, &record) ? _diagram_kind_index(pass, record.kind) : UINT32_MAX;
            _diagram_stroke_route(builder, pass, element_render(builder, element), route.data, route.length, _diagram_wire_resolved(builder, pass, kind, kind, nullptr, route.data, route.length),
                                  false, false, to_port);
        }

        // **A box of no size at the content's corner**, its drawing past its own rectangle (overflow
        // visible: the canvas's clip is what cuts it). A box over the ports would be the deepest
        // element under the pointer wherever a port is, and the walk a drop takes goes out from
        // that element and never meets a port beneath it.
        void _diagram_preview(builder_t builder, _diagram_pass_t *pass)
        {
            if (!pass->connecting)
            {
                return;
            }
            box_t preview = {};
            preview.id = "preview";
            preview.position = position_t::absolute;
            preview.width = fixed(0.0f);
            preview.height = fixed(0.0f);
            preview.placed = {_diagram_preview_draw, pass};
            preview.source = pass->source;
            ui::box(builder, preview, pass->source);
        }

        // One port's offset written back, past the error of both measures.
        static void _diagram_port_write_back(_diagram_pass_t *pass, const _diagram_port_t &port, float32_t scale)
        {
            if (!port.placed || port.gathered || port.placement == diagram::placement_t::at)
            {
                return;
            }
            diagram::port_description_t record = {};
            if (!diagram::describe(*pass->graph, diagram::port_t{port.port}, &record) || record.placement == diagram::placement_t::at)
            {
                return;
            }
            float32_t offset = (float32_t)port.offset;
            const _diagram_written_t *was = map_get(pass->state->written, port.port);
            bool kept = was && was->offset == record.written_offset;
            float32_t error = 1.0f / scale + (kept ? 1.0f / was->scale : 0.0f);
            if (fabsf(offset - record.written_offset) > error)
            {
                diagram::write_offset(pass->graph, diagram::port_t{port.port}, offset);
                map_set(pass->state->written, port.port, _diagram_written_t{0.0f, 0.0f, offset, scale});
            }
        }

        // **A port's place written back** (the content's `placed`): a `row` or `spaced` port's offset
        // along its side, from this frame's place, under the rule for a size - only past the
        // error of both measures, a device pixel at this frame's scale and one at the scale the view
        // last wrote it at. No edit, nobody told.
        //
        // **Only from a frame where its node is sized** - whole, or collapsed and shut - as a node's size
        // is: whole, its body is solved whole and holds every row, so the place a row port is drawn at,
        // held into that body, is the row's own; shut, its ports are gathered and nobody writes them. A
        // body on its way open or shut writes nothing while a port rides its edge.
        void _diagram_ports_write_back(_diagram_pass_t *pass)
        {
            float32_t scale = pass->points * pass->zoom;
            for (uint32_t declared_at = 0; declared_at < pass->declared_count; declared_at++)
            {
                const _diagram_declared_t &declared = pass->declared[declared_at];
                if (!declared.sized || declared.frame)
                {
                    continue;
                }
                for (uint32_t index = declared.ports_first; index < declared.ports_end; index++)
                {
                    _diagram_port_write_back(pass, *pass->ports.data[index], scale);
                }
            }
        }
    } // namespace ui
} // namespace pyco
