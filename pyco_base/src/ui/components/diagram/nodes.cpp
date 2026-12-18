// nodes.cpp - a node of the view. What this frame's view sees, in the order to
// declare it; begin_diagram_node with the node's frame, its header and its collapse, and a frame
// round nodes with its title and its edges; and the content's `placed` callback, which draws the
// ground and writes each node's size back from the rectangle the solve gave it this frame.
//
// **Only what is seen is declared, and what holds the keyboard is declared wherever it is**
// (decision 12). The seen are the nodes this frame's view holds - the resolve's scroll, the view's
// own step and its zoom are all known at begin_diagram, and only the viewport's size is the frame
// before's, which the margin covers - and below `header_zoom` a node is its header alone. A node
// with the keyboard inside it, the node a gesture holds and the node being renamed are declared
// whole however far off they are, clipped by the canvas: the core sweeps an element's state, its
// `active` among it, with the element.

#include "internal.h"
#include <stdio.h>

namespace pyco
{
    namespace ui
    {
        static constexpr uint32_t DIAGRAM_DEPTH_LIMIT = 64; // frames nest with a cycle guard; a walk stops here whatever the value says

        uint64_t _diagram_node_id(const _diagram_pass_t &pass, uint64_t node)
        {
            return child_id(pass.content_id, "node", node);
        }

        uint32_t _diagram_depth(const diagram::graph_t &graph, uint64_t node)
        {
            uint32_t depth = 0;
            diagram::node_description_t record = {};
            uint64_t at = node;
            while (depth < DIAGRAM_DEPTH_LIMIT && diagram::describe(graph, diagram::node_t{at}, &record) && record.frame.id)
            {
                at = record.frame.id;
                depth++;
            }
            return depth;
        }

        static bool _diagram_forced(const _diagram_pass_t &pass, uint64_t node)
        {
            for (uint32_t index = 0; index < pass.forced_count; index++)
            {
                if (pass.forced[index] == node)
                {
                    return true;
                }
            }
            return false;
        }

        static void _diagram_force(_diagram_pass_t *pass, uint64_t node)
        {
            if (node && !_diagram_forced(*pass, node) && pass->forced_count < PYCO_COUNT_OF(pass->forced))
            {
                pass->forced[pass->forced_count++] = node;
            }
        }

        struct _diagram_frame_order_t
        {
            uint64_t id;
            uint32_t depth;
        };

        static int _diagram_frame_order(const void *first, const void *second)
        {
            const _diagram_frame_order_t *a = (const _diagram_frame_order_t *)first;
            const _diagram_frame_order_t *b = (const _diagram_frame_order_t *)second;
            if (a->depth != b->depth)
            {
                return a->depth < b->depth ? -1 : 1;
            }
            return a->id < b->id ? -1 : (a->id > b->id ? 1 : 0);
        }

        void _diagram_cull(builder_t builder, _diagram_pass_t *pass, const _diagram_pass_t *before)
        {
            _diagram_state_t *state = pass->state;
            // what is declared wherever it is
            if (before)
            {
                for (uint32_t index = 0; index < before->declared_count; index++)
                {
                    if (!before->declared[index].frame && focus_within(builder, before->declared[index].box))
                    {
                        _diagram_force(pass, before->declared[index].node);
                    }
                }
            }
            if (state->gesture == _diagram_gesture_t::press || state->gesture == _diagram_gesture_t::move || state->gesture == _diagram_gesture_t::resize)
            {
                _diagram_force(pass, state->grabbed);
            }
            _diagram_force(pass, state->renaming);
            uint64_t acted[2] = {pass->dropped_port, pass->picked_port};
            for (uint32_t index = 0; index < 2; index++)
            {
                diagram::port_description_t port = {};
                if (acted[index] && diagram::describe(*pass->graph, diagram::port_t{acted[index]}, &port))
                {
                    _diagram_force(pass, port.node.id); // the node of a port the input acted on: its port declared in the frame it acts in
                }
            }
            allocator_t *memory = frame_allocator(builder);
            if (!pass->laid)
            {
                pass->seen = nullptr;
                pass->seen_count = 0;
                pass->declared = allocate_array<_diagram_declared_t>(memory, 1);
                pass->declared_capacity = 1;
                return;
            }
            float64_t margin = (float64_t)pass->options.margin / (float64_t)pass->zoom;
            float64_t left = pass->x - margin;
            float64_t top = pass->y - margin;
            float64_t right = pass->x + (float64_t)pass->viewport.x / (float64_t)pass->zoom + margin;
            float64_t bottom = pass->y + (float64_t)pass->viewport.y / (float64_t)pass->zoom + margin;
            uint32_t count = 0;
            const diagram::node_description_t *nodes = diagram::node_list(*pass->graph, &count);
            uint64_t *seen = allocate_array<uint64_t>(memory, (size_t)count + 1);
            uint64_t *standing = allocate_array<uint64_t>(allocator_temporary(), (size_t)count + 1);
            _diagram_frame_order_t *frames = allocate_array<_diagram_frame_order_t>(allocator_temporary(), (size_t)count + 1);
            uint32_t frame_count = 0;
            uint32_t node_count = 0;
            for (uint32_t index = 0; index < count; index++)
            {
                const diagram::node_description_t &node = nodes[index];
                bool inside = node.x <= right && node.x + (float64_t)node.width >= left && node.y <= bottom && node.y + (float64_t)node.height >= top;
                float64_t drawn_x = node.x;
                float64_t drawn_y = node.y;
                float32_t drawn_width = node.width;
                float32_t drawn_height = node.height;
                if (!inside && _diagram_eased(*pass, node.id, &drawn_x, &drawn_y, &drawn_width, &drawn_height))
                {
                    // on its way: seen where it is drawn as well as where its record is
                    inside = drawn_x <= right && drawn_x + (float64_t)drawn_width >= left && drawn_y <= bottom && drawn_y + (float64_t)drawn_height >= top;
                }
                if (!inside && !_diagram_forced(*pass, node.id))
                {
                    continue;
                }
                if (node.is_frame)
                {
                    frames[frame_count++] = {node.id, _diagram_depth(*pass->graph, node.id)};
                }
                else
                {
                    standing[node_count++] = node.id;
                }
            }
            // the frames first, outer before inner - each drawn under what it holds - then the nodes in id order
            qsort(frames, frame_count, sizeof(_diagram_frame_order_t), _diagram_frame_order);
            for (uint32_t index = 0; index < frame_count; index++)
            {
                seen[index] = frames[index].id;
            }
            for (uint32_t index = 0; index < node_count; index++)
            {
                seen[frame_count + index] = standing[index];
            }
            pass->seen = seen;
            pass->seen_count = frame_count + node_count;
            pass->declared_capacity = pass->seen_count + pass->forced_count + 1;
            pass->declared = allocate_array<_diagram_declared_t>(memory, pass->declared_capacity);
        }

