// view.cpp - the canvas the diagram stands on. The mapping between the diagram
// and the screen, the content's origin, the pan and the zoom, the view's own easing, the requests,
// the ground and the overview, and begin_diagram / end_diagram round everything.
//
// The construction:
//  - **The outer box is the app's** (`options.box`). In it the canvas, one `begin_item` that is a
//    plain scroll container - its bars, `free_pan` - and the item of the ground: the marquee, the
//    pan, the zoom and the keyboard are its. In the canvas the content, absolute, at the view's
//    zoom (`box_t::zoom`), `fixed` in diagram units, its `placed` drawing the ground; in the content
//    the frames, the nodes, and what is drawn over them. Beside the canvas, the overview.
//  - **The content's origin is the view's own** and the canvas's offset is `(x - origin) * zoom`.
//    The origin moves in whole device pixels - a node left of it or above it, the view within a
//    screenful of it, the view further than DIAGRAM_REACH_PIXELS from it - so within the reach a
//    node's place on screen is the same pixel either side of a move (past it, within a pixel in the
//    frame of a step: a float32 placed 2^20 pixels out, its binade changing at the step), and a
//    float32 a node is declared at stands near the view whatever the diagram's size.
//  - **No eased scroll runs on the canvas**: the view sets no `smooth_wheel` and calls no
//    `scroll_to`, which are the only two things that start one on a container (a track's page,
//    the thumb and the edge scroll write the offset; a swipe's glide is based on the solved offset
//    of the frame before, which already holds a move made in that frame's declaration). So the
//    origin moves by `set_scroll_offset` in the declaration that moves the content, and the view's
//    own moves - a fit, a reveal, a zoom to a point - are eased here, in diagram units, `x`, `y`
//    and `zoom` together, the zoom geometric: a leg in the container's points means nothing across
//    a change of zoom.

#include "internal.h"

namespace pyco
{
    namespace ui
    {
        const uint32_t DIAGRAM_EDGES[DIAGRAM_EDGE_COUNT] = {
            DIAGRAM_EDGE_LEFT,
            DIAGRAM_EDGE_RIGHT,
            DIAGRAM_EDGE_TOP,
            DIAGRAM_EDGE_BOTTOM,
            DIAGRAM_EDGE_LEFT | DIAGRAM_EDGE_TOP,
            DIAGRAM_EDGE_RIGHT | DIAGRAM_EDGE_TOP,
            DIAGRAM_EDGE_LEFT | DIAGRAM_EDGE_BOTTOM,
            DIAGRAM_EDGE_RIGHT | DIAGRAM_EDGE_BOTTOM,
        };

        static constexpr const char *DIAGRAM_STATE_KIND = "pyco.diagram";
        static constexpr const char *DIAGRAM_PASS_KIND = "pyco.diagram.pass";

        struct _diagram_before_t // the `frame` entry: a frame's word to the frame after
        {
            const _diagram_pass_t *pass;
        };

        static void _diagram_state_release(void *value, void *user_data)
        {
            PYCO_UNUSED(user_data);
            _diagram_state_t *state = (_diagram_state_t *)value;
            list_free(&state->before);
            list_free(&state->moving);
            list_free(&state->carried);
            list_free(&state->pen_points);
            list_free(&state->group);
            map_free(&state->group_index);
            list_free(&state->overview_runs);
            list_free(&state->overview_frames);
            if (state->written)
            {
                map_free(state->written);
                free(state->allocator, state->written, sizeof(*state->written));
            }
            if (state->measured)
            {
                map_free(state->measured);
                free(state->allocator, state->measured, sizeof(*state->measured));
            }
            if (state->drawn)
            {
                list_free(&state->drawn->routes);
                list_free(&state->drawn->points);
                list_free(&state->drawn->obstacles);
                free(state->allocator, state->drawn, sizeof(*state->drawn));
            }
            if (state->routing)
            {
                _diagram_routing_free(state->routing, state->allocator);
            }
            if (state->separating)
            {
                _diagram_separating_free(state->separating, state->allocator);
            }
        }

        state_kind_t _diagram_state_kind(context_t owner)
        {
            return register_state(owner, DIAGRAM_STATE_KIND, sizeof(_diagram_state_t), alignof(_diagram_state_t), state_lifetime_t::while_declared, _diagram_state_release, nullptr);
        }

        static state_kind_t _diagram_pass_kind(context_t owner)
        {
            return register_state(owner, DIAGRAM_PASS_KIND, sizeof(_diagram_before_t), alignof(_diagram_before_t), state_lifetime_t::frame);
        }

        // ---- the diagram's extent ------------------------------------------------------------------

        bool _diagram_box_empty(const _diagram_box_t &box)
        {
            return !(box.right >= box.left) || !(box.bottom >= box.top);
        }

        static _diagram_box_t _diagram_nothing()
        {
            return {INFINITY, INFINITY, -INFINITY, -INFINITY};
        }

        static void _diagram_grow(_diagram_box_t *box, float64_t left, float64_t top, float64_t right, float64_t bottom)
        {
            box->left = minimum(box->left, left);
            box->top = minimum(box->top, top);
            box->right = maximum(box->right, right);
            box->bottom = maximum(box->bottom, bottom);
        }

        _diagram_box_t _diagram_bounds(_diagram_state_t *state, const diagram::graph_t &graph)
        {
            uint64_t now = diagram::version(graph);
            if (!state->bounds_valid || state->bounds_version != now)
            {
                _diagram_box_t box = _diagram_nothing();
                uint32_t count = 0;
                const diagram::node_description_t *nodes = diagram::node_list(graph, &count);
                for (uint32_t index = 0; index < count; index++)
                {
                    _diagram_grow(&box, nodes[index].x, nodes[index].y, nodes[index].x + (float64_t)nodes[index].width, nodes[index].y + (float64_t)nodes[index].height);
                }
                const diagram::joint_description_t *joints = diagram::joint_list(graph, &count);
                for (uint32_t index = 0; index < count; index++)
                {
                    _diagram_grow(&box, joints[index].x, joints[index].y, joints[index].x, joints[index].y);
                }
                state->bounds = box;
                state->bounds_any = !_diagram_box_empty(box);
                state->bounds_version = now;
                state->bounds_valid = true;
            }
            return state->bounds_any ? state->bounds : _diagram_nothing();
        }

        float64_t _diagram_snap(const _diagram_pass_t &pass, float64_t value)
        {
            if (!pass.options.snap)
            {
                return value;
            }
            float64_t grid = (float64_t)pass.options.grid;
            return floor(value / grid + 0.5) * grid;
        }

        float32_t _diagram_clamp_zoom(const _diagram_pass_t &pass, float32_t zoom)
        {
            return clamp(zoom, pass.options.minimum_zoom, pass.options.maximum_zoom);
        }

        // ---- the view's own easing -------------------------------------------------------------------

        static float64_t _diagram_span_x(const _diagram_pass_t &pass, float32_t zoom) { return (float64_t)pass.viewport.x / (float64_t)zoom; }

        // A rectangle of the diagram as the content's own points, each edge on the content's device
        // pixels as the solver puts a box's: the offset and the size in float32, the near edge and the
        // far one each snapped from the content's corner, which stands on a whole pixel. What a box at
        // that place would have been drawn at, for a drawing that is no box.
        rectangle_t _diagram_on_pixels(const _diagram_pass_t &pass, float64_t x, float64_t y, float64_t width, float64_t height)
        {
            float32_t per_unit = pass.points * pass.zoom;
            float32_t left = (float32_t)(x - pass.origin_x) * per_unit;
            float32_t top = (float32_t)(y - pass.origin_y) * per_unit;
            float32_t right = left + (float32_t)width * per_unit;
            float32_t bottom = top + (float32_t)height * per_unit;
            left = floorf(left + 0.5f);
            top = floorf(top + 0.5f);
            right = floorf(right + 0.5f);
            bottom = floorf(bottom + 0.5f);
            return {left / per_unit, top / per_unit, maximum(right - left, 0.0f) / per_unit, maximum(bottom - top, 0.0f) / per_unit};
        }
        static float64_t _diagram_span_y(const _diagram_pass_t &pass, float32_t zoom) { return (float64_t)pass.viewport.y / (float64_t)zoom; }

