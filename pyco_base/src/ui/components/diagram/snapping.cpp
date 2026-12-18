// snapping.cpp - the guides of a drag and of the pen. What moves is matched by diagram::snap_guides,
// the value's pure geometry, against what the person saw (decision 5): the nodes the frame before showed - a drag's step
// runs before this frame's cull - that the move does not carry (diagram::carried: what it names, a frame's members and
// the bends that follow), their ports, and the joints in view. The distance is DIAGRAM_GUIDE_DISTANCE points over the
// zoom, so a guide feels the same at every zoom. On an axis where a guide snaps it wins over the grid, and the record
// lands on the coordinate the candidate gives, never on a delta summed frame by frame. What snapped is drawn over the
// nodes in `diagram.guide` - by default the theme's danger - while the gesture is held: its lines, and a mark at each equal gap.

#include "internal.h"

namespace pyco
{
    namespace ui
    {
        void _diagram_guides_carry(_diagram_pass_t *pass)
        {
            _diagram_state_t *state = pass->state;
            list_clear(&state->carried);
            if (pass->options.guides)
            {
                diagram::carried(*pass->graph, state->moving.data, state->moving.length, pass->options.flow, &state->carried);
            }
        }

        // Whether the held move carries an id: its list is in id order.
        static bool _diagram_carries(const _diagram_state_t &state, uint64_t id)
        {
            uint32_t low = 0;
            uint32_t high = state.carried.length;
            while (low < high)
            {
                uint32_t middle = low + (high - low) / 2;
                if (state.carried.data[middle] < id)
                {
                    low = middle + 1;
                }
                else
                {
                    high = middle;
                }
            }
            return low < state.carried.length && state.carried.data[low] == id;
        }

        // **The candidates**: the nodes the frame before showed but what the held move carries and `left_out`, by their
        // records - and, but where boxes alone are asked, their ports and the joints in view, as points.
        static void _diagram_guide_candidates(const _diagram_pass_t &pass, const _diagram_pass_t *before, bool boxes_only, uint64_t left_out, list_t<diagram::guide_candidate_t> *out)
        {
            const _diagram_state_t &state = *pass.state;
            list_t<diagram::port_t> ports = {};
            list_init(&ports, allocator_temporary());
            for (uint32_t index = 0; before && index < before->seen_count; index++)
            {
                uint64_t id = before->seen[index];
                diagram::node_description_t node = {};
                if (id == left_out || _diagram_carries(state, id) || !diagram::describe(*pass.graph, diagram::node_t{id}, &node))
                {
                    continue;
                }
                list_push(out, diagram::guide_candidate_t{{node.x, node.y, (float64_t)node.width, (float64_t)node.height}, false});
                if (boxes_only)
                {
                    continue;
                }
                ports.length = 0;
                diagram::ports_of(*pass.graph, diagram::node_t{id}, &ports);
                for (uint32_t port = 0; port < ports.length; port++)
                {
                    diagram::port_place_t place = {};
                    if (diagram::place(*pass.graph, ports.data[port], pass.options.flow, &place))
                    {
                        list_push(out, diagram::guide_candidate_t{{place.x, place.y, 0.0, 0.0}, true});
                    }
                }
            }
            if (boxes_only)
            {
                return;
            }
            // the joints in view, as the view declares them
            float64_t margin = (float64_t)pass.options.margin / (float64_t)pass.zoom;
            float64_t left = pass.x - margin;
            float64_t top = pass.y - margin;
            float64_t right = pass.x + (float64_t)pass.viewport.x / (float64_t)pass.zoom + margin;
            float64_t bottom = pass.y + (float64_t)pass.viewport.y / (float64_t)pass.zoom + margin;
            uint32_t count = 0;
            const diagram::joint_description_t *joints = diagram::joint_list(*pass.graph, &count);
            for (uint32_t index = 0; index < count; index++)
            {
                const diagram::joint_description_t &joint = joints[index];
                if (joint.id && joint.x >= left && joint.x <= right && joint.y >= top && joint.y <= bottom && joint.id != left_out && !_diagram_carries(state, joint.id))
                {
                    list_push(out, diagram::guide_candidate_t{{joint.x, joint.y, 0.0, 0.0}, true});
                }
            }
        }