        // ---- a node ------------------------------------------------------------------------------------

        static void _diagram_declared(_diagram_pass_t *pass, const _diagram_declared_t &declared)
        {
            if (pass->declared_count < pass->declared_capacity)
            {
                pass->declared[pass->declared_count++] = declared;
            }
        }

        // The chevron: down while the body is open, right while it is shut - the drawing is its own
        // item's, in its own points.
        static uint64_t _diagram_chevron(builder_t builder, _diagram_pass_t *pass, bool collapsed, paint_t paint, source_t source)
        {
            box_t box = {};
            box.id = "chevron";
            box.width = fixed(DIAGRAM_CHEVRON);
            box.height = fixed(DIAGRAM_CHEVRON);
            item_options_t taking = {};
            taking.no_blur = true; // what it acts on is beside it: the keyboard stays where it is
            taking.cursor = application::cursor_t::pointer;
            item_t chevron = item(builder, box, taking, source);
            render_buffer_t buffer = element_render(builder, chevron.element);
            float32_t half = DIAGRAM_CHEVRON * 0.5f;
            float32_t arm = DIAGRAM_CHEVRON * 0.22f;
            vector2_t marks[3] = {};
            if (collapsed)
            {
                marks[0] = {half - arm * 0.5f, half - arm};
                marks[1] = {half + arm * 0.5f, half};
                marks[2] = {half - arm * 0.5f, half + arm};
            }
            else
            {
                marks[0] = {half - arm, half - arm * 0.5f};
                marks[1] = {half, half + arm * 0.5f};
                marks[2] = {half + arm, half - arm * 0.5f};
            }
            add_stroke(buffer, marks, 3, {.width = points(1.5f), .cap = shapes::cap_t::round, .join = shapes::join_t::round, .paint = paint});
            PYCO_UNUSED(pass);
            return chevron.id;
        }

        // The field a rename stands in where the node's words were - true where it stands: a header's
        // title and a shaped node's words alike.
        static bool _diagram_renaming(builder_t builder, _diagram_pass_t *pass, uint64_t node, const char *title, source_t source)
        {
            _diagram_state_t *state = pass->state;
            if (state->renaming == node && pass->edits)
            {
                if (state->rename_begins)
                {
                    snprintf(state->rename_text, sizeof(state->rename_text), "%s", title ? title : "");
                }
                _list_rename_t said = _list_rename_field(builder, state->rename_text, sizeof(state->rename_text), &state->rename_begins, source);
                if (said.ended)
                {
                    state->renaming = 0;
                    state->rename_told = said.renamed;
                    if (!said.renamed)
                    {
                        state->rename_text[0] = 0;
                    }
                    if (said.keyboard)
                    {
                        focus(builder, pass->canvas_id, focus_reason_t::pointer); // the keyboard back to the canvas, as a list's rename hands it back
                    }
                    if (said.renamed)
                    {
                        state->rename_node = node;
                    }
                }
                return true;
            }
            return false;
        }

        // The header's words, or the field a rename stands in where they were.
        static void _diagram_title(builder_t builder, _diagram_pass_t *pass, uint64_t node, const char *title, paint_t text, source_t source)
        {
            if (_diagram_renaming(builder, pass, node, title, source))
            {
                return;
            }
            // `fit` and cut at its end: as wide as its words where the header is as wide as the node
            // is because of them - a collapsed node, one at its header's detail - and cut where the
            // node is held narrower; the spacer after it is what stands the chevron at the far edge
            if (title && title[0])
            {
                ui::text(builder, title, {.truncate = pyco::text::truncate_t::end, .style = {.text = text}, .source = source}, source);
            }
            spacer(builder);
        }

        // A frame round nodes: its wash and outline, its title on a header that moves it, and its
        // edges and corners that resize it. Its body is ground - a press there is the canvas's.
        // `record` where it is drawn: on its way, `easing`
        static diagram_detail_t _diagram_frame(builder_t builder, _diagram_pass_t *pass, const diagram::node_description_t &record, bool easing, const diagram_node_options_t &options, source_t source)
        {
            const theme_t &tokens = theme(builder);
            _metrics_t metrics = _metrics(builder);
            bool selected = diagram::selected(*pass->graph, record.id);
            uint64_t frame_id = _diagram_node_id(*pass, record.id);
            box_t frame = {};
            frame.id = "node";
            frame.key = record.id;
            frame.position = position_t::absolute;
            frame.offset = {(float32_t)(record.x - pass->origin_x), (float32_t)(record.y - pass->origin_y)};
            frame.width = fixed(record.width);
            frame.height = fixed(record.height);
            frame.direction = direction_t::column;
            frame.align_x = alignment_t::stretch;
            frame.style = _diagram_look(builder, "diagram.frame", control_state_t::normal,
                                        {.fill = solid(_fade(tokens.accent, DIAGRAM_FRAME_WASH)), .border = solid(_fade(tokens.accent, 0.45f)), .border_width = pixels(1.0f), .corner_radius = corners(metrics.corner_radius_large)});
            paint_t words = frame.style.text.kind != paint_kind_t::unset ? frame.style.text : solid(tokens.text_muted); // the look's words, else the flat's muted
            if (selected)
            {
                frame.style = merge_style(frame.style, _diagram_look(builder, "diagram.selection", control_state_t::normal, {.border = solid(tokens.accent), .border_width = pixels(DIAGRAM_SELECTION_WIDTH)}));
                frame.style.fill = merge_style({.fill = solid(_fade(tokens.accent, DIAGRAM_FRAME_WASH))}, theme_style(context(builder), "diagram.frame", control_state_t::normal)).fill;
            }
            frame.source = source;
            begin_box(builder, frame, source);

            box_t header = {};
            header.id = "header";
            header.width = grow();
            header.height = fixed(metrics.control_height);
            header.direction = direction_t::row;
            header.align_y = alignment_t::center;
            header.padding = {points(metrics.padding_x), {}, points(metrics.padding_x), {}};
            header.gap = points(metrics.spacing_x);
            item_options_t taking = {};
            taking.buttons = POINTER_BUTTON_LEFT | POINTER_BUTTON_RIGHT;
            taking.drag = pass->moves || (pass->options.interactions & DIAGRAM_SELECT);
            taking.edge_scroll = true;
            taking.cursor = application::cursor_t::arrow;
            item_t moved = begin_item(builder, header, taking, source);
            _diagram_title(builder, pass, record.id, options.title, words, source);
            end_box(builder);

            // the edges, then the corners over them: a band of DIAGRAM_RESIZE_GRAB window points either side
            if (pass->edits)
            {
                float32_t band = DIAGRAM_RESIZE_GRAB / pass->zoom;
                static const application::cursor_t CURSORS[DIAGRAM_EDGE_COUNT] = {
                    application::cursor_t::resize_ew,
                    application::cursor_t::resize_ew,
                    application::cursor_t::resize_ns,
                    application::cursor_t::resize_ns,
                    application::cursor_t::resize_nwse,
                    application::cursor_t::resize_nesw,
                    application::cursor_t::resize_nesw,
                    application::cursor_t::resize_nwse,
                };
                for (uint32_t index = 0; index < DIAGRAM_EDGE_COUNT; index++)
                {
                    uint32_t edges = DIAGRAM_EDGES[index];
                    bool across = (edges & (DIAGRAM_EDGE_LEFT | DIAGRAM_EDGE_RIGHT)) != 0;
                    bool down = (edges & (DIAGRAM_EDGE_TOP | DIAGRAM_EDGE_BOTTOM)) != 0;
                    box_t edge = {};
                    edge.id = "edge";
                    edge.key = index + 1;
                    edge.position = position_t::absolute;
                    edge.offset.x = (edges & DIAGRAM_EDGE_RIGHT) ? record.width - band : -band;
                    edge.offset.y = (edges & DIAGRAM_EDGE_BOTTOM) ? record.height - band : -band;
                    edge.width = fixed(across ? band * 2.0f : record.width + band * 2.0f);
                    edge.height = fixed(down ? band * 2.0f : record.height + band * 2.0f);
                    if (across && !down)
                    {
                        edge.offset.y = 0.0f;
                        edge.height = fixed(record.height);
                    }
                    if (down && !across)
                    {
                        edge.offset.x = 0.0f;
                        edge.width = fixed(record.width);
                    }
                    item_options_t resizing = {};
                    resizing.drag = true;
                    resizing.edge_scroll = true;
                    resizing.cursor = CURSORS[index];
                    item(builder, edge, resizing, source);
                }
            }
            _diagram_declared(pass, {record.id, moved.id, moved.id, frame_id, 0, true, false});
            if (pass->declared_count && pass->declared[pass->declared_count - 1].node == record.id)
            {
                pass->declared[pass->declared_count - 1].easing = easing;
            }
            pass->node_open = true;
            pass->node_body = false;
            pass->node_labels = false; // a frame's words are its title
            list_clear(&pass->said);
            return diagram_detail_t::header;
        }