        static void _diagram_centre_on(_diagram_pass_t *pass, float64_t centre_x, float64_t centre_y, float32_t zoom)
        {
            pass->zoom = zoom;
            pass->x = centre_x - _diagram_span_x(*pass, zoom) * 0.5;
            pass->y = centre_y - _diagram_span_y(*pass, zoom) * 0.5;
        }

        // A move of the view begun from where it is: stepped from the next begin on, the frame it is
        // begun in taking nothing - a clock that begins in a frame begins at nothing. With motion
        // off it is where it is going at once.
        void _diagram_leg(_diagram_pass_t *pass, float64_t centre_x, float64_t centre_y, float32_t zoom)
        {
            _diagram_state_t *state = pass->state;
            zoom = _diagram_clamp_zoom(*pass, zoom);
            if (!(DIAGRAM_VIEW_SECONDS * pass->motion > 0.0f))
            {
                state->leg = false;
                _diagram_centre_on(pass, centre_x, centre_y, zoom);
                return;
            }
            state->leg = true;
            state->from_x = pass->x + _diagram_span_x(*pass, pass->zoom) * 0.5;
            state->from_y = pass->y + _diagram_span_y(*pass, pass->zoom) * 0.5;
            state->from_zoom = pass->zoom;
            state->to_x = centre_x;
            state->to_y = centre_y;
            state->to_zoom = zoom;
            state->elapsed = 0.0f;
        }

        // A leg's step, at begin: the time since the frame before taken whole, the centre straight
        // and the zoom geometric, so a fit across a change of zoom never swings past its target.
        static void _diagram_leg_step(builder_t builder, _diagram_pass_t *pass)
        {
            _diagram_state_t *state = pass->state;
            if (!state->leg)
            {
                return;
            }
            float32_t seconds = DIAGRAM_VIEW_SECONDS * pass->motion;
            state->elapsed += delta(builder);
            float32_t amount = seconds > 0.0f ? clamp(state->elapsed / seconds, 0.0f, 1.0f) : 1.0f;
            if (amount >= 1.0f)
            {
                state->leg = false;
                _diagram_centre_on(pass, state->to_x, state->to_y, state->to_zoom);
                return;
            }
            float64_t eased = (float64_t)easing_evaluate(easing_t{}, amount);
            float32_t zoom = (float32_t)((float64_t)state->from_zoom * pow((float64_t)state->to_zoom / (float64_t)state->from_zoom, eased));
            _diagram_centre_on(pass, state->from_x + (state->to_x - state->from_x) * eased, state->from_y + (state->to_y - state->from_y) * eased, zoom);
            request_frame(builder, 0.0f, pass->source); // still on its way
        }

        _diagram_box_t _diagram_fit_box(const _diagram_pass_t &pass, bool selection)
        {
            if (!selection)
            {
                return _diagram_bounds(pass.state, *pass.graph);
            }
            _diagram_box_t box = _diagram_nothing();
            uint32_t count = 0;
            const uint64_t *ids = diagram::selection(*pass.graph, &count);
            for (uint32_t index = 0; index < count; index++)
            {
                diagram::node_description_t node = {};
                diagram::joint_description_t joint = {};
                if (diagram::describe(*pass.graph, diagram::node_t{ids[index]}, &node))
                {
                    _diagram_grow(&box, node.x, node.y, node.x + (float64_t)node.width, node.y + (float64_t)node.height);
                }
                else if (diagram::describe(*pass.graph, diagram::joint_t{ids[index]}, &joint))
                {
                    _diagram_grow(&box, joint.x, joint.y, joint.x, joint.y);
                }
            }
            return box;
        }

        // The zoom a box is shown whole at, DIAGRAM_FIT_PADDING from the view's edges - and never
        // above 1, which a single small node would otherwise fill the window at.
        static float32_t _diagram_fit_zoom(const _diagram_pass_t &pass, const _diagram_box_t &box)
        {
            float64_t room_x = maximum((float64_t)pass.viewport.x - 2.0 * DIAGRAM_FIT_PADDING, 1.0);
            float64_t room_y = maximum((float64_t)pass.viewport.y - 2.0 * DIAGRAM_FIT_PADDING, 1.0);
            float64_t width = maximum(box.right - box.left, 1.0);
            float64_t height = maximum(box.bottom - box.top, 1.0);
            float32_t zoom = (float32_t)minimum(minimum(room_x / width, room_y / height), 1.0);
            return _diagram_clamp_zoom(pass, zoom);
        }

        void _diagram_fit_to(_diagram_pass_t *pass, const _diagram_box_t &box)
        {
            if (_diagram_box_empty(box) || !pass->laid)
            {
                return;
            }
            _diagram_leg(pass, (box.left + box.right) * 0.5, (box.top + box.bottom) * 0.5, _diagram_fit_zoom(*pass, box));
        }

        // The least move that brings a box into view, DIAGRAM_FIT_PADDING inside its edges, the zoom
        // kept; one larger than the view is centred.
        static float64_t _diagram_reveal_axis(float64_t at, float64_t span, float64_t low, float64_t high, float64_t padding)
        {
            if (high - low + 2.0 * padding > span)
            {
                return (low + high) * 0.5 - span * 0.5;
            }
            if (low - padding < at)
            {
                return low - padding;
            }
            if (high + padding > at + span)
            {
                return high + padding - span;
            }
            return at;
        }

        static void _diagram_zoom_about(_diagram_pass_t *pass, float64_t about_x, float64_t about_y, float32_t zoom)
        {
            zoom = _diagram_clamp_zoom(*pass, zoom);
            float64_t ratio = (float64_t)pass->zoom / (float64_t)zoom;
            pass->x = about_x - (about_x - pass->x) * ratio;
            pass->y = about_y - (about_y - pass->y) * ratio;
            pass->zoom = zoom;
        }

        // ---- the requests ----------------------------------------------------------------------------