        // The guides found, kept for end_diagram: the lines and gap marks of the axes asked.
        static void _diagram_guides_keep(_diagram_pass_t *pass, const diagram::guides_t &found, bool across, bool down)
        {
            for (uint32_t index = 0; index < found.lines.length; index++)
            {
                const diagram::guide_line_t &line = found.lines.data[index];
                if (line.axis == diagram::axis_t::across ? across : down)
                {
                    list_push(&pass->guide_lines, line);
                }
            }
            for (uint32_t index = 0; index < found.gaps.length; index++)
            {
                const diagram::guide_gap_t &gap = found.gaps.data[index];
                if (gap.axis == diagram::axis_t::across ? across : down)
                {
                    list_push(&pass->guide_gaps, gap);
                }
            }
        }

        // **What the guides make of what moves**: the axes that snap, their corrections, and where the winning line lands.
        struct _diagram_guided_t
        {
            bool across, down;
            float64_t dx, dy;
            float64_t from_x, at_x;
            float64_t from_y, at_y;
        };

        // **Where a coordinate lands under a guide**: the winning line's own onto the candidate's, exactly,
        // and anything else by the correction - `from + (at - from)` misses `at` near an axis's zero.
        static float64_t _diagram_guide_lands(float64_t value, float64_t from, float64_t at, float64_t correction) { return value == from ? at : value + correction; }

        static _diagram_guided_t _diagram_guide(const _diagram_pass_t &pass, const diagram::guide_moving_t &moving, const list_t<diagram::guide_candidate_t> &candidates)
        {
            diagram::guides_t found = {};
            list_init(&found.lines, allocator_temporary());
            list_init(&found.gaps, allocator_temporary());
            diagram::snap_guides(moving, candidates.data, candidates.length, (float64_t)DIAGRAM_GUIDE_DISTANCE / (float64_t)pass.zoom, &found);
            return {found.snapped_x, found.snapped_y, found.dx, found.dy, found.from_x, found.at_x, found.from_y, found.at_y};
        }

        // The lines and marks drawn, asked again of `landed` - what moves where it lands on both axes - so they span what is
        // drawn and not where the hand was; on the axes that snapped alone.
        static void _diagram_guide_landed(_diagram_pass_t *pass, const diagram::guide_moving_t &landed, const list_t<diagram::guide_candidate_t> &candidates, bool across, bool down)
        {
            if (!across && !down)
            {
                return;
            }
            diagram::guides_t found = {};
            list_init(&found.lines, allocator_temporary());
            list_init(&found.gaps, allocator_temporary());
            diagram::snap_guides(landed, candidates.data, candidates.length, (float64_t)DIAGRAM_GUIDE_DISTANCE / (float64_t)pass->zoom, &found);
            // where it landed on a line, the correction there is none: an axis that would still move is no guide drawn
            _diagram_guides_keep(pass, found, across && found.snapped_x && found.dx == 0.0, down && found.snapped_y && found.dy == 0.0);
        }

        // The grabbed record's corner as it stands: a joint's point, a node's corner.
        void _diagram_grabbed_at(const _diagram_pass_t &pass, float64_t *x, float64_t *y)
        {
            diagram::joint_description_t joint = {};
            diagram::node_description_t node = {};
            if (diagram::describe(*pass.graph, diagram::joint_t{pass.state->grabbed}, &joint))
            {
                *x = joint.x;
                *y = joint.y;
            }
            else if (diagram::describe(*pass.graph, diagram::node_t{pass.state->grabbed}, &node))
            {
                *x = node.x;
                *y = node.y;
            }
        }

        static void _diagram_shifted(diagram::guide_moving_t *moving, list_t<diagram::route_point_t> *points, float64_t dx, float64_t dy)
        {
            moving->box.x += dx;
            moving->box.y += dy;
            for (uint32_t index = 0; index < points->length; index++)
            {
                points->data[index].x += dx;
                points->data[index].y += dy;
            }
        }