        // **A symbol**: the node drawn as its figure and nothing of the view's
        // round it - its own box in diagram units, turned with its record, the outline turned before it
        // is rasterised - whole at every zoom, being its own detail. The app's word, its accent, tints
        // it over the look `diagram.symbol`'s text over the flat; hovered, the flat's outline stronger,
        // as a node's; selected, `diagram.selection` round it. What the app declares inside it is its
        // labels: its body is its figure.
        static diagram_detail_t _diagram_symbol(builder_t builder, _diagram_pass_t *pass, const diagram::node_description_t &record, const diagram::node_description_t &drawn, bool easing,
                                                const diagram_node_options_t &options, source_t source)
        {
            vector2_t size = {};
            if (!shapes::figure_size(*options.figures, options.icon, &size) || !(size.x > 0.0f) || !(size.y > 0.0f))
            {
                return diagram_detail_t::none; // said by figure_size, or a figure of no box: nothing to stand
            }
            const theme_t &tokens = theme(builder);
            bool sideways = ((uint32_t)record.turn & 1u) != 0; // a quarter or three quarters: the box as drawn is its height by its width
            uint64_t node_id = _diagram_node_id(*pass, record.id);
            box_t box = {};
            box.id = "node";
            box.key = record.id;
            box.position = position_t::absolute;
            box.offset = {(float32_t)(drawn.x - pass->origin_x), (float32_t)(drawn.y - pass->origin_y)};
            box.width = fixed(sideways ? size.y : size.x);
            box.height = fixed(sideways ? size.x : size.y);
            box.source = source;
            item_options_t taking = {};
            taking.buttons = POINTER_BUTTON_LEFT | POINTER_BUTTON_RIGHT;
            taking.drag = pass->moves || (pass->options.interactions & DIAGRAM_SELECT);
            taking.edge_scroll = true;
            taking.cursor = application::cursor_t::arrow;
            item_t look = interaction(builder, box);
            style_t flat = {.text = solid(tokens.text)};
            if (look.state == control_state_t::hovered)
            {
                flat.border = solid(tokens.text_muted); // the flat look's hover: an outline round it, as a node's is stronger
                flat.border_width = pixels(1.0f);
            }
            box.style = _diagram_look(builder, "diagram.symbol", look.state, flat);
            if (diagram::selected(*pass->graph, record.id))
            {
                box.style = merge_style(box.style, _diagram_look(builder, "diagram.selection", control_state_t::normal, {.border = solid(tokens.accent), .border_width = pixels(DIAGRAM_SELECTION_WIDTH)}));
            }
            paint_t tint = options.accent.kind != paint_kind_t::unset ? options.accent : box.style.text;
            item_t held = begin_item(builder, box, taking, source);
            icon(builder, *options.figures, options.icon, {.width = size.x, .height = size.y, .turn = record.turn, .mirror = record.mirror, .paint = tint, .id = "symbol"});
            _diagram_declared(pass, {record.id, held.id, 0, node_id, 0, false, true, false});
            if (pass->declared_count && pass->declared[pass->declared_count - 1].node == record.id)
            {
                pass->declared[pass->declared_count - 1].easing = easing;
                pass->declared[pass->declared_count - 1].symbol = true;
            }
            pass->node_open = true;
            pass->node_body = false;
            pass->node_box_open = node_id;
            pass->node_body_open = 0;
            pass->node_labels = pass->zoom >= pass->options.header_zoom;
            list_clear(&pass->rows);
            list_clear(&pass->said);
            return diagram_detail_t::whole;
        }

        // ---- a shaped node --------------------------------------------------------
        // **A node drawn as its outline** (diagram::outline_t, the record's): no header, no chevron and no
        // collapse - its words its title, centred in the rectangle the outline leaves them, and the
        // footprint the outline's own function of that rectangle. **None is sized by the solver**: the
        // words are laid out here, as the leaf will lay them, and the footprint declared fixed, so a
        // diamond twice its words and a pill whose ends are half its height are right in the frame the
        // words change. The outline is drawn as quads from the headless geometry - a fan, a ribbon for a
        // document's foot, a stroke - and is the item's hit, so a press in its footprint's empty corners
        // falls to what lies under it.

        struct _diagram_words_t // a shaped node's words, upright: units
        {
            float64_t width, height;
        };

        // The footprint as drawn round words of `inner_width` x `inner_height` standing upright: the
        // outline's function of its inner rectangle, unturned - the axes swapped under a quarter turn or
        // three, the words staying upright.
        static void _diagram_shaped_footprint(diagram::outline_t outline, bool sideways, float64_t inner_width, float64_t inner_height, float64_t *width, float64_t *height)
        {
            float64_t across = 0.0;
            float64_t down = 0.0;
            diagram::outline_footprint(outline, sideways ? inner_height : inner_width, sideways ? inner_width : inner_height, &across, &down);
            *width = sideways ? down : across;
            *height = sideways ? across : down;
        }