        static void _diagram_requests(builder_t builder, _diagram_pass_t *pass)
        {
            diagram_view_t *view = pass->view;
            if (!pass->laid)
            {
                return; // kept until a viewport is known
            }
            float64_t padding = DIAGRAM_FIT_PADDING / (float64_t)pass->zoom;
            if (view->_fit)
            {
                _diagram_fit_to(pass, _diagram_fit_box(*pass, view->_fit == 2));
            }
            if (view->_reveal)
            {
                diagram::node_description_t node = {};
                if (diagram::describe(*pass->graph, diagram::node_t{view->_reveal}, &node))
                {
                    float64_t span_x = _diagram_span_x(*pass, pass->zoom);
                    float64_t span_y = _diagram_span_y(*pass, pass->zoom);
                    float64_t x = _diagram_reveal_axis(pass->x, span_x, node.x, node.x + (float64_t)node.width, padding);
                    float64_t y = _diagram_reveal_axis(pass->y, span_y, node.y, node.y + (float64_t)node.height, padding);
                    _diagram_leg(pass, x + span_x * 0.5, y + span_y * 0.5, pass->zoom);
                }
            }
            if (view->_zoom_requested)
            {
                float32_t zoom = _diagram_clamp_zoom(*pass, view->_zoom_to);
                float64_t ratio = (float64_t)pass->zoom / (float64_t)zoom;
                float64_t x = view->_zoom_about_x - (view->_zoom_about_x - pass->x) * ratio;
                float64_t y = view->_zoom_about_y - (view->_zoom_about_y - pass->y) * ratio;
                _diagram_leg(pass, x + _diagram_span_x(*pass, zoom) * 0.5, y + _diagram_span_y(*pass, zoom) * 0.5, zoom);
            }
            if (view->_step)
            {
                float64_t centre_x = pass->x + _diagram_span_x(*pass, pass->zoom) * 0.5;
                float64_t centre_y = pass->y + _diagram_span_y(*pass, pass->zoom) * 0.5;
                float32_t to = pass->state->leg ? pass->state->to_zoom : pass->zoom; // two asks in one frame, or one during a step, are two steps
                to = (float32_t)((float64_t)to * pow(2.0, 0.5 * (float64_t)view->_step));
                _diagram_leg(pass, centre_x, centre_y, to);
            }
            view->_fit = 0;
            view->_reveal = 0;
            view->_zoom_requested = false;
            view->_step = 0;
            if (pass->state->leg)
            {
                request_frame(builder, 0.0f, pass->source); // its first step is the next begin's
            }
        }

        // ---- the origin --------------------------------------------------------------------------------

        // One axis of the content: the view and the diagram, a screenful each side, held to the reach
        // about the view. The origin moves only where it stands outside [want - span, want] - so a
        // pan moves it a half screenful at a time at most - and **by a whole number of device
        // pixels** at this frame's scale: the content's corner is snapped, and a step of a fraction
        // would move every node by a fraction and some by a pixel.
        static void _diagram_lay_axis(float64_t at, float64_t span, float64_t low, float64_t high, float64_t reach, float64_t per_unit, bool valid, float64_t *origin, float64_t *extent)
        {
            float64_t want_low = maximum(minimum(low, at) - span, at - reach);
            float64_t want_high = minimum(maximum(high, at + span) + span, at + span + reach);
            if (!valid)
            {
                *origin = want_low - span * 0.5;
            }
            else if (*origin > want_low || *origin < want_low - span)
            {
                float64_t pixels = floor((*origin - (want_low - span * 0.5)) * per_unit + 0.5);
                *origin -= pixels / per_unit;
            }
            *extent = want_high - *origin;
        }

        // The offset the canvas is laid out with this frame: the one written, or the one standing.
        static scroll_offset_t _diagram_lay_out(builder_t builder, _diagram_pass_t *pass, const _diagram_frame_t &frame, bool valid, scroll_offset_t offset_now)
        {
            if (!pass->laid)
            {
                pass->origin_x = pass->x;
                pass->origin_y = pass->y;
                pass->content_width = 1.0;
                pass->content_height = 1.0;
                return offset_now;
            }
            // **Frozen while the bar's thumb is held**: the thumb writes an absolute fraction of the
            // content, and a content that moved under it would run away from the hand.
            if (valid && scroll_dragging(builder, pass->canvas_id))
            {
                pass->origin_x = frame.origin_x;
                pass->origin_y = frame.origin_y;
                pass->content_width = frame.content_width;
                pass->content_height = frame.content_height;
                pass->x = frame.origin_x + offset_now.x / (float64_t)pass->zoom;
                pass->y = frame.origin_y + offset_now.y / (float64_t)pass->zoom;
                return offset_now;
            }
            _diagram_box_t bounds = _diagram_bounds(pass->state, *pass->graph);
            bool any = !_diagram_box_empty(bounds);
            float64_t per_unit = (float64_t)pass->zoom * (float64_t)pass->points;
            float64_t reach = DIAGRAM_REACH_PIXELS / per_unit;
            pass->origin_x = frame.origin_x;
            pass->origin_y = frame.origin_y;
            _diagram_lay_axis(pass->x, _diagram_span_x(*pass, pass->zoom), any ? bounds.left : pass->x, any ? bounds.right : pass->x, reach, per_unit, valid, &pass->origin_x, &pass->content_width);
            _diagram_lay_axis(pass->y, _diagram_span_y(*pass, pass->zoom), any ? bounds.top : pass->y, any ? bounds.bottom : pass->y, reach, per_unit, valid, &pass->origin_y, &pass->content_height);
            // written live, so this frame's solve places the content where the view now is
            scroll_offset_t wanted = {(pass->x - pass->origin_x) * (float64_t)pass->zoom, (pass->y - pass->origin_y) * (float64_t)pass->zoom};
            // a view that did not move is the same offset to within the arithmetic's last bits, and a
            // write for nothing would still be a write
            if (fabs(wanted.x - offset_now.x) > 1.0e-7 || fabs(wanted.y - offset_now.y) > 1.0e-7)
            {
                set_scroll_offset(builder, pass->canvas_id, wanted);
                return wanted;
            }
            return offset_now;
        }

        // ---- the looks ------------------------------------------------------------------------------

        style_t _diagram_look(builder_t builder, const char *name, control_state_t state, const style_t &flat)
        {
            return merge_style(flat, theme_style(context(builder), name, state));
        }

        // ---- the overview -----------------------------------------------------------------------------

        static constexpr float32_t DIAGRAM_OVERVIEW_INSET = 12.0f; // points from the canvas's corner

        struct _diagram_overview_map_t // a point of the overview = offset + (diagram - corner) * factor
        {
            float64_t left, top, factor, offset_x, offset_y;
        };

        static _diagram_overview_map_t _diagram_overview_map(const _diagram_box_t &area, vector2_t size)
        {
            float64_t width = maximum(area.right - area.left, 1.0);
            float64_t height = maximum(area.bottom - area.top, 1.0);
            float64_t factor = minimum((float64_t)size.x / width, (float64_t)size.y / height);
            return {area.left, area.top, factor, ((float64_t)size.x - width * factor) * 0.5, ((float64_t)size.y - height * factor) * 0.5};
        }

        // What the overview pictures: the diagram and the view, a little room round them.
        static _diagram_box_t _diagram_overview_area(const _diagram_pass_t &pass)
        {
            _diagram_box_t area = _diagram_bounds(pass.state, *pass.graph);
            _diagram_grow(&area, pass.x, pass.y, pass.x + _diagram_span_x(pass, pass.zoom), pass.y + _diagram_span_y(pass, pass.zoom));
            float64_t room = maximum(area.right - area.left, area.bottom - area.top) * 0.04;
            return {area.left - room, area.top - room, area.right + room, area.bottom + room};
        }

        static vector2_t _diagram_overview_corner(const _diagram_pass_t &pass)
        {
            vector2_t size = {DIAGRAM_OVERVIEW_WIDTH, DIAGRAM_OVERVIEW_HEIGHT};
            bool right = pass.options.overview_corner == diagram_corner_t::bottom_right || pass.options.overview_corner == diagram_corner_t::top_right;
            bool bottom = pass.options.overview_corner == diagram_corner_t::bottom_right || pass.options.overview_corner == diagram_corner_t::bottom_left;
            return {right ? pass.viewport.x - size.x - DIAGRAM_OVERVIEW_INSET : DIAGRAM_OVERVIEW_INSET, bottom ? pass.viewport.y - size.y - DIAGRAM_OVERVIEW_INSET : DIAGRAM_OVERVIEW_INSET};
        }