        // What moves put where it lands, for the lines drawn there: on an axis the guides snapped by their own landing, and on
        // another by `dx` or `dy`.
        static void _diagram_guides_put(diagram::guide_moving_t *moving, list_t<diagram::route_point_t> *points, const _diagram_guided_t &guided, bool across, bool down,
                                        float64_t dx, float64_t dy)
        {
            moving->box.x = across ? _diagram_guide_lands(moving->box.x, guided.from_x, guided.at_x, guided.dx) : moving->box.x + dx;
            moving->box.y = down ? _diagram_guide_lands(moving->box.y, guided.from_y, guided.at_y, guided.dy) : moving->box.y + dy;
            for (uint32_t index = 0; index < points->length; index++)
            {
                diagram::route_point_t &point = points->data[index];
                point.x = across ? _diagram_guide_lands(point.x, guided.from_x, guided.at_x, guided.dx) : point.x + dx;
                point.y = down ? _diagram_guide_lands(point.y, guided.from_y, guided.at_y, guided.dy) : point.y + dy;
            }
        }

        // **What a held move moves**, where its records stand now: a segment's line as a point, its middle; a
        // joint grabbed its point, and the selection's bounds where more than it moves; a node grabbed the selection's
        // bounds, or its own box, and its own ports as points.
        static diagram::guide_moving_t _diagram_moving(const _diagram_pass_t &pass, list_t<diagram::route_point_t> *points)
        {
            const _diagram_state_t &state = *pass.state;
            diagram::guide_moving_t moving = {};
            points->length = 0;
            diagram::joint_description_t joint = {};
            if (state.move_axis && state.moving.length == 2)
            {
                diagram::joint_description_t other = {};
                diagram::describe(*pass.graph, diagram::joint_t{state.moving.data[0]}, &joint);
                diagram::describe(*pass.graph, diagram::joint_t{state.moving.data[1]}, &other);
                list_push(points, diagram::route_point_t{joint.x + (other.x - joint.x) * 0.5, joint.y + (other.y - joint.y) * 0.5});
            }
            else
            {
                bool any = false;
                float64_t left = 0.0;
                float64_t top = 0.0;
                float64_t right = 0.0;
                float64_t bottom = 0.0;
                for (uint32_t index = 0; index < state.moving.length; index++)
                {
                    diagram::node_description_t node = {};
                    float64_t x = 0.0;
                    float64_t y = 0.0;
                    float64_t width = 0.0;
                    float64_t height = 0.0;
                    if (diagram::describe(*pass.graph, diagram::node_t{state.moving.data[index]}, &node))
                    {
                        x = node.x;
                        y = node.y;
                        width = (float64_t)node.width;
                        height = (float64_t)node.height;
                    }
                    else if (diagram::describe(*pass.graph, diagram::joint_t{state.moving.data[index]}, &joint))
                    {
                        x = joint.x;
                        y = joint.y;
                    }
                    else
                    {
                        continue;
                    }
                    left = any ? minimum(left, x) : x;
                    top = any ? minimum(top, y) : y;
                    right = any ? maximum(right, x + width) : x + width;
                    bottom = any ? maximum(bottom, y + height) : y + height;
                    any = true;
                }
                moving.box = {left, top, right - left, bottom - top};
                diagram::node_description_t alone = {};
                if (state.moving.length == 1 && diagram::describe(*pass.graph, diagram::node_t{state.moving.data[0]}, &alone))
                {
                    // a node alone its own box to the bit: a size reckoned as its ends' difference errs, and a guide
                    // lines its three lines up by one correction only where the two sizes are the records'
                    moving.box = {alone.x, alone.y, (float64_t)alone.width, (float64_t)alone.height};
                }
                if (diagram::describe(*pass.graph, diagram::joint_t{state.grabbed}, &joint))
                {
                    list_push(points, diagram::route_point_t{joint.x, joint.y});
                    moving.boxed = any && state.moving.length > 1;
                }
                else
                {
                    moving.boxed = any;
                    list_t<diagram::port_t> ports = {};
                    list_init(&ports, allocator_temporary());
                    diagram::ports_of(*pass.graph, diagram::node_t{state.grabbed}, &ports);
                    for (uint32_t port = 0; port < ports.length; port++)
                    {
                        diagram::port_place_t place = {};
                        if (diagram::place(*pass.graph, ports.data[port], pass.options.flow, &place))
                        {
                            list_push(points, diagram::route_point_t{place.x, place.y});
                        }
                    }
                }
            }
            moving.points = points->data;
            moving.point_count = points->length;
            return moving;
        }