        // The widest words a footprint held to `width` drawn leaves room for at `inner_height`: the
        // footprint's inverse across, by halves - every outline grows across with its words.
        static float64_t _diagram_shaped_room(diagram::outline_t outline, bool sideways, float64_t width, float64_t inner_height)
        {
            float64_t low = 0.0;
            float64_t high = maximum(width, 0.0);
            for (uint32_t step = 0; step < 48; step++)
            {
                float64_t middle = (low + high) * 0.5;
                float64_t across = 0.0;
                float64_t down = 0.0;
                _diagram_shaped_footprint(outline, sideways, middle, inner_height, &across, &down);
                if (across <= width)
                {
                    low = middle;
                }
                else
                {
                    high = middle;
                }
            }
            return low;
        }

        // Words laid out as the leaf lays them - the scope's face and size at the content's scale - on
        // one line, or wrapped at `wrap` units: their rectangle in units, rounded out to a device pixel so
        // the leaf breaks where they were measured. An empty title takes one em by one line. False when the words
        // were not laid out - a refused room, said: a node's size is written back from these, so a refusal
        // measures nothing rather than a node of no words.
        static bool _diagram_measure(builder_t builder, const char *words, float64_t wrap, float32_t points_scale, _diagram_words_t *out)
        {
            bool empty = !words || !words[0];
            pyco::text::text_style_t style = {};
            style.face = face(builder);
            style.pixel_size = font_size(builder) * points_scale;
            pyco::text::layout_options_t options = {};
            if (wrap > 0.0)
            {
                options.wrap = pyco::text::wrap_t::word;
                options.width = (float32_t)(wrap * (float64_t)points_scale);
                options.constrained = true;
            }
            pyco::text::paragraph_t paragraph = pyco::text::layout(text_context(context(builder)), style, string(empty ? "M" : words), options, allocator_temporary());
            if (!paragraph.lines)
            {
                return false;
            }
            *out = {ceil((float64_t)paragraph.size.x) / (float64_t)points_scale, ceil((float64_t)paragraph.size.y) / (float64_t)points_scale};
            if (empty)
            {
                out->width = (float64_t)font_size(builder);
            }
            return true;
        }

        // A shaped node's words' rectangle: on one line, or - held to a width - the room that width leaves
        // with the words wrapped in it. Where the room narrows as the words grow taller (a slant, a pill's
        // ends) it is asked again until what was wrapped fits what it leaves: the breaks at a narrower room
        // whose widest line still fits it are the same.
        static bool _diagram_fit_words(builder_t builder, diagram::outline_t outline, bool sideways, const char *words, float64_t held, float32_t points_scale, _diagram_words_t *out)
        {
            _diagram_words_t line = {};
            if (!_diagram_measure(builder, words, 0.0, points_scale, &line))
            {
                return false;
            }
            if (held <= 0.0)
            {
                *out = line;
                return true;
            }
            float64_t room = _diagram_shaped_room(outline, sideways, held, line.height);
            for (uint32_t round = 0; round < 4; round++)
            {
                _diagram_words_t wrapped = {};
                if (!_diagram_measure(builder, words, room, points_scale, &wrapped))
                {
                    return false;
                }
                float64_t narrower = _diagram_shaped_room(outline, sideways, held, wrapped.height);
                if (wrapped.width <= narrower)
                {
                    *out = {narrower, wrapped.height};
                    return true;
                }
                room = narrower;
            }
            _diagram_words_t last = {};
            if (!_diagram_measure(builder, words, room, points_scale, &last))
            {
                return false;
            }
            *out = {room, last.height};
            return true;
        }

        // ... measured once and kept by node, asked again only where something it was measured from moved.
        // False, nothing kept, when the words were not laid out.
        static bool _diagram_cached_words(builder_t builder, _diagram_pass_t *pass, const diagram::node_description_t &record, const char *words, float64_t held, float32_t points_scale,
                                          _diagram_words_t *out)
        {
            _diagram_measured_t key = {};
            key.words = hash_text(words ? words : "");
            key.width = (float32_t)held;
            key.outline = record.outline;
            key.sideways = ((uint32_t)record.turn & 1u) != 0;
            key.face = face(builder).handle.value;
            key.size = font_size(builder);
            key.scale = points_scale;
            _diagram_measured_t *kept = map_get(pass->state->measured, record.id);
            if (kept && kept->words == key.words && kept->width == key.width && kept->outline == key.outline && kept->sideways == key.sideways && kept->face == key.face &&
                kept->size == key.size && kept->scale == key.scale)
            {
                *out = {kept->inner_width, kept->inner_height};
                return true;
            }
            if (!_diagram_fit_words(builder, key.outline, key.sideways, words, held, points_scale, out))
            {
                return false;
            }
            key.inner_width = out->width;
            key.inner_height = out->height;
            map_set(pass->state->measured, record.id, key);
            return true;
        }

        // A length in units: a pixel width over the scale it is drawn at, a point's as it is.
        static float64_t _diagram_length_units(length_t length, float32_t points_scale) { return length.device_pixels ? (float64_t)length.value / (float64_t)points_scale : (float64_t)length.value; }

        // A polyline of the diagram as points of a box whose corner stands at (`x`, `y`): a gap stays one.
        static vector2_t *_diagram_box_points(const list_t<diagram::route_point_t> &points, float64_t x, float64_t y)
        {
            vector2_t *local = allocate_array<vector2_t>(allocator_temporary(), (size_t)points.length + 1);
            for (uint32_t index = 0; index < points.length; index++)
            {
                local[index] = {(float32_t)(points.data[index].x - x), (float32_t)(points.data[index].y - y)};
            }
            return local;
        }