        // **Its records are bounded by its own size**: every node gathered into cells of
        // DIAGRAM_OVERVIEW_CELL device pixels, and one record a run of marked cells along a row (the
        // code minimap's rule) - built again only where the graph's version or the overview's own
        // mapping moved.
        bool _diagram_overview_grid(vector2_t size, float32_t points, float64_t *cell, uint32_t *columns, uint32_t *rows)
        {
            const int64_t SIDE_MAXIMUM = (int64_t)((float64_t)SOFTWARE_SURFACE_MAXIMUM / (float64_t)DIAGRAM_OVERVIEW_CELL);
            float64_t made = (float64_t)DIAGRAM_OVERVIEW_CELL / (float64_t)points;
            if (made != made)
            {
                return false;
            }
            made = maximum(made, maximum((float64_t)size.x, (float64_t)size.y) / (float64_t)SIDE_MAXIMUM); // an overview is on screen
            int64_t column_count = 1;
            int64_t row_count = 1;
            float_to_integer(floor((float64_t)size.x / made), 1, SIDE_MAXIMUM, &column_count);
            float_to_integer(floor((float64_t)size.y / made), 1, SIDE_MAXIMUM, &row_count);
            *cell = made;
            *columns = (uint32_t)column_count;
            *rows = (uint32_t)row_count;
            return true;
        }

        static void _diagram_overview_build(_diagram_pass_t *pass, const _diagram_box_t &area, vector2_t size)
        {
            _diagram_state_t *state = pass->state;
            uint64_t version = diagram::version(*pass->graph);
            bool same = state->overview_valid && state->overview_version == version && state->overview_area.left == area.left && state->overview_area.top == area.top &&
                        state->overview_area.right == area.right && state->overview_area.bottom == area.bottom && state->overview_size.x == size.x && state->overview_size.y == size.y &&
                        state->overview_scale == pass->points;
            if (same)
            {
                return;
            }
            state->overview_valid = true;
            state->overview_version = version;
            state->overview_area = area;
            state->overview_size = size;
            state->overview_scale = pass->points;
            list_clear(&state->overview_runs);
            list_clear(&state->overview_frames);
            float64_t cell = 0.0;
            uint32_t columns = 0;
            uint32_t rows = 0;
            if (!_diagram_overview_grid(size, pass->points, &cell, &columns, &rows))
            {
                return; // the runs cleared above: no overview
            }
            uint8_t *cells = allocate_array<uint8_t>(allocator_temporary(), (size_t)columns * (size_t)rows); // 1 a frame's, 2 a node's
            if (!cells)
            {
                state->overview_valid = false; // the room refused: no overview this frame, built again the next
                return;
            }
            _diagram_overview_map_t map = _diagram_overview_map(area, size);
            uint32_t count = 0;
            const diagram::node_description_t *nodes = diagram::node_list(*pass->graph, &count);
            for (uint32_t index = 0; index < count; index++)
            {
                const diagram::node_description_t &node = nodes[index];
                float64_t left = map.offset_x + (node.x - map.left) * map.factor;
                float64_t top = map.offset_y + (node.y - map.top) * map.factor;
                float64_t right = left + (float64_t)node.width * map.factor;
                float64_t bottom = top + (float64_t)node.height * map.factor;
                // the node's cells through the pixel boundary: held into the grid as the clamp held them, and
                // a node whose place is no number marks none
                int64_t cell_left = 0;
                int64_t cell_right = 0;
                int64_t cell_top = 0;
                int64_t cell_bottom = 0;
                if (!float_to_integer(floor(left / cell), 0, (int64_t)columns - 1, &cell_left) || !float_to_integer(floor(right / cell), 0, (int64_t)columns - 1, &cell_right) ||
                    !float_to_integer(floor(top / cell), 0, (int64_t)rows - 1, &cell_top) || !float_to_integer(floor(bottom / cell), 0, (int64_t)rows - 1, &cell_bottom))
                {
                    continue;
                }
                uint32_t column_first = (uint32_t)cell_left;
                uint32_t column_last = (uint32_t)cell_right;
                uint32_t row_first = (uint32_t)cell_top;
                uint32_t row_last = (uint32_t)cell_bottom;
                uint8_t mark = node.is_frame ? 1 : 2;
                for (uint32_t row = row_first; row <= row_last; row++)
                {
                    for (uint32_t column = column_first; column <= column_last; column++)
                    {
                        uint8_t *at = &cells[(size_t)row * columns + column];
                        *at = maximum(*at, mark);
                    }
                }
            }
            for (uint32_t row = 0; row < rows; row++)
            {
                uint32_t column = 0;
                while (column < columns)
                {
                    uint8_t mark = cells[(size_t)row * columns + column];
                    uint32_t run = 1;
                    while (column + run < columns && cells[(size_t)row * columns + column + run] == mark)
                    {
                        run++;
                    }
                    if (mark)
                    {
                        rectangle_t rectangle = {(float32_t)(column * cell), (float32_t)(row * cell), (float32_t)(run * cell), (float32_t)cell};
                        list_push(mark == 2 ? &state->overview_runs : &state->overview_frames, rectangle);
                    }
                    column += run;
                }
            }
        }

        static void _diagram_overview(builder_t builder, _diagram_pass_t *pass)
        {
            vector2_t size = {DIAGRAM_OVERVIEW_WIDTH, DIAGRAM_OVERVIEW_HEIGHT};
            _diagram_box_t area = pass->overview_held ? pass->state->overview_area : _diagram_overview_area(*pass);
            _diagram_overview_build(pass, area, size);
            const theme_t &tokens = theme(builder);
            style_t look = _diagram_look(builder, "diagram.overview", control_state_t::normal,
                                         {.fill = solid(_fade(tokens.background_raised, 0.92f)), .border = solid(tokens.border), .border_width = pixels(1.0f), .corner_radius = corners(4.0f)});
            box_t box = {};
            box.id = "overview";
            box.position = position_t::absolute;
            box.offset = _diagram_overview_corner(*pass);
            box.width = fixed(size.x);
            box.height = fixed(size.y);
            box.overflow = overflow_t::clip;
            box.style = look;
            box.source = pass->source;
            item_options_t taking = {};
            taking.drag = (pass->options.interactions & DIAGRAM_PAN) != 0;
            taking.cursor = application::cursor_t::pointer;
            item_t overview = item(builder, box, taking, pass->source);
            render_buffer_t buffer = element_render(builder, overview.element);
            style_t frames = {.fill = solid(_fade(tokens.accent, 0.3f))};
            style_t nodes = {.fill = solid(_fade(tokens.text_muted, 0.75f))};
            for (uint32_t index = 0; index < pass->state->overview_frames.length; index++)
            {
                add_rect(buffer, pass->state->overview_frames.data[index], frames);
            }
            for (uint32_t index = 0; index < pass->state->overview_runs.length; index++)
            {
                add_rect(buffer, pass->state->overview_runs.data[index], nodes);
            }
            _diagram_overview_map_t map = _diagram_overview_map(area, size);
            rectangle_t seen = {(float32_t)(map.offset_x + (pass->x - map.left) * map.factor), (float32_t)(map.offset_y + (pass->y - map.top) * map.factor),
                                (float32_t)(_diagram_span_x(*pass, pass->zoom) * map.factor), (float32_t)(_diagram_span_y(*pass, pass->zoom) * map.factor)};
            add_rect(buffer, seen, {.fill = solid(_fade(tokens.accent, 0.1f)), .border = solid(tokens.accent), .border_width = pixels(1.0f)});
        }