        void _diagram_move_guides(_diagram_pass_t *pass, const _diagram_pass_t *before, float64_t raw_x, float64_t raw_y, _diagram_move_target_t *target)
        {
            _diagram_state_t *state = pass->state;
            list_t<diagram::guide_candidate_t> candidates = {};
            list_init(&candidates, allocator_temporary());
            _diagram_guide_candidates(*pass, before, false, 0, &candidates);
            list_t<diagram::route_point_t> points = {};
            list_init(&points, allocator_temporary());
            diagram::guide_moving_t moving = _diagram_moving(*pass, &points);
            // where the hand puts it: what stands now, shifted by the hand's travel past where it stands
            float64_t hand_x = state->place_x + raw_x;
            float64_t hand_y = state->place_y + raw_y;
            _diagram_shifted(&moving, &points, hand_x - target->now_x, hand_y - target->now_y);
            _diagram_guided_t guided = _diagram_guide(*pass, moving, candidates);
            // a segment snaps on its across axis alone; where a guide snaps it wins over the grid, and the grabbed record lands -
            // its coordinate as what moves was shifted - on the candidate's exactly where its own is the line that won
            target->guided_x = guided.across && state->move_axis != 2;
            target->guided_y = guided.down && state->move_axis != 1;
            if (target->guided_x)
            {
                target->x = _diagram_guide_lands(target->now_x + (hand_x - target->now_x), guided.from_x, guided.at_x, guided.dx);
                target->landed_x = true;
            }
            if (target->guided_y)
            {
                target->y = _diagram_guide_lands(target->now_y + (hand_y - target->now_y), guided.from_y, guided.at_y, guided.dy);
                target->landed_y = true;
            }
            // drawn where it lands: by the guides' landing, on the coordinate the grid lands on, or where the hand is
            _diagram_guides_put(&moving, &points, guided, target->guided_x, target->guided_y, target->landed_x && !target->guided_x ? target->x - hand_x : 0.0,
                                target->landed_y && !target->guided_y ? target->y - hand_y : 0.0);
            _diagram_guide_landed(pass, moving, candidates, target->guided_x, target->guided_y);
        }

        bool _diagram_resize_guide(_diagram_pass_t *pass, const _diagram_pass_t *before, diagram::axis_t axis, float64_t edge, float64_t from, float64_t to, float64_t *out)
        {
            if (!pass->options.guides)
            {
                return false;
            }
            list_t<diagram::guide_candidate_t> candidates = {};
            list_init(&candidates, allocator_temporary());
            _diagram_guide_candidates(*pass, before, true, pass->state->grabbed, &candidates);
            bool across = axis == diagram::axis_t::across;
            // the moving edge, a line on its axis: a box of no size that way, spanning the frame the other way
            diagram::guide_moving_t moving = {};
            moving.boxed = true;
            moving.box = across ? diagram::guide_box_t{edge, from, 0.0, to - from} : diagram::guide_box_t{from, edge, to - from, 0.0};
            _diagram_guided_t guided = _diagram_guide(*pass, moving, candidates);
            bool snapped = across ? guided.across : guided.down;
            if (!snapped)
            {
                return false;
            }
            *out = across ? _diagram_guide_lands(edge, guided.from_x, guided.at_x, guided.dx) : _diagram_guide_lands(edge, guided.from_y, guided.at_y, guided.dy);
            if (across)
            {
                moving.box.x = *out;
            }
            else
            {
                moving.box.y = *out;
            }
            _diagram_guide_landed(pass, moving, candidates, across, !across);
            return true;
        }