        static diagram_detail_t _diagram_shaped(builder_t builder, _diagram_pass_t *pass, const diagram::node_description_t &record, const diagram::node_description_t &drawn, bool easing,
                                                bool forced, const diagram_node_options_t &options, source_t source)
        {
            _diagram_state_t *state = pass->state;
            const theme_t &tokens = theme(builder);
            _metrics_t metrics = _metrics(builder);
            float32_t points_scale = scale(builder); // the content's: device pixels a unit at the view's zoom
            bool header_only = pass->zoom < pass->options.header_zoom && !forced;
            bool sideways = ((uint32_t)record.turn & 1u) != 0;
            bool renaming = state->renaming == record.id && pass->edits;
            const char *title = options.title ? options.title : "";
            uint64_t node_id = _diagram_node_id(*pass, record.id);

            // **the footprint round its words**, at its full detail: below the header's zoom it keeps the
            // record's, as a header node keeps its width, and nothing is measured or written back
            // **Words not laid out size nothing**: the node is drawn at its record's size and its size is
            // not written back this frame, never a node shrunk to no words in the app's graph.
            diagram::node_description_t shaped = drawn;
            bool measured = true;
            if (!header_only)
            {
                float64_t held = options.width > 0.0f ? (float64_t)options.width : 0.0;
                _diagram_words_t words = {};
                if (renaming)
                {
                    // one line in the field: its text and an em of room past it, so a character typed this
                    // frame lands in that room and the shape takes it the next; held, the field scrolls
                    measured = _diagram_measure(builder, state->rename_begins ? title : state->rename_text, 0.0, points_scale, &words);
                    words.width += (float64_t)font_size(builder);
                    if (held > 0.0)
                    {
                        words.width = _diagram_shaped_room(record.outline, sideways, held, words.height);
                    }
                }
                else
                {
                    measured = _diagram_cached_words(builder, pass, record, title, held, points_scale, &words);
                }
                if (measured)
                {
                    float64_t width = 0.0;
                    float64_t height = 0.0;
                    _diagram_shaped_footprint(record.outline, sideways, words.width, words.height, &width, &height);
                    shaped.width = (float32_t)(held > 0.0 ? held : width); // the app's width is the footprint's
                    shaped.height = (float32_t)height;
                }
            }

            // its outline, the box's own points from its corner: the item's hit and the fill
            float64_t tolerance = 0.25 / (float64_t)points_scale; // a quarter of a device pixel, in units
            list_t<diagram::route_point_t> outline = {};
            list_init(&outline, allocator_temporary());
            diagram::outline_points(shaped, tolerance, &outline);
            vector2_t *polygon = _diagram_box_points(outline, shaped.x, shaped.y);

            box_t box = {};
            box.id = "node";
            box.key = record.id;
            box.position = position_t::absolute;
            box.offset = {(float32_t)(shaped.x - pass->origin_x), (float32_t)(shaped.y - pass->origin_y)};
            box.width = fixed(shaped.width);
            box.height = fixed(shaped.height);
            box.source = source;
            item_options_t taking = {};
            taking.buttons = POINTER_BUTTON_LEFT | POINTER_BUTTON_RIGHT;
            taking.drag = pass->moves || (pass->options.interactions & DIAGRAM_SELECT);
            taking.edge_scroll = true;
            taking.cursor = application::cursor_t::arrow;
            taking.hit_polygon = polygon;
            taking.hit_polygon_count = outline.length;

            // its look: the app's word, then `diagram.shape`, then the flat
            item_t look = interaction(builder, box);
            style_t flat = {.fill = solid(tokens.background), .border = solid(tokens.border), .border_width = points(metrics.border_width > 0.0f ? metrics.border_width : 1.0f)};
            if (look.state == control_state_t::hovered)
            {
                flat.border = solid(tokens.text_muted); // the flat look's hover: its outline stronger, as a node's
            }
            style_t shape = _diagram_look(builder, "diagram.shape", look.state, flat);
            bool accented = options.accent.kind != paint_kind_t::unset;
            if (accented)
            {
                shape.fill = options.accent;
            }
            paint_t words_paint = shape.text.kind != paint_kind_t::unset ? shape.text : (accented ? solid(tokens.text_on_accent) : solid(tokens.text));
            paint_t edge = shape.border;
            length_t edge_width = shape.border_width.set ? shape.border_width : points(1.0f);
            if (diagram::selected(*pass->graph, record.id))
            {
                style_t selection = _diagram_look(builder, "diagram.selection", control_state_t::normal, {.border = solid(tokens.accent), .border_width = pixels(DIAGRAM_SELECTION_WIDTH)});
                edge = selection.border;
                edge_width = selection.border_width;
            }
            item_t held = begin_item(builder, box, taking, source); // no fill and no border of its own: its outline is its drawing

            // **drawn as quads**: the fill a fan - a document's a ribbon between its top edge and its foot -
            // the outline a stroke inside the footprint, and what it draws inside a stroke of its own
            render_buffer_t buffer = element_render(builder, held.element);
            if (shape.fill.kind != paint_kind_t::unset && outline.length >= 3)
            {
                if (record.outline == diagram::outline_t::document)
                {
                    // its top edge's two corners, then its foot: each point of the foot paired with the point
                    // of the top edge straight across from it
                    uint32_t foot = outline.length - 2;
                    vector2_t *top = allocate_array<vector2_t>(allocator_temporary(), foot);
                    vector2_t start = polygon[0];
                    vector2_t along = {polygon[1].x - start.x, polygon[1].y - start.y};
                    float32_t length_squared = along.x * along.x + along.y * along.y;
                    for (uint32_t index = 0; index < foot; index++)
                    {
                        vector2_t point = polygon[2 + index];
                        float32_t share = length_squared > 0.0f ? ((point.x - start.x) * along.x + (point.y - start.y) * along.y) / length_squared : 0.0f;
                        top[index] = {start.x + along.x * share, start.y + along.y * share};
                    }
                    add_ribbon(buffer, top, polygon + 2, foot, shape.fill);
                }
                else
                {
                    add_convex(buffer, polygon, outline.length, shape.fill);
                }
            }
            if (edge.kind != paint_kind_t::unset)
            {
                // inset by half its width, so it stands inside the footprint as a box's border stands in its box
                float64_t half = _diagram_length_units(edge_width, points_scale) * 0.5;
                diagram::node_description_t inset = shaped;
                inset.x += half;
                inset.y += half;
                inset.width = (float32_t)maximum((float64_t)shaped.width - 2.0 * half, 0.0);
                inset.height = (float32_t)maximum((float64_t)shaped.height - 2.0 * half, 0.0);
                list_t<diagram::route_point_t> ring = {};
                list_init(&ring, allocator_temporary());
                diagram::outline_points(inset, tolerance, &ring);
                add_stroke(buffer, _diagram_box_points(ring, shaped.x, shaped.y), ring.length, {.width = edge_width, .join = shapes::join_t::round, .paint = edge, .closed = true});
                list_t<diagram::route_point_t> lines = {};
                list_init(&lines, allocator_temporary());
                diagram::outline_lines(shaped, tolerance, &lines);
                if (lines.length)
                {
                    add_stroke(buffer, _diagram_box_points(lines, shaped.x, shaped.y), lines.length, {.width = shape.border_width.set ? shape.border_width : points(1.0f), .paint = shape.border});
                }
            }

            // its words in the rectangle the outline leaves them, upright, or the field a rename stands in
            diagram::outline_box_t inner = diagram::outline_inner(shaped);
            box_t words = {};
            words.id = "words";
            words.position = position_t::absolute;
            words.offset = {(float32_t)(inner.x - shaped.x), (float32_t)(inner.y - shaped.y)};
            words.width = fixed((float32_t)inner.width);
            words.height = fixed((float32_t)inner.height);
            words.direction = direction_t::column;
            words.align_x = renaming ? alignment_t::stretch : alignment_t::center;
            words.align_y = alignment_t::center;
            words.overflow = header_only ? overflow_t::clip : overflow_t::visible;
            words.source = source;
            begin_box(builder, words, source);
            if (!_diagram_renaming(builder, pass, record.id, title, source) && title[0])
            {
                bool wraps = header_only || options.width > 0.0f;
                ui::text(builder, title,
                         {.wrap = wraps ? pyco::text::wrap_t::word : pyco::text::wrap_t::none,
                          .align = pyco::text::align_t::center,
                          .width = fixed((float32_t)inner.width),
                          .style = {.text = words_paint},
                          .id = "title",
                          .source = source},
                         source);
            }
            end_box(builder);

            _diagram_declared(pass, {record.id, held.id, 0, node_id, 0, false, !header_only && measured, false}); // unmeasured: not sized, so nothing written back
            if (pass->declared_count && pass->declared[pass->declared_count - 1].node == record.id)
            {
                pass->declared[pass->declared_count - 1].easing = easing;
                pass->declared[pass->declared_count - 1].symbol = true; // no header, no collapse: its whole footprint its header, its ports pins
                pass->declared[pass->declared_count - 1].shaped = true;
                pass->declared[pass->declared_count - 1].shaped_width = shaped.width;
                pass->declared[pass->declared_count - 1].shaped_height = shaped.height;
            }
            pass->node_open = true;
            pass->node_body = false;
            pass->node_box_open = node_id;
            pass->node_body_open = 0;
            pass->node_labels = !header_only;
            list_clear(&pass->rows);
            list_clear(&pass->said);
            return header_only ? diagram_detail_t::header : diagram_detail_t::whole;
        }

