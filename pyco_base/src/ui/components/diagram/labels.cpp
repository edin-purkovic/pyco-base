// labels.cpp - a part's labels - "R1", "10k" - words beside a node, upright at every
// turn. Said inside the node (diagram_label), as a row's port is, and declared after it in the canvas's
// content, under its ports: placed by the anchor at the point diagram::place puts an `at` port on
// the side the label names - one mapping with the pins, so a label agrees with them at every turn and
// mirror - and out from that side as drawn by its gap.
//
// **Which of its points stands there is the layout's to place, not the anchor's** (the marker's way):
// the anchored box is of no size, a column aligning its child across, holding a row of no height
// aligning the words down - so words whose size is their own stand off the side, centred along it, by
// the solve, where the anchor, answered no size of its own, could not. Its item is its node's to the
// input: a press, a hover and a hit on it are on the node.

#include "internal.h"

namespace pyco
{
    namespace ui
    {
        void diagram_label(builder_t builder, diagram_view_t *view, const char *text, const diagram_label_options_t &options, source_t source)
        {
            _diagram_pass_t *pass = view ? (_diagram_pass_t *)view->_frame._pass : nullptr;
            if (!pass || !pass->node_open)
            {
                set_error("ui::diagram_label: inside a node only - between begin_diagram_node and end_diagram_node");
                return;
            }
            allocator_t *memory = frame_allocator(builder);
            size_t length = text ? strlen(text) : 0;
            char *words = allocate_array<char>(memory, length + 1); // said now, declared at the node's end: the app's buffer may be gone by then
            if (length)
            {
                memcpy(words, text, length);
            }
            _diagram_label_t *label = allocate_struct<_diagram_label_t>(memory); // its own allocation: the anchor called inside the solve keeps this address
            *label = {};
            label->pass = pass;
            label->text = words;
            label->name = options.id ? options.id : "label";
            label->key = options.key ? options.key : (uint64_t)pass->said.length + 1;
            label->side = options.side == diagram::side_t::automatic ? diagram::side_t::top : options.side;
            label->offset = options.offset;
            label->gap = options.gap;
            label->source = options.source.file ? options.source : source;
            list_push(&pass->said, label);
        }

        // The side a label's point stands on as drawn, and the way out of it.
        static _diagram_point_t _diagram_outward(diagram::side_t side)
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
            return {};
        }

        // **Its point: place()'s, for an `at` port at its offset on its side** - over the footprint this
        // frame laid out where it laid one, its record's where not - then its gap out from that side.
        static vector2_t _diagram_label_place(void *user_data, builder_t builder, element_t element)
        {
            PYCO_UNUSED(element);
            const _diagram_label_t *label = (const _diagram_label_t *)user_data;
            const _diagram_pass_t &pass = *label->pass;
            diagram::node_description_t node = {};
            diagram::describe(*pass.graph, diagram::node_t{label->node}, &node);
            _diagram_drawn_node(builder, pass, label->node_box, &node);
            diagram::port_description_t port = {};
            port.side = label->side;
            port.placement = diagram::placement_t::at;
            diagram::port_place_t placed = diagram::place(node, port, pass.options.flow, (float64_t)label->offset);
            _diagram_point_t out = _diagram_outward(placed.side);
            float64_t x = placed.x + out.x * (float64_t)label->gap;
            float64_t y = placed.y + out.y * (float64_t)label->gap;
            return {(float32_t)(x - pass.origin_x), (float32_t)(y - pass.origin_y)};
        }

        void _diagram_declare_labels(builder_t builder, _diagram_pass_t *pass, const _diagram_declared_t &declared)
        {
            diagram::node_description_t record = {};
            if (!pass->said.length || !diagram::describe(*pass->graph, diagram::node_t{declared.node}, &record))
            {
                return;
            }
            const theme_t &tokens = theme(builder);
            style_t look = _diagram_look(builder, "diagram.label", control_state_t::normal, {.text = solid(tokens.text_muted)});
            item_options_t taking = {};
            taking.buttons = POINTER_BUTTON_LEFT | POINTER_BUTTON_RIGHT;
            taking.drag = pass->moves || (pass->options.interactions & DIAGRAM_SELECT);
            taking.edge_scroll = true;
            taking.cursor = application::cursor_t::arrow;
            for (uint32_t index = 0; index < pass->said.length; index++)
            {
                _diagram_label_t *label = pass->said.data[index];
                label->node = declared.node;
                label->node_box = declared.box;
                // the side as drawn, which the words stand off: the record's turn and mirror, its size aside
                diagram::port_description_t port = {};
                port.side = label->side;
                port.placement = diagram::placement_t::at;
                diagram::side_t drawn = diagram::place(record, port, pass->options.flow, 0.0).side;
                box_t at = {};
                at.id = label->name;
                at.key = hash_combine(declared.node, label->key);
                at.position = position_t::absolute;
                at.width = fixed(0.0f);
                at.height = fixed(0.0f);
                at.direction = direction_t::column;
                at.align_x = drawn == diagram::side_t::left ? alignment_t::end : (drawn == diagram::side_t::right ? alignment_t::start : alignment_t::center);
                at.anchor = {_diagram_label_place, label};
                at.source = label->source;
                begin_box(builder, at, label->source);
                box_t across = {};
                across.height = fixed(0.0f);
                across.direction = direction_t::row;
                across.align_y = drawn == diagram::side_t::top ? alignment_t::end : (drawn == diagram::side_t::bottom ? alignment_t::start : alignment_t::center);
                across.source = label->source;
                begin_box(builder, across, label->source);
                box_t words = {};
                words.id = "words";
                words.style = look;
                words.source = label->source;
                item_t made = begin_item(builder, words, taking, label->source);
                ui::text(builder, label->text, {.source = label->source}, label->source);
                end_box(builder); // the words
                end_box(builder); // the row that aligns them down
                end_box(builder); // the column that aligns them across, at the point
                label->item = made.id;
                list_push(&pass->labels, label);
            }
            list_clear(&pass->said);
        }
    } // namespace ui
} // namespace pyco