        // A press or a drag on the overview: the view centred on the point under it. **What it
        // pictures stands while it is held** (the grid's rule for a control whose range is a function
        // of what it writes): the area grows by the view, so a map that followed the view it moved
        // would name a point further out under a pointer held still, and the view would run away to
        // the diagram's edge. The area and the map are the press's for the whole of the hold - its
        // input and its drawing - and follow again at the release.
        static bool _diagram_overview_input(builder_t builder, _diagram_pass_t *pass)
        {
            if (!pass->options.overview || !pass->laid || !pass->state->overview_valid || !(pass->options.interactions & DIAGRAM_PAN))
            {
                return false;
            }
            item_t overview = interaction(builder, pass->overview_id);
            if (!overview.held || overview.button != POINTER_BUTTON_LEFT || !(overview.scale > 0.0f))
            {
                return false;
            }
            pass->overview_held = true;
            _diagram_overview_map_t map = _diagram_overview_map(pass->state->overview_area, pass->state->overview_size);
            float64_t at_x = map.left + ((float64_t)(overview.pointer.x / overview.scale) - map.offset_x) / map.factor;
            float64_t at_y = map.top + ((float64_t)(overview.pointer.y / overview.scale) - map.offset_y) / map.factor;
            pass->x = at_x - _diagram_span_x(*pass, pass->zoom) * 0.5;
            pass->y = at_y - _diagram_span_y(*pass, pass->zoom) * 0.5;
            return true;
        }

        // ---- the pan and the zoom -----------------------------------------------------------------------

        // The middle button anywhere on the canvas - on a node or a control in one too, the canvas
        // taking that button for a press inside it (item_options_t::enclosed_buttons) - and Space
        // with the left, through the cover it arms: absolute travel from the press, never deltas
        // added up. A zoom in the middle of it moves where the pan stands, or the next frame's travel
        // would put the view back where the zoom found it.
        static bool _diagram_pan(builder_t builder, _diagram_pass_t *pass, const item_t &canvas, const _diagram_pointer_t &at)
        {
            _diagram_state_t *state = pass->state;
            if (!(pass->options.interactions & DIAGRAM_PAN) || !pass->laid)
            {
                return false;
            }
            if (state->gesture == _diagram_gesture_t::none)
            {
                item_t cover = interaction(builder, pass->cover_id);
                bool middle = canvas.pressed && canvas.button == POINTER_BUTTON_MIDDLE;
                bool space = cover.pressed && cover.button == POINTER_BUTTON_LEFT;
                if (middle || space)
                {
                    state->gesture = _diagram_gesture_t::pan;
                    state->holder = middle ? pass->canvas_id : pass->cover_id;
                    state->pan_pointer = at.canvas;
                    state->pan_x = pass->x;
                    state->pan_y = pass->y;
                }
            }
            if (state->gesture != _diagram_gesture_t::pan)
            {
                return false;
            }
            item_t holder = interaction(builder, state->holder);
            if (!holder.held)
            {
                state->gesture = _diagram_gesture_t::none;
                return false;
            }
            pass->x = state->pan_x - (float64_t)(at.canvas.x - state->pan_pointer.x) / (float64_t)pass->zoom;
            pass->y = state->pan_y - (float64_t)(at.canvas.y - state->pan_pointer.y) / (float64_t)pass->zoom;
            return true;
        }

        // A pinch, Control or Command with the wheel, and - under DIAGRAM_WHEEL_ZOOM - a mouse's
        // notch, each about the pointer: the point under it held in diagram units.
        static bool _diagram_zoom_gesture(_diagram_pass_t *pass, const item_t &canvas, const _diagram_pointer_t &at)
        {
            if (!(pass->options.interactions & (DIAGRAM_ZOOM | DIAGRAM_WHEEL_ZOOM)) || !pass->laid)
            {
                return false;
            }
            float64_t factor = 1.0;
            if (canvas.wheel.y != 0.0f)
            {
                factor *= pow(2.0, (float64_t)canvas.wheel.y / (float64_t)DIAGRAM_ZOOM_NOTCHES);
            }
            if (canvas.pinch_scale > 0.0f && canvas.pinch_scale != 1.0f)
            {
                factor *= (float64_t)canvas.pinch_scale;
            }
            if (factor == 1.0)
            {
                return false;
            }
            float64_t before_x = pass->x;
            float64_t before_y = pass->y;
            _diagram_zoom_about(pass, at.x, at.y, (float32_t)((float64_t)pass->zoom * factor));
            if (pass->state->gesture == _diagram_gesture_t::pan)
            {
                pass->state->pan_x += pass->x - before_x;
                pass->state->pan_y += pass->y - before_y;
            }
            return true;
        }

        // ---- begin and end --------------------------------------------------------------------------------

        static diagram_options_t _diagram_resolved(const diagram_options_t &given)
        {
            diagram_options_t options = given;
            // A grid that is not a finite length above 0 is the default's: an infinity's lines stand at
            // 0 * inf, a place that is no number, and it is what a move would snap to.
            options.grid = options.grid > 0.0f && isfinite(options.grid) ? options.grid : DIAGRAM_GRID;
            options.major = options.major > 1 ? options.major : DIAGRAM_GRID_MAJOR;
            options.header_zoom = options.header_zoom > 0.0f ? options.header_zoom : DIAGRAM_HEADER_ZOOM;
            options.margin = options.margin > 0.0f ? options.margin : DIAGRAM_MARGIN;
            options.minimum_zoom = options.minimum_zoom > 0.0f ? options.minimum_zoom : DIAGRAM_MINIMUM_ZOOM;
            options.maximum_zoom = options.maximum_zoom > 0.0f ? options.maximum_zoom : DIAGRAM_MAXIMUM_ZOOM;
            options.maximum_zoom = maximum(options.maximum_zoom, options.minimum_zoom);
            return options;
        }