        // **How far a node's footprint may stand from a measure of it and be the same size**: a
        // device pixel at the scale it is measured at, and - where the record still holds the size
        // the view wrote - one at the scale it was written at. The write-back writes only past it,
        // and the header's detail draws a header within it of the footprint at the header's width.
        static float32_t _diagram_size_error(const _diagram_pass_t &pass, const diagram::node_description_t &record, float32_t scale)
        {
            const _diagram_written_t *was = map_get(pass.state->written, record.id);
            bool kept = was && was->width == record.width && was->height == record.height; // the record is the size the view wrote, at that scale
            return 1.0f / scale + (kept ? 1.0f / was->scale : 0.0f);
        }

        diagram_detail_t begin_diagram_node(builder_t builder, diagram_view_t *view, diagram::node_t node, const diagram_node_options_t &options, source_t source)
        {
            _diagram_pass_t *pass = view ? (_diagram_pass_t *)view->_frame._pass : nullptr;
            if (!pass || !pass->laid)
            {
                return diagram_detail_t::none;
            }
            if (pass->node_open)
            {
                set_error("ui::begin_diagram_node: a node is still open - end_diagram_node first");
                return diagram_detail_t::none;
            }
            diagram::node_description_t record = {};
            if (!diagram::describe(*pass->graph, node, &record))
            {
                return diagram_detail_t::none;
            }
            source = options.source.file ? options.source : source;
            bool forced = _diagram_forced(*pass, node.id);
            float64_t margin = (float64_t)pass->options.margin / (float64_t)pass->zoom;
            // **where it is drawn**: on its way from where the separation found it to its record,
            // a frame's whole rectangle - and seen where it is drawn as well as where its record is
            diagram::node_description_t drawn = record;
            bool easing = _diagram_eased(*pass, node.id, &drawn.x, &drawn.y, &drawn.width, &drawn.height);
            float64_t view_right = pass->x + (float64_t)pass->viewport.x / (float64_t)pass->zoom + margin;
            float64_t view_bottom = pass->y + (float64_t)pass->viewport.y / (float64_t)pass->zoom + margin;
            bool inside = record.x <= view_right && record.x + (float64_t)record.width >= pass->x - margin && record.y <= view_bottom && record.y + (float64_t)record.height >= pass->y - margin;
            inside = inside || (easing && drawn.x <= view_right && drawn.x + (float64_t)drawn.width >= pass->x - margin && drawn.y <= view_bottom &&
                                drawn.y + (float64_t)drawn.height >= pass->y - margin);
            if (!inside && !forced)
            {
                return diagram_detail_t::none;
            }
            if (record.is_frame)
            {
                return _diagram_frame(builder, pass, drawn, easing, options, source);
            }
            if (record.outline != diagram::outline_t::none)
            {
                // the record wins: place() reads its outline, so its ports stand on it
                if (options.figures)
                {
                    diagnose(builder, diagnostic_kind_t::outline_with_figures, "a diagram node whose record has an outline was declared with figures too: it is drawn as its outline");
                }
                return _diagram_shaped(builder, pass, record, drawn, easing, forced, options, source);
            }
            if (options.figures)
            {
                return _diagram_symbol(builder, pass, record, drawn, easing, options, source);
            }
            const theme_t &tokens = theme(builder);
            _metrics_t metrics = _metrics(builder);
            bool header_only = pass->zoom < pass->options.header_zoom && !forced;
            uint64_t node_id = _diagram_node_id(*pass, node.id);
            float32_t open = animate(builder, child_id(node_id, "open"), record.collapsed ? 0.0f : 1.0f).value;
            bool body = !header_only && open > 0.0f;

            box_t box = {};
            box.id = "node";
            box.key = node.id;
            box.position = position_t::absolute;
            box.offset = {(float32_t)(drawn.x - pass->origin_x), (float32_t)(drawn.y - pass->origin_y)};
            // **At its header's detail a node keeps its footprint's width** where it has one: culling,
            // the overview and the frames stand on the footprint, and so do the ports on its edges, which
            // a node narrowed to its words would no longer reach. Its height is the header's and its
            // title is cut. A node with no footprint yet is as wide as its words.
            if (header_only && record.width > 0.0f)
            {
                // ... **and its header's own width, where that is within the measure's error over
                // the footprint**: a footprint the view wrote is a measure, good to the error the
                // write-back holds it to, and a collapsed node's footprint *is* its header - written
                // at one scale and read here as exact, its title would be cut by a hair at another
                box.width = fit(record.width, record.width + _diagram_size_error(*pass, record, pass->points * pass->zoom));
            }
            else
            {
                box.width = options.width > 0.0f ? fixed(options.width) : fit();
            }
            box.direction = direction_t::column;
            box.align_x = alignment_t::stretch;
            box.overflow = overflow_t::clip; // the rounding cuts the header and the body
            box.source = source;
            item_options_t taking = {};
            taking.buttons = POINTER_BUTTON_LEFT | POINTER_BUTTON_RIGHT;
            taking.drag = pass->moves || (pass->options.interactions & DIAGRAM_SELECT);
            taking.edge_scroll = true; // a node carried to the canvas's edge scrolls the view
            taking.cursor = application::cursor_t::arrow;
            item_t look = interaction(builder, box);
            box.style = _diagram_look(builder, "diagram.node", look.state,
                                      {.fill = solid(tokens.background), .border = solid(tokens.border), .border_width = points(metrics.border_width > 0.0f ? metrics.border_width : 1.0f), .corner_radius = corners(metrics.corner_radius)});
            if (look.state == control_state_t::hovered && theme_style(context(builder), "diagram.node", control_state_t::hovered).border.kind == paint_kind_t::unset)
            {
                box.style.border = solid(tokens.text_muted); // the flat look's hover: its outline stronger
            }
            if (diagram::selected(*pass->graph, node.id))
            {
                box.style = merge_style(box.style, _diagram_look(builder, "diagram.selection", control_state_t::normal, {.border = solid(tokens.accent), .border_width = pixels(DIAGRAM_SELECTION_WIDTH)}));
                box.style.fill = merge_style({.fill = solid(tokens.background)}, theme_style(context(builder), "diagram.node", look.state)).fill;
            }
            item_t held = begin_item(builder, box, taking, source);

            bool accented = options.accent.kind != paint_kind_t::unset;
            box_t header = {};
            header.id = "header";
            header.height = fixed(metrics.control_height);
            header.direction = direction_t::row;
            header.align_y = alignment_t::center;
            header.padding = {points(metrics.padding_x), {}, points(metrics.padding_x * 0.5f), {}};
            header.gap = points(metrics.spacing_x);
            header.style = _diagram_look(builder, "diagram.header", control_state_t::normal, {.fill = solid(_fade(tokens.text, 0.06f))});
            if (accented)
            {
                header.style.fill = options.accent; // a node kind's color is the app's word, over the look's
            }
            begin_box(builder, header, source);
            paint_t words = header.style.text.kind != paint_kind_t::unset ? header.style.text : (accented ? solid(tokens.text_on_accent) : solid(tokens.text));
            _diagram_title(builder, pass, node.id, options.title, words, source);
            uint64_t chevron = 0;
            if (!options.no_collapse && pass->edits)
            {
                chevron = _diagram_chevron(builder, pass, record.collapsed, words, source);
            }
            end_box(builder);

            if (body)
            {
                box_t content = {};
                content.id = "body";
                content.height = open < 1.0f ? revealed(open) : fit();
                content.direction = direction_t::column;
                content.padding = edges(metrics.padding_x, metrics.spacing_y);
                content.gap = points(metrics.spacing_y);
                begin_box(builder, content, source);
            }
            // sized: its rectangle is its footprint - declared whole, or collapsed and shut, and never a
            // body on its way open or shut, whose in-between rectangle is no footprint to write back
            bool sized = !header_only && (open >= 1.0f || !body);
            _diagram_declared(pass, {node.id, held.id, child_id(node_id, "header"), node_id, chevron, false, sized, !body});
            if (pass->declared_count && pass->declared[pass->declared_count - 1].node == node.id)
            {
                pass->declared[pass->declared_count - 1].easing = easing;
            }
            pass->node_open = true;
            pass->node_body = body;
            pass->node_box_open = node_id;
            pass->node_body_open = child_id(node_id, "body");
            pass->node_labels = body && pass->zoom >= pass->options.header_zoom; // not at its header's detail, as a body's controls are not
            list_clear(&pass->rows);
            list_clear(&pass->said);
            return body ? diagram_detail_t::whole : diagram_detail_t::header;
        }