        bool _diagram_pen_guide(_diagram_pass_t *pass, const _diagram_pass_t *before, _diagram_point_t pointer, bool drawn, bool *across, bool *down, _diagram_point_t *out)
        {
            *across = false;
            *down = false;
            if (!pass->options.guides)
            {
                return false;
            }
            list_t<diagram::guide_candidate_t> candidates = {};
            list_init(&candidates, allocator_temporary());
            _diagram_guide_candidates(*pass, before, false, 0, &candidates);
            diagram::route_point_t point = {pointer.x, pointer.y};
            diagram::guide_moving_t moving = {{}, false, &point, 1};
            _diagram_guided_t guided = _diagram_guide(*pass, moving, candidates);
            *across = guided.across;
            *down = guided.down;
            out->x = _diagram_guide_lands(pointer.x, guided.from_x, guided.at_x, guided.dx); // the point the winning line: onto the candidate's exactly
            out->y = _diagram_guide_lands(pointer.y, guided.from_y, guided.at_y, guided.dy);
            if (drawn)
            {
                point = {out->x, out->y};
                _diagram_guide_landed(pass, moving, candidates, guided.across, guided.down);
            }
            return guided.across || guided.down;
        }

        // ---- the drawing -------------------------------------------------------------------------------------

        struct _diagram_guide_box_t // a rectangle of whole device pixels, from the view's origin
        {
            float32_t left, top, right, bottom;
        };

        // A box laid where nothing laid before covers it: a translucent paint laid twice darkens - the
        // core multiplies each primitive's alpha and composites no group - so what an earlier box holds is cut out of
        // this one, its pieces each laid: a span meeting another on one line merged into it, a crossing left out of the
        // later line, a gap mark's ends beside its bar.
        static void _diagram_guide_lay(const _diagram_pass_t &pass, render_buffer_t buffer, const style_t &paint, list_t<_diagram_guide_box_t> *laid, _diagram_guide_box_t box)
        {
            list_t<_diagram_guide_box_t> pieces = {};
            list_t<_diagram_guide_box_t> next = {};
            list_init(&pieces, allocator_temporary());
            list_init(&next, allocator_temporary());
            if (box.right > box.left && box.bottom > box.top)
            {
                list_push(&pieces, box);
            }
            for (uint32_t index = 0; index < laid->length && pieces.length; index++)
            {
                const _diagram_guide_box_t &cut = laid->data[index];
                next.length = 0;
                for (uint32_t piece = 0; piece < pieces.length; piece++)
                {
                    _diagram_guide_box_t from = pieces.data[piece];
                    if (cut.left >= from.right || cut.right <= from.left || cut.top >= from.bottom || cut.bottom <= from.top)
                    {
                        list_push(&next, from);
                        continue;
                    }
                    float32_t top = maximum(from.top, cut.top);
                    float32_t bottom = minimum(from.bottom, cut.bottom);
                    if (from.top < cut.top)
                    {
                        list_push(&next, _diagram_guide_box_t{from.left, from.top, from.right, cut.top});
                    }
                    if (cut.bottom < from.bottom)
                    {
                        list_push(&next, _diagram_guide_box_t{from.left, cut.bottom, from.right, from.bottom});
                    }
                    if (from.left < cut.left)
                    {
                        list_push(&next, _diagram_guide_box_t{from.left, top, cut.left, bottom});
                    }
                    if (cut.right < from.right)
                    {
                        list_push(&next, _diagram_guide_box_t{cut.right, top, from.right, bottom});
                    }
                }
                list_t<_diagram_guide_box_t> swap = pieces;
                pieces = next;
                next = swap;
            }
            float32_t per_unit = pass.points * pass.zoom;
            for (uint32_t piece = 0; piece < pieces.length; piece++)
            {
                const _diagram_guide_box_t &at = pieces.data[piece];
                list_push(laid, at);
                add_rect(buffer, {at.left / per_unit, at.top / per_unit, (at.right - at.left) / per_unit, (at.bottom - at.top) / per_unit}, paint);
            }
        }

        // A coordinate of the diagram on the nearest whole device pixel, from the view's origin.
        static float32_t _diagram_guide_pixel(const _diagram_pass_t &pass, float64_t at, float64_t origin) { return floorf((float32_t)(at - origin) * pass.points * pass.zoom + 0.5f); }