        diagram_event_t begin_diagram(builder_t builder, diagram_view_t *view, diagram::graph_t *graph, const diagram_options_t &given, source_t source)
        {
            diagram_event_t event = {};
            if (!view)
            {
                set_error("ui::begin_diagram: the view is required");
                return event;
            }
            view->_frame._pass = nullptr;
            if (!graph || !given.box.id)
            {
                set_error("ui::begin_diagram: the graph and the box's id are required");
                return event;
            }
            context_t owner = context(builder);
            _diagram_pass_t *pass = allocate_struct<_diagram_pass_t>(frame_allocator(builder));
            pass->view = view;
            pass->graph = graph;
            pass->source = given.source.file ? given.source : source;
            pass->options = _diagram_resolved(given);
            pass->interactive = pass->options.interactions != 0;
            pass->moves = (pass->options.interactions & DIAGRAM_MOVE) && !pass->options.read_only;
            pass->edits = (pass->options.interactions & DIAGRAM_EDIT) && !pass->options.read_only;
            pass->points = scale(builder);
            pass->motion = motion_scale(builder);
            const theme_t &tokens = theme(builder);

            box_t outer = pass->options.box;
            outer.source = pass->source;
            begin_box(builder, outer, pass->source);

            // The canvas: a core scroll container, and **no eased leg ever runs on it** - no
            // `smooth_wheel` here and no `scroll_to` of the view's, which are the only two things that
            // start one on a container. So the content's origin moves by `set_scroll_offset` in the
            // declaration that moves it (_diagram_lay_out), a swipe's glide and the edge scroll going on
            // across it, and the view's own moves are eased in diagram units (_diagram_leg_step) -
            // case 4 of `test_ui_diagram_view` is the tell.
            box_t canvas_box = {};
            canvas_box.id = "canvas";
            canvas_box.width = grow();
            canvas_box.height = grow();
            canvas_box.overflow = overflow_t::scroll;
            canvas_box.scrollbars = true;
            canvas_box.free_pan = true; // a diagram is panned, not read: a swipe goes the way the fingers do
            canvas_box.style = _diagram_look(builder, "diagram.ground", control_state_t::normal, {.fill = solid(tokens.background_recessed), .border = solid(tokens.border)});
            canvas_box.style.border = {}; // the ground's border paint is its lines' color (nodes.cpp), not an outline
            canvas_box.source = pass->source;
            item_t canvas = interaction(builder, canvas_box);
            pass->canvas_id = canvas.id;
            pass->content_id = child_id(canvas.id, "content");
            pass->cover_id = child_id(pass->content_id, "cover");
            box_t overview_box = {};
            overview_box.id = "overview";
            pass->overview_id = interaction(builder, overview_box).id;

            _diagram_state_t *state = (_diagram_state_t *)write_state(builder, canvas.id, _diagram_state_kind(owner));
            if (!state)
            {
                // Its room was refused and the frame abandoned: the outer box closed here, and a lost pass
                // handed to the view, unlaid, so its nodes and markers declare nothing and end_diagram closes nothing.
                end_box(builder);
                pass->lost = true;
                view->_frame._pass = pass;
                return event;
            }
            if (!state->allocator)
            {
                state->allocator = allocator(owner);
                list_init(&state->before, state->allocator);
                list_init(&state->moving, state->allocator);
                list_init(&state->carried, state->allocator);
                list_init(&state->pen_points, state->allocator);
                list_init(&state->group, state->allocator);
                map_init(&state->group_index, state->allocator);
                list_init(&state->overview_runs, state->allocator);
                list_init(&state->overview_frames, state->allocator);
                state->written = allocate_struct<map_t<uint64_t, _diagram_written_t>>(state->allocator); // behind a pointer: written after the solve, where the entry's own bytes are this frame's copy
                map_init(state->written, state->allocator);
                state->measured = allocate_struct<map_t<uint64_t, _diagram_measured_t>>(state->allocator); // ... and the shaped nodes' words measured
                map_init(state->measured, state->allocator);
                state->drawn = allocate_struct<_diagram_drawn_t>(state->allocator); // ... and the routes drawn, rewritten there every frame
                list_init(&state->drawn->routes, state->allocator);
                list_init(&state->drawn->points, state->allocator);
                list_init(&state->drawn->obstacles, state->allocator);
                state->routing = allocate_struct<_diagram_routing_t>(state->allocator); // ... and the view's router, routed there and at a marker's anchor
                *state->routing = {};
                state->routing->router.allocator = state->allocator;
                list_init(&state->routing->obstacles, state->allocator);
                list_init(&state->routing->connectors, state->allocator);
                list_init(&state->routing->runs, state->allocator);
                list_init(&state->routing->run_points, state->allocator);
                state->separating = allocate_struct<_diagram_separating_t>(state->allocator); // ... and the separation's: eased, asked and previewed across frames
                *state->separating = {};
                map_init(&state->separating->eases, state->allocator);
                list_init(&state->separating->asked, state->allocator);
                list_init(&state->separating->told, state->allocator);
                list_init(&state->separating->shut, state->allocator);
                list_init(&state->separating->expanded, state->allocator);
                list_init(&state->separating->plan, state->allocator);
            }
            pass->state = state;
            const _diagram_before_t *entry = (const _diagram_before_t *)ui::state(builder, canvas.id, _diagram_pass_kind(owner));
            const _diagram_pass_t *before = entry ? entry->pass : nullptr;
            // the frame records: in the frame's own memory, read by this frame's solve and the frame after's input
            allocator_t *memory = frame_allocator(builder);
            list_init(&pass->ports, memory);
            map_init(&pass->port_index, memory);
            list_init(&pass->rows, memory);
            list_init(&pass->said, memory);
            list_init(&pass->labels, memory);
            list_init(&pass->joints, memory);
            list_init(&pass->guide_lines, memory);
            list_init(&pass->guide_gaps, memory);
            map_init(&pass->kind_of, memory);
            if (pass->options.kind_count && pass->options.kinds)
            {
                // the app's table, copied: what the options point at is read in the solve
                pass->kinds = allocate_array<diagram_kind_t>(memory, pass->options.kind_count);
                memcpy(pass->kinds, pass->options.kinds, sizeof(diagram_kind_t) * pass->options.kind_count);
                pass->kind_count = pass->options.kind_count;
            }
            _diagram_connecting(builder, pass, before);

            // ---- where the view is, before anything this frame moves it -------------------------------
            _diagram_frame_t &frame = view->_frame;
            bool valid = frame.valid && frame.canvas_id == canvas.id;
            scroll_offset_t offset_now = scroll_offset(builder, canvas.id);
            float32_t canvas_scale = canvas.scale > 0.0f ? canvas.scale : pass->points;
            pass->laid = canvas.rectangle.width > 0.0f && canvas.rectangle.height > 0.0f;
            pass->viewport = pass->laid ? vector2_t{canvas.rectangle.width / canvas_scale, canvas.rectangle.height / canvas_scale} : vector2_t{};
            bool outside = !valid || view->x != frame.x || view->y != frame.y || view->zoom != frame.zoom; // the caller set it: what the next frame shows
            if (!outside)
            {
                // the view as laid out, moved by exactly the scroll the core applied since - a swipe,
                // its glide, a bar, the edge scroll - and by nothing else
                pass->x = frame.x + (offset_now.x - frame.offset_x) / (float64_t)frame.zoom;
                pass->y = frame.y + (offset_now.y - frame.offset_y) / (float64_t)frame.zoom;
                pass->zoom = frame.zoom;
                if (offset_now.x != frame.offset_x || offset_now.y != frame.offset_y)
                {
                    state->leg = false; // the person moved it: input on the container ends the view's own move
                }
            }
            else
            {
                pass->x = view->x;
                pass->y = view->y;
                pass->zoom = view->zoom;
                state->leg = false;
            }
            bool fit_now = outside && !(view->zoom > 0.0f); // a fresh view, or one the caller set to a zoom of 0
            pass->zoom = _diagram_clamp_zoom(*pass, pass->zoom > 0.0f ? pass->zoom : 1.0f);

            // ---- the pointer, through what was drawn ----------------------------------------------------
            _diagram_pointer_t at = {};
            at.modifiers = modifiers(builder);
            if (pass->laid)
            {
                vector2_t window = pointer(builder);
                float32_t pixel_x = window.x * pass->points;
                float32_t pixel_y = window.y * pass->points;
                at.canvas = {(pixel_x - canvas.rectangle.x) / canvas_scale, (pixel_y - canvas.rectangle.y) / canvas_scale};
                at.over = at.canvas.x >= 0.0f && at.canvas.y >= 0.0f && at.canvas.x < pass->viewport.x && at.canvas.y < pass->viewport.y;
                element_result_t drawn = element_result(builder, pass->content_id);
                if (valid && !outside && drawn.present && drawn.scale > 0.0f)
                {
                    // last frame's content - its snapped corner and its scale - moved by the scroll since
                    at.x = frame.origin_x + (float64_t)(pixel_x - drawn.rectangle.x) / (float64_t)drawn.scale + (offset_now.x - frame.offset_x) / (float64_t)frame.zoom;
                    at.y = frame.origin_y + (float64_t)(pixel_y - drawn.rectangle.y) / (float64_t)drawn.scale + (offset_now.y - frame.offset_y) / (float64_t)frame.zoom;
                }
                else
                {
                    at.x = pass->x + (float64_t)at.canvas.x / (float64_t)pass->zoom;
                    at.y = pass->y + (float64_t)at.canvas.y / (float64_t)pass->zoom;
                }
            }

            // ---- the view's own input: the zoom, the pan, the overview; then its easing and its requests -
            float64_t input_x = pass->x;
            float64_t input_y = pass->y;
            float32_t input_zoom = pass->zoom;
            bool moved = _diagram_zoom_gesture(pass, canvas, at);
            moved = _diagram_pan(builder, pass, canvas, at) || moved;
            moved = _diagram_overview_input(builder, pass) || moved;
            if (moved)
            {
                state->leg = false;
            }
            _diagram_leg_step(builder, pass);
            if (fit_now && pass->laid)
            {
                // a fresh view, or one the caller set to a zoom of 0: fitted at once, nothing to ease from
                _diagram_box_t box = _diagram_bounds(state, *graph);
                if (!_diagram_box_empty(box))
                {
                    _diagram_centre_on(pass, (box.left + box.right) * 0.5, (box.top + box.bottom) * 0.5, _diagram_fit_zoom(*pass, box));
                }
                state->leg = false;
            }
            _diagram_requests(builder, pass);
            if (pass->x != input_x || pass->y != input_y || pass->zoom != input_zoom)
            {
                // the pointer stays where it is on the canvas: its point of the diagram moved with the view
                at.x = pass->x + (at.x - input_x) * (float64_t)input_zoom / (float64_t)pass->zoom;
                at.y = pass->y + (at.y - input_y) * (float64_t)input_zoom / (float64_t)pass->zoom;
            }

            // ---- what the person did to the graph --------------------------------------------------------
            // the separation's eases stepped first, so what this frame begins takes nothing of it
            _diagram_separation_begin(builder, pass, before, &event);
            if (pass->laid)
            {
                _diagram_gestures(builder, pass, before, canvas, at, &event);
                _diagram_pen(builder, pass, before, canvas, at, &event); // under the pen
                _diagram_ports_input(builder, pass, before, at, &event);
                _diagram_keys(builder, pass, canvas, at, &event);
                _diagram_separation_settle(builder, pass, &event); // what was asked, at rest: before anything is placed or routed
            }

            // ---- the content: its origin, its extent, the offset that places it -----------------------
            scroll_offset_t laid_with = _diagram_lay_out(builder, pass, frame, valid, offset_now);

            event.view_changed = valid && (pass->x != frame.x || pass->y != frame.y || pass->zoom != frame.zoom);
            event.zoom_changed = valid && pass->zoom != frame.zoom;
            event.pointer_valid = at.over;
            _diagram_point_t exact = _diagram_exact_pointer(*pass, at);
            event.pointer_x = at.over ? exact.x : 0.0;
            event.pointer_y = at.over ? exact.y : 0.0;

            if (pass->laid)
            {
                view->x = pass->x; // a view that has no room yet is left as the caller has it: a zoom of 0 still asks for its fit
                view->y = pass->y;
                view->zoom = pass->zoom;
            }
            frame.x = pass->x;
            frame.y = pass->y;
            frame.zoom = pass->zoom;
            frame.origin_x = pass->origin_x;
            frame.origin_y = pass->origin_y;
            frame.content_width = pass->content_width;
            frame.content_height = pass->content_height;
            frame.offset_x = laid_with.x; // the store's own number: the next frame's scroll is what moved it from this
            frame.offset_y = laid_with.y;
            frame.scale = canvas_scale;
            frame.points = pass->points;
            frame.canvas = {canvas.rectangle.x / pass->points, canvas.rectangle.y / pass->points};
            frame.canvas_id = canvas.id;
            frame.content_id = pass->content_id;
            frame.valid = pass->laid;
            frame._pass = pass;
            if (!pass->laid)
            {
                request_frame(builder, 0.0f, pass->source); // the next frame knows its room
            }

            // ---- what is seen, then the canvas and the content opened -------------------------------
            _diagram_cull(builder, pass, before);

            // **Space pans only while the canvas itself has the keyboard** - not where a control in a
            // node has it, nor under a carried drag, each of which owns Space - and for as long as a
            // pan it began is held. Under a carry Space is the put-down's, on the focused item, which
            // is the canvas itself where the canvas has the keyboard: the `!carried` is the only road
            // there, and no copy of a rule that is elsewhere.
            bool pans = (pass->options.interactions & DIAGRAM_PAN) != 0;
            const drag_payload_t *payload = drag_payload(builder);
            bool carried = payload && payload->carried && !payload->ended;
            bool armed = canvas.focused && key_held(builder, application::key_t::space) && !carried;
            pass->cover = pans && pass->laid && (armed || (state->gesture == _diagram_gesture_t::pan && state->holder == pass->cover_id));

            const chord_t *chords = nullptr;
            item_options_t taking = {};
            taking.focusable = pass->interactive;
            taking.no_activation_keys = true; // Space is the pan's, never an activation
            bool selects = (pass->options.interactions & DIAGRAM_SELECT) != 0;
            taking.buttons = POINTER_BUTTON_LEFT | POINTER_BUTTON_RIGHT | (pans ? POINTER_BUTTON_MIDDLE : 0u);
            taking.enclosed_buttons = pans ? POINTER_BUTTON_MIDDLE : 0u; // the middle pans over a node and a control in one, which take none
            taking.drag = selects || pans;
            taking.drag_buttons = (selects ? POINTER_BUTTON_LEFT : 0u) | (pans ? POINTER_BUTTON_MIDDLE : 0u);
            taking.edge_scroll = selects; // a marquee carried to the edge scrolls the view
            if (pass->options.interactions & (DIAGRAM_ZOOM | DIAGRAM_WHEEL_ZOOM))
            {
                taking.wheel = true;
                taking.wheel_modifiers = application::MODIFIER_CONTROL | application::MODIFIER_SUPER; // the page's otherwise, which is what lets a diagram sit in a scrolling page
                taking.wheel_notched = (pass->options.interactions & DIAGRAM_WHEEL_ZOOM) != 0;        // ... but for a mouse's notch: a trackpad's swipe still pans
                taking.pinch = true;
            }
            taking.cursor = state->gesture == _diagram_gesture_t::pan ? application::cursor_t::move : application::cursor_t::arrow; // a pan by the middle; Space's is the cover's
            taking.key_count = _diagram_chords(builder, *pass, canvas.focused, &chords);
            taking.keys = chords;
            begin_item(builder, canvas_box, taking, pass->source);

            box_t content = {};
            content.id = "content";
            content.position = position_t::absolute;
            content.width = fixed((float32_t)pass->content_width);
            content.height = fixed((float32_t)pass->content_height);
            content.zoom = pass->zoom;
            content.placed = {_diagram_placed, pass};
            content.source = pass->source;
            begin_box(builder, content, pass->source);
            if (pass->laid)
            {
                _diagram_declare_joints(builder, pass); // under the nodes, as the wires they stand on are
            }
            return event;
        }