        void end_diagram_node(builder_t builder, diagram_view_t *view)
        {
            _diagram_pass_t *pass = view ? (_diagram_pass_t *)view->_frame._pass : nullptr;
            if (!pass || !pass->node_open)
            {
                set_error("ui::end_diagram_node: no node is open - it follows a begin_diagram_node that said header or whole");
                return;
            }
            if (pass->node_body)
            {
                end_box(builder); // the body
            }
            end_box(builder); // the node, or the frame
            uint64_t box = pass->node_box_open;
            pass->node_open = false;
            pass->node_body = false;
            pass->node_box_open = 0;
            pass->node_body_open = 0;
            if (pass->declared_count && pass->declared[pass->declared_count - 1].box == box && !pass->declared[pass->declared_count - 1].frame)
            {
                _diagram_declared_t &declared = pass->declared[pass->declared_count - 1];
                declared.labels_first = pass->labels.length;
                if (pass->node_labels)
                {
                    _diagram_declare_labels(builder, pass, declared); // in the content, after the node and under its ports
                }
                declared.labels_end = pass->labels.length;
                declared.ports_first = pass->ports.length;
                _diagram_declare_ports(builder, pass, declared, pass->source); // in the content, after the node: over it, its border uncut
                declared.ports_end = pass->ports.length;
            }
            list_clear(&pass->said);
            pass->node_labels = false;
        }

        // ---- after placement: the ground and the sizes --------------------------------------------------