        void _diagram_guides_draw(builder_t builder, const _diagram_pass_t &pass, render_buffer_t buffer)
        {
            if (!pass.guide_lines.length && !pass.guide_gaps.length)
            {
                return;
            }
            const theme_t &tokens = theme(builder);
            // **in the theme's guide**, its own role: not the accent, which is the selection's,
            // the marquee's and a lit frame's, nor `danger`'s destructive red - a translucent hue in
            // every preset, chosen by eye, and `danger` where a theme leaves it unset; the app's look to set
            color_t guide = tokens.guide.a > 0.0f ? tokens.guide : tokens.danger;
            style_t look = _diagram_look(builder, "diagram.guide", control_state_t::normal, {.fill = solid(guide), .border_width = points(DIAGRAM_GUIDE_WIDTH)});
            style_t paint = {.fill = look.fill};
            // **its width the same on the screen at every zoom**, on whole device pixels - two at a scale of 2 - so it stays
            // crisp, and centred on its coordinate
            float32_t width = look.border_width.set ? look.border_width.value : DIAGRAM_GUIDE_WIDTH;
            float32_t thick = maximum(floorf(width * pass.points + 0.5f), 1.0f);
            float32_t before = floorf(thick * 0.5f);                                          // device pixels of it before its coordinate
            float32_t tick = maximum(floorf(DIAGRAM_GUIDE_TICK * pass.points + 0.5f), thick); // a gap mark's end
            list_t<_diagram_guide_box_t> laid = {};
            list_init(&laid, allocator_temporary());
            for (uint32_t index = 0; index < pass.guide_lines.length; index++)
            {
                const diagram::guide_line_t &line = pass.guide_lines.data[index];
                if (line.axis == diagram::axis_t::across) // a line at x, running down
                {
                    float32_t x = _diagram_guide_pixel(pass, line.at, pass.origin_x) - before;
                    _diagram_guide_lay(pass, buffer, paint, &laid, {x, _diagram_guide_pixel(pass, line.from, pass.origin_y), x + thick, _diagram_guide_pixel(pass, line.to, pass.origin_y)});
                }
                else
                {
                    float32_t y = _diagram_guide_pixel(pass, line.at, pass.origin_y) - before;
                    _diagram_guide_lay(pass, buffer, paint, &laid, {_diagram_guide_pixel(pass, line.from, pass.origin_x), y, _diagram_guide_pixel(pass, line.to, pass.origin_x), y + thick});
                }
            }
            for (uint32_t index = 0; index < pass.guide_gaps.length; index++)
            {
                const diagram::guide_gap_t &gap = pass.guide_gaps.data[index];
                // its bar, then its two ends across it, each centred on the bar and laid beside it
                if (gap.axis == diagram::axis_t::across) // a gap along x, marked at y
                {
                    float32_t y = _diagram_guide_pixel(pass, gap.mark, pass.origin_y) - before;
                    float32_t left = _diagram_guide_pixel(pass, gap.from, pass.origin_x);
                    float32_t right = _diagram_guide_pixel(pass, gap.to, pass.origin_x);
                    float32_t end_top = y + floorf((thick - tick) * 0.5f);
                    _diagram_guide_lay(pass, buffer, paint, &laid, {left, y, right, y + thick});
                    _diagram_guide_lay(pass, buffer, paint, &laid, {left, end_top, left + thick, end_top + tick});
                    _diagram_guide_lay(pass, buffer, paint, &laid, {right - thick, end_top, right, end_top + tick});
                }
                else
                {
                    float32_t x = _diagram_guide_pixel(pass, gap.mark, pass.origin_x) - before;
                    float32_t top = _diagram_guide_pixel(pass, gap.from, pass.origin_y);
                    float32_t bottom = _diagram_guide_pixel(pass, gap.to, pass.origin_y);
                    float32_t end_left = x + floorf((thick - tick) * 0.5f);
                    _diagram_guide_lay(pass, buffer, paint, &laid, {x, top, x + thick, bottom});
                    _diagram_guide_lay(pass, buffer, paint, &laid, {end_left, top, end_left + tick, top + thick});
                    _diagram_guide_lay(pass, buffer, paint, &laid, {end_left, bottom - thick, end_left + tick, bottom});
                }
            }
        }
    } // namespace ui
} // namespace pyco