        _diagram_point_t _diagram_exact_pointer(const _diagram_pass_t &pass, const _diagram_pointer_t &pointer)
        {
            return {pass.x + (float64_t)pointer.canvas.x / (float64_t)pass.zoom, pass.y + (float64_t)pointer.canvas.y / (float64_t)pass.zoom};
        }

        const _diagram_pass_t *_diagram_last_pass(builder_t builder, uint64_t canvas_id)
        {
            const _diagram_before_t *entry = canvas_id ? (const _diagram_before_t *)ui::state(builder, canvas_id, _diagram_pass_kind(context(builder))) : nullptr;
            return entry ? entry->pass : nullptr;
        }

        const uint64_t *diagram_seen(const diagram_view_t &view, uint32_t *count)
        {
            const _diagram_pass_t *pass = (const _diagram_pass_t *)view._frame._pass;
            *count = pass ? pass->seen_count : 0;
            return pass ? pass->seen : nullptr;
        }

        void end_diagram(builder_t builder, diagram_view_t *view)
        {
            _diagram_pass_t *pass = view ? (_diagram_pass_t *)view->_frame._pass : nullptr;
            if (!pass)
            {
                return; // begin_diagram refused, and opened nothing
            }
            if (pass->lost)
            {
                view->_frame._pass = nullptr; // begin_diagram closed what it opened
                return;
            }
            if (pass->node_open)
            {
                set_error("ui::end_diagram: a node is still open - end_diagram_node follows a begin_diagram_node that said header or whole");
                end_diagram_node(builder, view);
            }
            while (pass->markers_open)
            {
                set_error("ui::end_diagram: a marker is still open - end_diagram_marker follows begin_diagram_marker");
                end_diagram_marker(builder, view);
            }
            const theme_t &tokens = theme(builder);
            // ---- over the nodes, in the content's own units -----------------------------------------
            // **A drawing is no element** (the preview's rule): the marquee and the frames lit under a
            // move are drawn by one box of no size at the content's corner, past its own rectangle. A
            // box that is no item is passed through by a press, which takes the item under it, and
            // not by a drop or a put-down, whose walk goes out from the innermost element under the
            // pointer - so a box over a port was where a put-down on that port walked from, and never
            // met it (the drag fuzz, seed 1092: a marquee laid in the frame a connection was picked up
            // in, let go in the events of the put-down on its own port, which was refused).
            if (pass->marquee || pass->lit_count || pass->guide_lines.length || pass->guide_gaps.length)
            {
                box_t over = {};
                over.id = "over";
                over.position = position_t::absolute;
                over.width = fixed(0.0f);
                over.height = fixed(0.0f);
                over.source = pass->source;
                ui::box(builder, over, pass->source);
                render_buffer_t buffer = element_render(builder, last(builder));
                if (pass->marquee)
                {
                    style_t look = _diagram_look(builder, "diagram.selection", control_state_t::normal,
                                                 {.fill = solid(_fade(tokens.accent, DIAGRAM_MARQUEE_WASH)), .border = solid(tokens.accent), .border_width = pixels(1.0f)});
                    add_rect(buffer, _diagram_on_pixels(*pass, pass->marquee_box.left, pass->marquee_box.top, pass->marquee_box.right - pass->marquee_box.left, pass->marquee_box.bottom - pass->marquee_box.top), look);
                }
                for (uint32_t index = 0; index < pass->lit_count; index++)
                {
                    diagram::node_description_t frame = {};
                    if (!diagram::describe(*pass->graph, diagram::node_t{pass->lit[index]}, &frame))
                    {
                        continue;
                    }
                    // a frame lit is `diagram.frame` hovered: its outline alone, drawn over the nodes
                    style_t lit = _diagram_look(builder, "diagram.frame", control_state_t::hovered,
                                                {.border = solid(tokens.accent), .border_width = pixels(DIAGRAM_SELECTION_WIDTH), .corner_radius = corners(_metrics(builder).corner_radius_large)});
                    style_t look = {.border = lit.border, .border_width = lit.border_width, .corner_radius = lit.corner_radius};
                    add_rect(buffer, _diagram_on_pixels(*pass, frame.x, frame.y, (float64_t)frame.width, (float64_t)frame.height), look);
                }
                _diagram_guides_draw(builder, *pass, buffer); // what the held gesture or the pen lined up with
            }
            _diagram_separation_preview(builder, pass); // what letting go would move, over the nodes
            _diagram_preview(builder, pass);            // the wire under the hand, over the nodes
            _diagram_pen_preview(builder, pass);        // the pen's drawing and its elbow
            // The cover is an item, which a press and a drop under it both reach - and it is never
            // armed in a frame that sees a carried drag (the rule above): it is no drawing.
            if (pass->cover)
            {
                // Space is armed: a cover over the view takes the left and pans, over every node
                box_t cover = {};
                cover.id = "cover";
                cover.position = position_t::absolute;
                cover.offset = {(float32_t)(pass->x - pass->origin_x), (float32_t)(pass->y - pass->origin_y)};
                cover.width = fixed((float32_t)_diagram_span_x(*pass, pass->zoom));
                cover.height = fixed((float32_t)_diagram_span_y(*pass, pass->zoom));
                item_options_t taking = {};
                taking.drag = true;
                taking.no_blur = true; // the keyboard stays the canvas's
                taking.cursor = application::cursor_t::move;
                item(builder, cover, taking, pass->source);
            }
            end_box(builder); // the content
            end_box(builder); // the canvas
            if (pass->options.overview && pass->laid)
            {
                _diagram_overview(builder, pass);
            }
            end_box(builder); // the outer box
            _diagram_before_t *entry = (_diagram_before_t *)write_state(builder, pass->canvas_id, _diagram_pass_kind(context(builder)));
            if (entry)
            {
                entry->pass = pass; // null: its room was refused and the frame abandoned
            }
            view->_frame._pass = nullptr;
        }