        // **What the ground costs is bounded by the view**: a level of its grid is drawn only while
        // its lines stand DIAGRAM_LINE_SPACING device pixels apart - its dots DIAGRAM_DOT_SPACING,
        // each dot being a record where a line is one across the view - the coarser levels taking
        // over below, so at any zoom the records are the viewport's over that spacing. Each line on a
        // whole device pixel: the content's corner is one.
        static void _diagram_ground(builder_t builder, const _diagram_pass_t &pass, render_buffer_t buffer)
        {
            if (pass.options.ground == diagram_ground_t::none)
            {
                return;
            }
            const theme_t &tokens = theme(builder);
            style_t look = _diagram_look(builder, "diagram.ground", control_state_t::normal, {.border = solid(tokens.border)});
            color_t major_color = look.border.color;
            color_t minor_color = _diagram_look(builder, "diagram.ground.minor", control_state_t::normal, {.border = solid(_fade(major_color, 0.45f))}).border.color;
            float64_t per_unit = (float64_t)pass.points * (float64_t)pass.zoom; // device pixels a diagram unit
            bool dots = pass.options.ground == diagram_ground_t::dots;
            float64_t threshold = dots ? DIAGRAM_DOT_SPACING : DIAGRAM_LINE_SPACING;
            float64_t spacing = (float64_t)pass.options.grid;
            for (uint32_t level = 0; level < 64 && spacing * per_unit < threshold; level++)
            {
                spacing *= (float64_t)pass.options.major;
            }
            // **A grid the 64 levels cannot carry to the threshold stands at the threshold**: an app's
            // grid of 1e-25 units is still 2e-6 after 64 levels of 2, and the lines across a view were then without
            // bound - records every frame. At the threshold the ground is the view's pixels over it, whatever the grid.
            if (spacing * per_unit < threshold)
            {
                spacing = threshold / per_unit;
            }
            float64_t left = pass.x;
            float64_t top = pass.y;
            float64_t right = pass.x + (float64_t)pass.viewport.x / (float64_t)pass.zoom;
            float64_t bottom = pass.y + (float64_t)pass.viewport.y / (float64_t)pass.zoom;
            // The lines' indices, held to +-2^53 as they become integers: a view an app set at 1e30
            // units is an index past int64_t, undefined, and was a walk to INT64_MAX. Held, the first and the last of a
            // far view are the same bound, one line. A view that is no number draws no ground.
            constexpr int64_t INDEX_BOUND = (int64_t)1 << 53;
            int64_t first_x = 0;
            int64_t last_x = 0;
            int64_t first_y = 0;
            int64_t last_y = 0;
            if (!float_to_integer(ceil(left / spacing), -INDEX_BOUND, INDEX_BOUND, &first_x) || !float_to_integer(floor(right / spacing), -INDEX_BOUND, INDEX_BOUND, &last_x) ||
                !float_to_integer(ceil(top / spacing), -INDEX_BOUND, INDEX_BOUND, &first_y) || !float_to_integer(floor(bottom / spacing), -INDEX_BOUND, INDEX_BOUND, &last_y))
            {
                return;
            }
            int64_t major = (int64_t)pass.options.major;
            float64_t pixel = 1.0 / per_unit;
            float32_t span_top = (float32_t)(top - pass.origin_y);
            float32_t span_left = (float32_t)(left - pass.origin_x);
            float32_t span_height = (float32_t)(bottom - top);
            float32_t span_width = (float32_t)(right - left);
            if (!dots)
            {
                for (int64_t column = first_x; column <= last_x; column++)
                {
                    float64_t at = floor(((float64_t)column * spacing - pass.origin_x) * per_unit) / per_unit;
                    bool strong = column % major == 0;
                    add_rect(buffer, {(float32_t)at, span_top, (float32_t)pixel, span_height}, {.fill = solid(strong ? major_color : minor_color)});
                }
                for (int64_t row = first_y; row <= last_y; row++)
                {
                    float64_t at = floor(((float64_t)row * spacing - pass.origin_y) * per_unit) / per_unit;
                    bool strong = row % major == 0;
                    add_rect(buffer, {span_left, (float32_t)at, span_width, (float32_t)pixel}, {.fill = solid(strong ? major_color : minor_color)});
                }
                return;
            }
            for (int64_t row = first_y; row <= last_y; row++)
            {
                float64_t y = floor(((float64_t)row * spacing - pass.origin_y) * per_unit) / per_unit;
                for (int64_t column = first_x; column <= last_x; column++)
                {
                    float64_t x = floor(((float64_t)column * spacing - pass.origin_x) * per_unit) / per_unit;
                    bool strong = column % major == 0 && row % major == 0;
                    float64_t size = (strong ? 3.0 : 2.0) * pixel;
                    add_rect(buffer, {(float32_t)(x - pixel), (float32_t)(y - pixel), (float32_t)size, (float32_t)size}, {.fill = solid(strong ? major_color : minor_color)});
                }
            }
        }

        void _diagram_placed(void *user_data, builder_t builder, element_t element)
        {
            _diagram_pass_t *pass = (_diagram_pass_t *)user_data;
            if (!pass->laid)
            {
                return;
            }
            _diagram_ground(builder, *pass, element_render(builder, element));
            // **A node's size is written back from this frame's rectangle**, only where the node was
            // declared at its full detail and only where it differs from the record by more than the
            // error of both measures. A rectangle's two edges are each
            // snapped, half a pixel an edge, so a measure errs by up to a device pixel at the scale it
            // was solved at - this frame's, and, for the record, the scale its size was written at,
            // which the view keeps for each size it writes while the record still holds that size. A
            // record the view wrote nothing of - just added, read from a file, put back with another
            // size, set by the app - is held to this frame's pixel alone, once. So a pinch moves no
            // version. No edit, and nobody is told.
            map_t<uint64_t, _diagram_written_t> *written = pass->state->written;
            uint32_t node_count = 0;
            uint32_t port_count = 0;
            diagram::node_list(*pass->graph, &node_count);
            diagram::port_list(*pass->graph, &port_count);
            if (written->length > node_count + port_count)
            {
                // kept for the nodes and the ports the graph holds: swept of those gone wherever it holds more
                for (uint32_t slot = 0; map_next(written, &slot); slot++)
                {
                    diagram::element_t kind = diagram::element(*pass->graph, written->keys[slot]);
                    if (kind != diagram::element_t::node && kind != diagram::element_t::port)
                    {
                        map_remove(written, written->keys[slot]);
                    }
                }
            }
            map_t<uint64_t, _diagram_measured_t> *measured = pass->state->measured;
            if (measured->length > node_count)
            {
                // the shaped nodes' measures, swept of the nodes gone the same way
                for (uint32_t slot = 0; map_next(measured, &slot); slot++)
                {
                    if (diagram::element(*pass->graph, measured->keys[slot]) != diagram::element_t::node)
                    {
                        map_remove(measured, measured->keys[slot]);
                    }
                }
            }
            _diagram_separation_scan(pass); // the nodes shut with no open footprint, before anything this frame writes
            _diagram_ports_write_back(pass);
            for (uint32_t index = 0; index < pass->declared_count; index++)
            {
                const _diagram_declared_t &declared = pass->declared[index];
                if (!declared.sized || declared.frame)
                {
                    continue;
                }
                element_result_t solved = element_result(builder, declared.box);
                diagram::node_description_t record = {};
                if (!solved.present || !(solved.scale > 0.0f) || !diagram::describe(*pass->graph, diagram::node_t{declared.node}, &record))
                {
                    continue;
                }
                // a shaped node's size is its own, worked out in units; any other's is what the solver made of it
                float32_t width = declared.shaped ? declared.shaped_width : solved.rectangle.width / solved.scale;
                float32_t height = declared.shaped ? declared.shaped_height : solved.rectangle.height / solved.scale;
                float32_t error = _diagram_size_error(*pass, record, solved.scale);
                // never in a frame that met a refusal: a text not laid out solves a node short of its words
                if ((fabsf(width - record.width) > error || fabsf(height - record.height) > error) && !solved.refused)
                {
                    diagram::write_size(pass->graph, diagram::node_t{declared.node}, width, height);
                    map_set(written, declared.node, _diagram_written_t{width, height, 0.0f, solved.scale});
                }
            }
            // a node expanded since, its open footprint first written just now, separated - after
            // the write-backs and before the routing, so the router routes against where it stands
            _diagram_separation_placed(builder, pass);
            // the wires routed against the records just written - where a marker's anchor
            // routed this frame already, again only where the write-backs moved the version
            _diagram_route_wires(builder, *pass);
            _diagram_wires_draw(builder, pass, element_render(builder, element)); // over the ground and under the nodes, each on its route through the one door
        }
    } // namespace ui
} // namespace pyco