        // ---- the doors -----------------------------------------------------------------------------------

        void diagram_fit(diagram_view_t *view, bool selection)
        {
            view->_fit = selection ? 2u : 1u;
        }

        void diagram_reveal(diagram_view_t *view, diagram::node_t node)
        {
            view->_reveal = node.id;
        }

        void diagram_zoom_to(diagram_view_t *view, float32_t zoom, float64_t about_x, float64_t about_y)
        {
            view->_zoom_requested = true;
            view->_zoom_to = zoom;
            view->_zoom_about_x = about_x;
            view->_zoom_about_y = about_y;
        }

        void diagram_step_zoom(diagram_view_t *view, int32_t direction)
        {
            view->_step += direction;
        }

        void diagram_frame_selection(diagram_view_t *view)
        {
            view->_frame_selection = true;
        }

        void diagram_align(diagram_view_t *view, diagram::alignment_t alignment)
        {
            view->_align = true;
            view->_alignment = alignment;
        }

        void diagram_distribute(diagram_view_t *view, diagram::axis_t axis)
        {
            view->_distribute = true;
            view->_distribute_axis = axis;
        }

        void diagram_separate(builder_t builder, diagram_view_t *view, const diagram::node_t *held, uint32_t count)
        {
            if (!view)
            {
                return;
            }
            // copied into the frame's own memory, with what an earlier call before the next begin asked
            uint32_t total = view->_separate_count + count;
            uint64_t *ids = allocate_array<uint64_t>(frame_allocator(builder), (size_t)total + 1);
            if (view->_separate_count)
            {
                memcpy(ids, view->_separate_held, sizeof(uint64_t) * view->_separate_count);
            }
            for (uint32_t index = 0; index < count; index++)
            {
                ids[view->_separate_count + index] = held[index].id;
            }
            view->_separate = true;
            view->_separate_held = ids;
            view->_separate_count = total;
        }

        void diagram_rename(diagram_view_t *view, diagram::node_t node)
        {
            view->_rename = node.id;
        }

        vector2_t diagram_to_screen(const diagram_view_t &view, float64_t x, float64_t y)
        {
            const _diagram_frame_t &frame = view._frame;
            float64_t ratio = (float64_t)frame.zoom * (float64_t)frame.scale / (float64_t)(frame.points > 0.0f ? frame.points : 1.0f);
            return {(float32_t)((float64_t)frame.canvas.x + (x - frame.x) * ratio), (float32_t)((float64_t)frame.canvas.y + (y - frame.y) * ratio)};
        }

        void diagram_from_screen(const diagram_view_t &view, vector2_t point, float64_t *x, float64_t *y)
        {
            const _diagram_frame_t &frame = view._frame;
            float64_t ratio = (float64_t)frame.zoom * (float64_t)frame.scale / (float64_t)(frame.points > 0.0f ? frame.points : 1.0f);
            *x = frame.x + ((float64_t)point.x - (float64_t)frame.canvas.x) / ratio;
            *y = frame.y + ((float64_t)point.y - (float64_t)frame.canvas.y) / ratio;
        }
    } // namespace ui
} // namespace pyco
