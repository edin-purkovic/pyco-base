// gestures.cpp - what the pointer does to the graph. Read at begin_diagram from
// the items the frame before declared - the canvas's own, each node's, each frame's header and
// edges, each chevron - so a press reports in the frame its input arrived: the selection, a marquee
// from the ground, a move of the selection, a frame's resize, a click, a menu, a collapse.
//
// **Every gesture is one group of events under one `committed`**, kept net while it runs: a record's
// first `before` and its last `after`, by its id, so a drag of five hundred nodes over a thousand
// frames is five hundred events and never half a million. Applied to the graph
// every frame - the graph is what is drawn - and handed out once, at the gesture's end, together with
// the membership every gesture ends in. Escape undoes the group as one; where that undo is
// refused - the app changed under the gesture what it touched - the graph stands and the gesture is
// committed as it stands: what is reported is what happened.

#include "internal.h"

namespace pyco
{
    namespace ui
    {
        // ---- the net group -------------------------------------------------------------------------------

        static bool _diagram_same(const diagram::element_description_t &first, const diagram::element_description_t &second)
        {
            return first.id == second.id && first.x == second.x && first.y == second.y && first.width == second.width && first.height == second.height && first.frame.id == second.frame.id &&
                   first.turn == second.turn && first.mirror == second.mirror && first.outline == second.outline && first.collapsed == second.collapsed && first.is_frame == second.is_frame &&
                   first.pinned == second.pinned &&
                   first.node.id == second.node.id && first.name == second.name && first.kind == second.kind && first.side == second.side && first.placement == second.placement &&
                   first.offset == second.offset && first.written_offset == second.written_offset && first.direction == second.direction && first.capacity == second.capacity &&
                   first.from.id == second.from.id && first.to.id == second.to.id && first.shape == second.shape;
        }

        // Whether a record's `after`, folded into its event at `place`, names something the group
        // adds after that place - which that event would then name before it is there.
        static bool _diagram_names_later(const _diagram_state_t &state, uint32_t place, const diagram::edit_t &edit)
        {
            const uint64_t named[4] = {edit.after.from.id, edit.after.to.id, edit.after.frame.id, edit.after.node.id};
            for (uint32_t index = 0; index < 4; index++)
            {
                const uint32_t *at = named[index] ? map_get(&state.group_index, named[index]) : nullptr;
                if (at && *at > place && state.group.data[*at].before.id == 0)
                {
                    return true;
                }
            }
            return false;
        }

        // **One event a record, the first before and the last after, at the record's first place**:
        // which stands on the events before it so long as a gesture changes no record to name what
        // the group added after that record - each gesture's structural edits are made so, and it
        // is asserted.
        void _diagram_group_add(_diagram_state_t *state, const diagram::edit_t *edits, uint32_t count)
        {
            for (uint32_t index = 0; index < count; index++)
            {
                const diagram::edit_t &edit = edits[index];
                uint64_t id = edit.before.id ? edit.before.id : edit.after.id;
                uint32_t *at = map_get(&state->group_index, id);
                if (at)
                {
                    PYCO_ASSERT(!_diagram_names_later(*state, *at, edit));
                    state->group.data[*at].after = edit.after; // the first before stands, the last after wins
                }
                else
                {
                    map_set(&state->group_index, id, state->group.length);
                    list_push(&state->group, edit);
                }
            }
        }

        // **The gesture's group is the gesture's**: called by its begin, its end and its cancel and by
        // nothing else - a single edit is told through `_diagram_tell`, which touches neither the group
        // nor `moving`.
        void _diagram_group_reset(_diagram_state_t *state)
        {
            list_clear(&state->group);
            map_clear(&state->group_index);
            list_clear(&state->moving);
            list_clear(&state->carried);
        }

        // The group as it stands, a record whose last `after` is its first `before` left out: it
        // changed nothing. In the frame's own memory.
        static uint32_t _diagram_group_net(builder_t builder, const _diagram_state_t &state, const diagram::edit_t **out)
        {
            diagram::edit_t *kept = allocate_array<diagram::edit_t>(frame_allocator(builder), (size_t)state.group.length + 1);
            uint32_t count = 0;
            for (uint32_t index = 0; index < state.group.length; index++)
            {
                const diagram::edit_t &edit = state.group.data[index];
                if (!_diagram_same(edit.before, edit.after))
                {
                    kept[count++] = edit;
                }
            }
            *out = kept;
            return count;
        }

        // **One frame's events may end two of the view's edits** - a move let go and an arrow's nudge
        // in one stalled frame - and an event carries one group: so what an edit tells follows what
        // an earlier one of the frame told, in the order they were made, and the app's undo step is
        // the frame's whole. Written over, the first was lost to the app: never undone, a node left
        // where a move put it (the drag fuzz, run long). `edits` in frame memory.
        static void _diagram_told(builder_t builder, const diagram::edit_t *edits, uint32_t count, diagram_event_t *event)
        {
            if (!count)
            {
                return;
            }
            if (event->committed)
            {
                diagram::edit_t *both = allocate_array<diagram::edit_t>(frame_allocator(builder), (size_t)event->edit_count + count);
                memcpy(both, event->edits, sizeof(diagram::edit_t) * event->edit_count);
                memcpy(both + event->edit_count, edits, sizeof(diagram::edit_t) * count);
                edits = both;
                count += event->edit_count;
            }
            event->edits = edits;
            event->edit_count = count;
            event->committed = true;
        }

        void _diagram_commit(builder_t builder, _diagram_pass_t *pass, diagram_event_t *event)
        {
            const diagram::edit_t *edits = nullptr;
            uint32_t count = _diagram_group_net(builder, *pass->state, &edits);
            _diagram_told(builder, edits, count, event);
            _diagram_group_reset(pass->state);
        }

        // **A single edit is a group of its own** - a port's drop, Alt and a click, a chevron, a split,
        // a key - told beside whatever else the frame told, and never through the group a gesture in
        // flight is building: a drop in the events that had begun a move emptied that move's group
        // and its list of what it moves, and the move ended with nothing to tell (the drag fuzz, run
        // long). Its events are a call's, or a few in a row, each asked of the value the one before
        // left - undone newest first they are exact unfolded; an event that changed nothing is left out.
        // The view makes a frame's steps in its own order and not the events', and that cannot matter:
        // a single edit that changes a record a held gesture holds waits for rest, so steps that
        // interleave touch disjoint records.
        void _diagram_tell(builder_t builder, const diagram::edit_t *edits, uint32_t count, diagram_event_t *event)
        {
            diagram::edit_t *kept = allocate_array<diagram::edit_t>(frame_allocator(builder), (size_t)count + 1);
            uint32_t kept_count = 0;
            for (uint32_t index = 0; index < count; index++)
            {
                if (!_diagram_same(edits[index].before, edits[index].after))
                {
                    kept[kept_count++] = edits[index];
                }
            }
            event->changed = event->changed || kept_count > 0;
            _diagram_told(builder, kept, kept_count, event);
        }

        // **What a gesture changed, tidied**: every joint its events left changed - named or followed,
        // or made - and every node they moved (a pin passing a bend of its run folds it, the bend unchanged),
        // handed to `diagram::tidy`, whose events go to `out`.
        void _diagram_tidy(_diagram_pass_t *pass, const diagram::edit_t *edits, uint32_t count, list_t<diagram::edit_t> *out)
        {
            list_t<uint64_t> ids = {};
            list_init(&ids, allocator_temporary());
            for (uint32_t index = 0; index < count; index++)
            {
                const diagram::edit_t &edit = edits[index];
                bool kind = edit.element == diagram::element_t::joint || edit.element == diagram::element_t::node;
                if (kind && edit.after.id && !_diagram_same(edit.before, edit.after))
                {
                    list_push(&ids, edit.after.id);
                }
            }
            diagram::tidy(pass->graph, ids.data, ids.length, pass->options.flow, out);
        }

        void _diagram_cancel(builder_t builder, _diagram_pass_t *pass, diagram_event_t *event)
        {
            _diagram_state_t *state = pass->state;
            // the net group, undone as one: each record to its first before
            list_t<diagram::edit_t> net = {};
            list_init(&net, allocator_temporary(), state->group.length + 1);
            for (uint32_t index = 0; index < state->group.length; index++)
            {
                if (!_diagram_same(state->group.data[index].before, state->group.data[index].after))
                {
                    list_push(&net, state->group.data[index]);
                }
            }
            if (net.length && diagram::undo(pass->graph, net.data, net.length))
            {
                event->cancelled = true;
                event->changed = true;
                _diagram_group_reset(state);
                return;
            }
            // nothing to put back - or refused, something it touched having been changed under it:
            // the graph stands, and what happened is told
            _diagram_commit(builder, pass, event);
        }

        // ---- the selection ---------------------------------------------------------------------------------

        void _diagram_select(_diagram_pass_t *pass, const uint64_t *ids, uint32_t count, uint64_t active, diagram_event_t *event)
        {
            uint32_t now = 0;
            const uint64_t *selected = diagram::selection(*pass->graph, &now);
            bool same = now == count && (count == 0 || memcmp(selected, ids, sizeof(uint64_t) * count) == 0) && diagram::active(*pass->graph) == active;
            if (same)
            {
                return;
            }
            diagram::clear_selection(pass->graph);
            diagram::select(pass->graph, ids, count);
            diagram::set_active(pass->graph, active);
            event->selection_changed = true;
        }

        static int _diagram_ascending(const void *first, const void *second)
        {
            uint64_t a = *(const uint64_t *)first;
            uint64_t b = *(const uint64_t *)second;
            return a < b ? -1 : (a > b ? 1 : 0);
        }

        // **What a press takes**: a straight wire's whole run - what a person sees as one drawn wire -
        // and anything else itself; in id order.
        static void _diagram_taken(const _diagram_pass_t &pass, uint64_t id, list_t<uint64_t> *out)
        {
            list_t<diagram::wire_t> pieces = {};
            list_init(&pieces, allocator_temporary());
            diagram::run_t run = {};
            if (diagram::element(*pass.graph, id) != diagram::element_t::wire || !diagram::run_of(*pass.graph, diagram::wire_t{id}, &pieces, &run))
            {
                list_push(out, id);
                return;
            }
            for (uint32_t at = 0; at < pieces.length; at++)
            {
                list_push(out, pieces.data[at].id);
            }
            qsort(out->data, out->length, sizeof(uint64_t), _diagram_ascending);
        }

        static void _diagram_select_alone(_diagram_pass_t *pass, uint64_t node, diagram_event_t *event)
        {
            list_t<uint64_t> taken = {};
            list_init(&taken, allocator_temporary());
            _diagram_taken(*pass, node, &taken);
            _diagram_select(pass, taken.data, taken.length, node, event);
        }

        static void _diagram_toggle(_diagram_pass_t *pass, uint64_t node, bool on, diagram_event_t *event)
        {
            list_t<uint64_t> taken = {};
            list_init(&taken, allocator_temporary());
            _diagram_taken(*pass, node, &taken);
            bool same = diagram::active(*pass->graph) == node;
            for (uint32_t at = 0; at < taken.length && same; at++)
            {
                same = diagram::selected(*pass->graph, taken.data[at]) == on;
            }
            if (same)
            {
                return;
            }
            if (on)
            {
                diagram::select(pass->graph, taken.data, taken.length);
            }
            else
            {
                diagram::deselect(pass->graph, taken.data, taken.length);
            }
            diagram::set_active(pass->graph, node);
            event->selection_changed = true;
        }

        // ---- frames: where a node stands at a gesture's end -----------------------------------------------
        // **Membership has one implementation, a pure function over records** (decided
        // at the build O): the innermost frame that holds a footprint whole, over node records in id order,
        // and a gesture's decision played on a copy of the records and answered as a list - which the
        // release applies to the graph, and the separation's preview applies to its own copy and plans
        // over, so that what the preview shows is what the release does.

        static uint32_t _diagram_record_at(const diagram::node_description_t *nodes, uint32_t count, uint64_t id)
        {
            uint32_t low = 0;
            uint32_t high = count;
            while (low < high)
            {
                uint32_t middle = low + (high - low) / 2;
                if (nodes[middle].id < id)
                {
                    low = middle + 1;
                }
                else
                {
                    high = middle;
                }
            }
            return low < count && nodes[low].id == id ? low : UINT32_MAX;
        }

        // Frames a node stands in, by membership.
        static uint32_t _diagram_depth_over(const diagram::node_description_t *nodes, uint32_t count, uint64_t node)
        {
            uint32_t depth = 0;
            uint32_t at = _diagram_record_at(nodes, count, node);
            while (at != UINT32_MAX && nodes[at].frame.id && depth < 64)
            {
                at = _diagram_record_at(nodes, count, nodes[at].frame.id);
                depth++;
            }
            return depth;
        }

        // Is `frame` the node itself or inside it, by membership?
        static bool _diagram_inside_over(const diagram::node_description_t *nodes, uint32_t count, uint64_t frame, uint64_t node)
        {
            uint64_t at = frame;
            for (uint32_t depth = 0; at && depth < 64; depth++)
            {
                if (at == node)
                {
                    return true;
                }
                uint32_t index = _diagram_record_at(nodes, count, at);
                if (index == UINT32_MAX)
                {
                    return false;
                }
                at = nodes[index].frame.id;
            }
            return false;
        }

        uint64_t _diagram_innermost_over(const diagram::node_description_t *nodes, uint32_t count, uint64_t node, float64_t x, float64_t y, float32_t width, float32_t height)
        {
            uint64_t best = 0;
            uint32_t best_depth = 0;
            float64_t best_area = 0.0;
            for (uint32_t index = 0; index < count; index++)
            {
                const diagram::node_description_t &frame = nodes[index];
                if (!frame.is_frame)
                {
                    continue;
                }
                bool holds = frame.x <= x && frame.y <= y && frame.x + (float64_t)frame.width >= x + (float64_t)width && frame.y + (float64_t)frame.height >= y + (float64_t)height;
                if (!holds || _diagram_inside_over(nodes, count, frame.id, node))
                {
                    continue;
                }
                uint32_t depth = _diagram_depth_over(nodes, count, frame.id);
                float64_t area = (float64_t)frame.width * (float64_t)frame.height;
                bool better = !best || depth > best_depth || (depth == best_depth && (area < best_area || (area == best_area && frame.id > best)));
                if (better)
                {
                    best = frame.id;
                    best_depth = depth;
                    best_area = area;
                }
            }
            return best;
        }

        uint64_t _diagram_innermost(const diagram::graph_t &graph, uint64_t node, float64_t x, float64_t y, float32_t width, float32_t height)
        {
            uint32_t count = 0;
            const diagram::node_description_t *nodes = diagram::node_list(graph, &count);
            return _diagram_innermost_over(nodes, count, node, x, y, width, height);
        }

        bool _diagram_records_copy(const diagram::graph_t &graph, allocator_t *allocator, _diagram_records_t *out)
        {
            uint32_t node_count = 0;
            uint32_t joint_count = 0;
            const diagram::node_description_t *nodes = diagram::node_list(graph, &node_count);
            const diagram::joint_description_t *joints = diagram::joint_list(graph, &joint_count);
            list_init(&out->nodes, allocator, node_count + 1);
            list_init(&out->joints, allocator, joint_count + 1);
            if (!list_resize(&out->nodes, node_count) || !list_resize(&out->joints, joint_count))
            {
                set_error("ui: diagram_view: the room to copy %u nodes and %u joints was refused: what the copy was for is not decided this frame", node_count, joint_count);
                list_truncate(&out->nodes, 0);
                list_truncate(&out->joints, 0);
                return false;
            }
            if (node_count)
            {
                memcpy(out->nodes.data, nodes, sizeof(diagram::node_description_t) * node_count);
            }
            if (joint_count)
            {
                memcpy(out->joints.data, joints, sizeof(diagram::joint_description_t) * joint_count);
            }
            return true;
        }

        static uint32_t _diagram_joint_at(const diagram::joint_description_t *joints, uint32_t count, uint64_t id)
        {
            uint32_t low = 0;
            uint32_t high = count;
            while (low < high)
            {
                uint32_t middle = low + (high - low) / 2;
                if (joints[middle].id < id)
                {
                    low = middle + 1;
                }
                else
                {
                    high = middle;
                }
            }
            return low < count && joints[low].id == id ? low : UINT32_MAX;
        }

        void _diagram_membership_step(_diagram_records_t *records, const uint64_t *ids, uint32_t count, list_t<_diagram_member_t> *out)
        {
            const diagram::node_description_t *nodes = records->nodes.data;
            uint32_t node_count = records->nodes.length;
            uint32_t first = out->length;
            // each against the records as the step found them ...
            for (uint32_t index = 0; index < count; index++)
            {
                uint32_t node = _diagram_record_at(nodes, node_count, ids[index]);
                uint32_t joint = node == UINT32_MAX ? _diagram_joint_at(records->joints.data, records->joints.length, ids[index]) : UINT32_MAX;
                if (node == UINT32_MAX && joint == UINT32_MAX)
                {
                    continue;
                }
                // a joint's footprint is its point
                float64_t x = node != UINT32_MAX ? nodes[node].x : records->joints.data[joint].x;
                float64_t y = node != UINT32_MAX ? nodes[node].y : records->joints.data[joint].y;
                float32_t width = node != UINT32_MAX ? nodes[node].width : 0.0f;
                float32_t height = node != UINT32_MAX ? nodes[node].height : 0.0f;
                uint64_t was = node != UINT32_MAX ? nodes[node].frame.id : records->joints.data[joint].frame.id;
                uint64_t into = _diagram_innermost_over(nodes, node_count, ids[index], x, y, width, height);
                if (into != was)
                {
                    list_push(out, _diagram_member_t{ids[index], into});
                }
            }
            // ... then every change applied to them
            for (uint32_t index = first; index < out->length; index++)
            {
                const _diagram_member_t &member = out->data[index];
                uint32_t node = _diagram_record_at(records->nodes.data, records->nodes.length, member.id);
                if (node != UINT32_MAX)
                {
                    records->nodes.data[node].frame = {member.frame};
                }
                else
                {
                    records->joints.data[_diagram_joint_at(records->joints.data, records->joints.length, member.id)].frame = {member.frame};
                }
            }
        }

        bool _diagram_membership_of_gesture(const _diagram_pass_t &pass, _diagram_records_t *records, list_t<_diagram_member_t> *out)
        {
            const _diagram_state_t &state = *pass.state;
            allocator_t *scratch = allocator_temporary();
            if (state.gesture == _diagram_gesture_t::move)
            {
                list_t<uint64_t> roots = {};
                list_init(&roots, scratch);
                if (!_diagram_moved_roots(pass.state, *pass.graph, state.moving.data, state.moving.length, &roots))
                {
                    return false; // refused, and said: nothing decided, no record changed
                }
                _diagram_membership_step(records, roots.data, roots.length, out);
                return true;
            }
            if (state.gesture != _diagram_gesture_t::resize)
            {
                return true;
            }
            uint32_t frame_at = _diagram_record_at(records->nodes.data, records->nodes.length, state.grabbed);
            if (frame_at == UINT32_MAX)
            {
                return true;
            }
            // **a resize**: the frame itself first, going into the innermost frame that holds it; then
            // the nodes wholly inside it or its members - each against the records as the frame's step
            // left them, where it went being what a node inside it asks of its depth
            diagram::node_description_t frame = records->nodes.data[frame_at];
            list_t<uint64_t> touched = {};
            list_init(&touched, scratch);
            for (uint32_t index = 0; index < records->nodes.length; index++)
            {
                const diagram::node_description_t &node = records->nodes.data[index];
                bool held = node.x >= frame.x && node.y >= frame.y && node.x + (float64_t)node.width <= frame.x + (float64_t)frame.width && node.y + (float64_t)node.height <= frame.y + (float64_t)frame.height;
                if (node.id != frame.id && (held || node.frame.id == frame.id))
                {
                    list_push(&touched, node.id);
                }
            }
            _diagram_membership_step(records, &frame.id, 1, out);
            _diagram_membership_step(records, touched.data, touched.length, out);
            return true;
        }

        void _diagram_membership_apply(_diagram_pass_t *pass, const list_t<_diagram_member_t> &decided, list_t<diagram::edit_t> *events)
        {
            for (uint32_t index = 0; index < decided.length; index++)
            {
                uint64_t id = decided.data[index].id;
                diagram::set_frame(pass->graph, &id, 1, diagram::node_t{decided.data[index].frame}, events);
            }
        }

        void _diagram_membership(_diagram_pass_t *pass, const uint64_t *nodes, uint32_t count, list_t<diagram::edit_t> *events)
        {
            _diagram_records_t records = {};
            if (!_diagram_records_copy(*pass->graph, allocator_temporary(), &records))
            {
                return; // refused, and said: no node's frame is changed - each stays in the one it was in
            }
            list_t<_diagram_member_t> decided = {};
            list_init(&decided, allocator_temporary());
            _diagram_membership_step(&records, nodes, count, &decided);
            _diagram_membership_apply(pass, decided, events);
        }

        // What a gesture's end asks of a node or a joint: where it stands and the frame it is in - a
        // joint's footprint being its point.
        static bool _diagram_footprint(const diagram::graph_t &graph, uint64_t id, diagram::node_description_t *record)
        {
            if (diagram::describe(graph, diagram::node_t{id}, record))
            {
                return true;
            }
            diagram::joint_description_t joint = {};
            if (!diagram::describe(graph, diagram::joint_t{id}, &joint))
            {
                return false;
            }
            *record = {};
            record->id = joint.id;
            record->x = joint.x;
            record->y = joint.y;
            record->frame = joint.frame;
            return true;
        }

        bool _diagram_moved_roots(_diagram_state_t *state, const diagram::graph_t &graph, const uint64_t *moving, uint32_t count, list_t<uint64_t> *out)
        {
            // every one's room first, `out`'s length and the count summed by list_reserve_more
            if (!list_reserve_more(out, count))
            {
                if (!state->roots_refusal_said)
                {
                    set_error("ui: diagram_view: the room to list the %u nodes a gesture moved was refused: nothing it would decide of them is done", count);
                    state->roots_refusal_said = true;
                }
                return false;
            }
            state->roots_refusal_said = false;
            for (uint32_t index = 0; index < count; index++)
            {
                diagram::node_description_t record = {};
                if (!_diagram_footprint(graph, moving[index], &record))
                {
                    continue;
                }
                bool carried = false; // by a frame of its own that moved
                uint64_t at = record.frame.id;
                for (uint32_t depth = 0; at && depth < 64 && !carried; depth++)
                {
                    carried = _id_listed(moving, count, at);
                    diagram::node_description_t frame = {};
                    at = diagram::describe(graph, diagram::node_t{at}, &frame) ? frame.frame.id : 0;
                }
                if (!carried)
                {
                    list_push_reserved(out) = moving[index];
                }
            }
            return true;
        }

        // The frames a release would put the moved nodes in: lit while the move runs, by the function
        // the release asks.
        static void _diagram_light(builder_t builder, _diagram_pass_t *pass)
        {
            _diagram_state_t *state = pass->state;
            list_t<uint64_t> roots = {};
            list_init(&roots, allocator_temporary());
            if (!_diagram_moved_roots(state, *pass->graph, state->moving.data, state->moving.length, &roots))
            {
                mark_refused(builder); // refused, and said: no frame lit this frame - a look - and the next asks again
                return;
            }
            uint32_t count = 0;
            const diagram::node_description_t *nodes = diagram::node_list(*pass->graph, &count);
            bool any = false;
            for (uint32_t index = 0; index < count && !any; index++)
            {
                any = nodes[index].is_frame;
            }
            if (!any)
            {
                return;
            }
            pass->lit = allocate_array<uint64_t>(frame_allocator(builder), (size_t)roots.length + 1);
            for (uint32_t index = 0; index < roots.length; index++)
            {
                diagram::node_description_t record = {};
                _diagram_footprint(*pass->graph, roots.data[index], &record);
                uint64_t into = _diagram_innermost_over(nodes, count, record.id, record.x, record.y, record.width, record.height);
                bool listed = false;
                for (uint32_t lit = 0; lit < pass->lit_count; lit++)
                {
                    listed = listed || pass->lit[lit] == into;
                }
                if (into && !listed)
                {
                    pass->lit[pass->lit_count++] = into;
                }
            }
        }

        // ---- the marquee -----------------------------------------------------------------------------------

        // What it selects this frame: what the gesture began with where it adds or toggles, and what
        // the rectangle touches - or holds whole - of the nodes and the frames.
        // Does a segment meet a box (Liang and Barsky's clip)?
        static bool _diagram_segment_meets(_diagram_point_t a, _diagram_point_t b, const _diagram_box_t &box)
        {
            float64_t low = 0.0;
            float64_t high = 1.0;
            float64_t delta[2] = {b.x - a.x, b.y - a.y};
            float64_t start[2] = {a.x, a.y};
            float64_t minimum_of[2] = {box.left, box.top};
            float64_t maximum_of[2] = {box.right, box.bottom};
            for (uint32_t axis = 0; axis < 2; axis++)
            {
                if (delta[axis] == 0.0)
                {
                    if (start[axis] < minimum_of[axis] || start[axis] > maximum_of[axis])
                    {
                        return false;
                    }
                    continue;
                }
                float64_t t0 = (minimum_of[axis] - start[axis]) / delta[axis];
                float64_t t1 = (maximum_of[axis] - start[axis]) / delta[axis];
                low = maximum(low, minimum(t0, t1));
                high = minimum(high, maximum(t0, t1));
                if (low > high)
                {
                    return false;
                }
            }
            return true;
        }

        static int _diagram_id_compare(const void *first, const void *second)
        {
            uint64_t a = *(const uint64_t *)first;
            uint64_t b = *(const uint64_t *)second;
            return a < b ? -1 : (a > b ? 1 : 0);
        }

        // The wires a marquee takes: what its rectangle crosses of each route - the one
        // function's, the route the frame before drew where there is one - or, wholly, those whose
        // two ends it holds.
        static void _diagram_marquee_wires(_diagram_pass_t *pass, const _diagram_box_t &box, list_t<uint64_t> *hits)
        {
            uint32_t count = 0;
            const diagram::wire_description_t *wires = diagram::wire_list(*pass->graph, &count);
            list_t<_diagram_point_t> route = {};
            list_init(&route, allocator_temporary(), 64);
            for (uint32_t index = 0; index < count; index++)
            {
                _diagram_point_t from = {};
                _diagram_point_t to = {};
                diagram::side_t sides[2] = {};
                if (!_diagram_end_point(*pass, wires[index].from.id, &from, &sides[0]) || !_diagram_end_point(*pass, wires[index].to.id, &to, &sides[1]))
                {
                    continue;
                }
                if (pass->options.marquee_wholly)
                {
                    bool holds = from.x >= box.left && from.x <= box.right && from.y >= box.top && from.y <= box.bottom && to.x >= box.left && to.x <= box.right && to.y >= box.top && to.y <= box.bottom;
                    if (holds)
                    {
                        list_push(hits, wires[index].id);
                    }
                    continue;
                }
                const _diagram_point_t *points = nullptr;
                uint32_t length = 0;
                const _diagram_route_t *drawn = _diagram_drawn_route(*pass->state->drawn, wires[index].id);
                if (drawn)
                {
                    points = pass->state->drawn->points.data + drawn->first;
                    length = drawn->count;
                }
                else
                {
                    list_clear(&route);
                    _diagram_route(*pass, from, sides[0], to, sides[1], pass->zoom < pass->options.header_zoom ? diagram::shape_t::straight : wires[index].shape, &route);
                    points = route.data;
                    length = route.length;
                }
                for (uint32_t point = 0; point + 1 < length; point++)
                {
                    if (_diagram_segment_meets(points[point], points[point + 1], box))
                    {
                        list_push(hits, wires[index].id);
                        break;
                    }
                }
            }
        }

        static void _diagram_marquee(_diagram_pass_t *pass, const _diagram_box_t &box, diagram_event_t *event)
        {
            _diagram_state_t *state = pass->state;
            list_t<uint64_t> hits = {};
            list_init(&hits, allocator_temporary());
            diagram::within(*pass->graph, box.left, box.top, box.right - box.left, box.bottom - box.top, pass->options.marquee_wholly, &hits);
            uint32_t kept = 0;
            for (uint32_t index = 0; index < hits.length; index++)
            {
                diagram::node_description_t record = {};
                if (!diagram::describe(*pass->graph, diagram::node_t{hits.data[index]}, &record))
                {
                    hits.data[kept++] = hits.data[index]; // a joint, its point inside
                    continue;
                }
                // a frame is taken only held whole: a marquee drawn on a frame's ground is about what stands on it
                bool whole = record.x >= box.left && record.y >= box.top && record.x + (float64_t)record.width <= box.right && record.y + (float64_t)record.height <= box.bottom;
                if (!record.is_frame || whole)
                {
                    hits.data[kept++] = hits.data[index];
                }
            }
            hits.length = kept;
            _diagram_marquee_wires(pass, box, &hits);
            qsort(hits.data, hits.length, sizeof(uint64_t), _diagram_id_compare); // the merge below walks both in id order
            uint64_t *chosen = allocate_array<uint64_t>(allocator_temporary(), (size_t)hits.length + state->before.length + 1);
            if (!chosen)
            {
                set_error("ui: diagram_view: the room for a marquee's %u hits was refused: the selection is as it was this frame", hits.length);
                return;
            }
            uint32_t count = 0;
            uint32_t first = 0;
            uint32_t second = 0;
            bool keeps = state->additive || state->toggles;
            while (first < (keeps ? state->before.length : 0) || second < hits.length)
            {
                bool from_before = keeps && first < state->before.length;
                bool from_hits = second < hits.length;
                uint64_t a = from_before ? state->before.data[first] : UINT64_MAX;
                uint64_t b = from_hits ? hits.data[second] : UINT64_MAX;
                if (from_before && (!from_hits || a < b))
                {
                    chosen[count++] = a;
                    first++;
                }
                else if (from_hits && (!from_before || b < a))
                {
                    chosen[count++] = b;
                    second++;
                }
                else
                {
                    if (!state->toggles)
                    {
                        chosen[count++] = a; // in both: added is still in, toggled is out
                    }
                    first++;
                    second++;
                }
            }
            _diagram_select(pass, chosen, count, state->before_active, event);
        }

        // ---- the pointer's gestures -------------------------------------------------------------------------

        static void _diagram_begin(_diagram_state_t *state, _diagram_gesture_t gesture, uint64_t holder, uint64_t grabbed, const _diagram_pointer_t &at)
        {
            state->gesture = gesture;
            state->holder = holder;
            state->grabbed = grabbed;
            state->anchor_x = at.x;
            state->anchor_y = at.y;
            state->moved_x = 0.0;
            state->moved_y = 0.0;
            state->move_axis = 0;
            state->segment = false;
            state->over = false;
        }

        static void _diagram_end(_diagram_state_t *state)
        {
            state->gesture = _diagram_gesture_t::none;
            state->holder = 0;
            state->grabbed = 0;
            state->narrow = 0;
            state->ground = false;
            state->over = false;
        }

        // Where the press was: the pointer less the travel the core says the hand made since - the
        // window's distance - so a press, the threshold and a move in one frame's events anchors at
        // the press.
        static void _diagram_anchor_at_press(_diagram_pass_t *pass, const item_t &holder, const _diagram_pointer_t &at)
        {
            float64_t per_unit = (float64_t)pass->points * (float64_t)pass->zoom;
            pass->state->anchor_x = at.x - (float64_t)holder.drag_total.x / per_unit;
            pass->state->anchor_y = at.y - (float64_t)holder.drag_total.y / per_unit;
        }

        // The selection a ground press may put back. **Its room refused**: false, said, and nothing kept - the
        // caller does not arm the press, so no marquee begins whose Escape would put back a selection never kept.
        static bool _diagram_take_before(_diagram_state_t *state, const diagram::graph_t &graph)
        {
            uint32_t count = 0;
            const uint64_t *selected = diagram::selection(graph, &count);
            if (!list_resize(&state->before, count))
            {
                set_error("ui: diagram_view: the room to keep a selection of %u for a marquee was refused: the press begins no gesture", count);
                list_truncate(&state->before, 0);
                return false;
            }
            if (count)
            {
                memcpy(state->before.data, selected, sizeof(uint64_t) * count);
            }
            state->before_active = diagram::active(graph);
            return true;
        }

        // A node's - or a frame header's - press: the selection decided at the press, and a move armed.
        static void _diagram_node_press(_diagram_pass_t *pass, const _diagram_declared_t &declared, const item_t &item, const _diagram_pointer_t &at, diagram_event_t *event)
        {
            _diagram_state_t *state = pass->state;
            bool selects = (pass->options.interactions & DIAGRAM_SELECT) != 0;
            uint64_t node = declared.node;
            if (item.button == POINTER_BUTTON_RIGHT)
            {
                if (selects && !diagram::selected(*pass->graph, node))
                {
                    _diagram_select_alone(pass, node, event); // a menu is about what it was opened on: selected first where it was not
                }
                return;
            }
            if (item.button != POINTER_BUTTON_LEFT || state->gesture != _diagram_gesture_t::none)
            {
                return;
            }
            bool toggles = (at.modifiers & (application::MODIFIER_CONTROL | application::MODIFIER_SUPER)) != 0;
            bool adds = (at.modifiers & application::MODIFIER_SHIFT) != 0;
            if (selects)
            {
                if (toggles)
                {
                    _diagram_toggle(pass, node, !diagram::selected(*pass->graph, node), event);
                }
                else if (adds)
                {
                    _diagram_toggle(pass, node, true, event);
                }
                else if (!diagram::selected(*pass->graph, node))
                {
                    _diagram_select_alone(pass, node, event);
                }
                else
                {
                    state->narrow = node; // kept for a drag; a release with no drag narrows to it
                    if (diagram::active(*pass->graph) != node)
                    {
                        diagram::set_active(pass->graph, node);
                        event->selection_changed = true;
                    }
                }
            }
            uint64_t narrow = state->narrow;
            _diagram_begin(state, _diagram_gesture_t::press, item.id, node, at); // the node's item, or a label of it: held by what was pressed
            state->narrow = narrow;
        }

        // The move begun: the selection where the grabbed node is in it, else that node alone.
        static void _diagram_move_begin(_diagram_pass_t *pass, const item_t &holder, const _diagram_pointer_t &at)
        {
            _diagram_state_t *state = pass->state;
            _diagram_group_reset(state);
            if (diagram::selected(*pass->graph, state->grabbed))
            {
                uint32_t count = 0;
                const uint64_t *selected = diagram::selection(*pass->graph, &count);
                for (uint32_t index = 0; index < count; index++)
                {
                    diagram::element_t kind = diagram::element(*pass->graph, selected[index]);
                    if (kind == diagram::element_t::node || kind == diagram::element_t::joint)
                    {
                        list_push(&state->moving, selected[index]);
                    }
                }
            }
            else
            {
                list_push(&state->moving, state->grabbed);
            }
            diagram::node_description_t record = {};
            diagram::joint_description_t joint = {};
            if (diagram::describe(*pass->graph, diagram::joint_t{state->grabbed}, &joint))
            {
                record.x = joint.x; // a joint grabbed: its point is what snaps
                record.y = joint.y;
            }
            else
            {
                diagram::describe(*pass->graph, diagram::node_t{state->grabbed}, &record);
            }
            state->place_x = record.x;
            state->place_y = record.y;
            state->gesture = _diagram_gesture_t::move;
            _diagram_anchor_at_press(pass, holder, at);
            _diagram_guides_carry(pass);
            _diagram_separation_drop_eases(pass, state->moving.data, state->moving.length); // what the person holds stands where the person puts it
        }

        // ---- a segment dragged across ---------------------------------------------------------------

        // The step from `points[at]` to its neighbour going `way` along them, false past the end - of some length, since
        // a route keeps no point twice in a row (`_diagram_push`, and the router's `_push_point`).
        static bool _diagram_step_from(const _diagram_point_t *points, uint32_t count, uint32_t at, int32_t way, _diagram_point_t *step)
        {
            int64_t next = (int64_t)at + way;
            if (next < 0 || next >= (int64_t)count)
            {
                return false;
            }
            *step = {points[next].x - points[at].x, points[next].y - points[at].y};
            PYCO_ASSERT(step->x != 0.0 || step->y != 0.0);
            return true;
        }

        // A wire's points as it is drawn: the last frame's where it drew the wire, else the router's, else the view's own
        // route between its ends - a straight wire's, its two ends. Appended.
        static bool _diagram_wire_points(const _diagram_pass_t &pass, const diagram::wire_description_t &wire, list_t<_diagram_point_t> *out)
        {
            const _diagram_route_t *drawn = _diagram_drawn_route(*pass.state->drawn, wire.id);
            if (drawn)
            {
                for (uint32_t point = 0; point < drawn->count; point++)
                {
                    list_push(out, pass.state->drawn->points.data[drawn->first + point]);
                }
                return true;
            }
            if (_diagram_routed_route(pass, wire, out))
            {
                return true;
            }
            _diagram_point_t from = {};
            _diagram_point_t to = {};
            diagram::side_t from_side = diagram::side_t::automatic;
            diagram::side_t to_side = diagram::side_t::automatic;
            if (!_diagram_end_point(pass, wire.from.id, &from, &from_side) || !_diagram_end_point(pass, wire.to.id, &to, &to_side))
            {
                return false;
            }
            _diagram_route(pass, from, from_side, to, to_side, pass.zoom < pass.options.header_zoom ? diagram::shape_t::straight : wire.shape, out);
            return true;
        }

        // Whether a step runs along a drag held to `axis` - 1 across, 2 down - so a wire leaving that way only stretches.
        static bool _diagram_along_drag(const _diagram_point_t &step, uint32_t axis) { return axis == 1u ? step.y == 0.0 : step.x == 0.0; }

        // **Whether a joint at a dragged segment's end moves with it**: where every other wire at it
        // leaves it along the drag's axis - each then only stretches, a corner's other piece - or none does, a loose end.
        // Each is read as it is drawn, from that end: a straight wire its own line, a routed one its route's first segment.
        static bool _diagram_end_follows(const _diagram_pass_t &pass, uint64_t end, uint64_t wire, uint32_t axis)
        {
            list_t<diagram::wire_t> held = {};
            list_init(&held, allocator_temporary());
            diagram::wires_of(*pass.graph, diagram::endpoint_t{end}, &held);
            list_t<_diagram_point_t> points = {};
            list_init(&points, allocator_temporary());
            for (uint32_t index = 0; index < held.length; index++)
            {
                diagram::wire_description_t other = {};
                if (held.data[index].id == wire || !diagram::describe(*pass.graph, held.data[index], &other))
                {
                    continue;
                }
                points.length = 0;
                bool from_here = other.from.id == end;
                _diagram_point_t step = {};
                if (!_diagram_wire_points(pass, other, &points) || points.length < 2 ||
                    !_diagram_step_from(points.data, points.length, from_here ? 0 : points.length - 1, from_here ? 1 : -1, &step) || !_diagram_along_drag(step, axis))
                {
                    return false;
                }
            }
            return true;
        }

        // **A segment of a wire dragged across** (one rule for a run's piece and a routed wire's
        // segment, the middle segment its case of two corners): the segment nearest the press moves alone,
        // and each of its two ends moves or stands. An end moves as named where `_diagram_end_follows` says so, and a
        // point of a routed wire's drawn route where the route goes on from it along the drag; otherwise it stands, and
        // a new joint moves with the segment, a jog between the two growing with the drag - at a port a lead's length
        // out along its normal, the piece from the port standing. A point of a routed wire's route takes a
        // joint, a waypoint: the wire stays routed, each piece between its joints the router's, as a routed connector
        // takes a dragged segment. A slanted segment moves freely, every end of it but a port moving as named. One group
        // with the joints and wires made; let go where it began, it is taken back whole (`segment`).
        static void _diagram_segment_begin(_diagram_pass_t *pass, const item_t &holder, const _diagram_pointer_t &at, diagram_event_t *event)
        {
            _diagram_state_t *state = pass->state;
            diagram::wire_description_t wire = {};
            const _diagram_route_t *route = _diagram_drawn_route(*state->drawn, state->grabbed);
            if (!pass->moves || !pass->edits || !route || route->count < 2 || !diagram::describe(*pass->graph, diagram::wire_t{state->grabbed}, &wire) ||
                (wire.shape != diagram::shape_t::straight && wire.shape != diagram::shape_t::orthogonal))
            {
                return;
            }
            // the segment: a straight wire whole, between its ends; a routed one's nearest the press, of the route it was
            // drawn on
            const _diagram_point_t *drawn = state->drawn->points.data + route->first;
            uint32_t count = wire.shape == diagram::shape_t::straight ? 2u : route->count;
            uint32_t nearest = 0;
            float64_t per_unit = (float64_t)pass->points * (float64_t)pass->zoom;
            float64_t press_x = at.x - (float64_t)holder.drag_total.x / per_unit;
            float64_t press_y = at.y - (float64_t)holder.drag_total.y / per_unit;
            float64_t best = INFINITY;
            for (uint32_t index = 0; wire.shape == diagram::shape_t::orthogonal && index + 1 < count; index++)
            {
                _diagram_point_t a = drawn[index];
                _diagram_point_t b = drawn[index + 1];
                float64_t dx = b.x - a.x;
                float64_t dy = b.y - a.y;
                float64_t length = dx * dx + dy * dy;
                float64_t share = length > 0.0 ? clamp(((press_x - a.x) * dx + (press_y - a.y) * dy) / length, 0.0, 1.0) : 0.0;
                float64_t off = (press_x - a.x - dx * share) * (press_x - a.x - dx * share) + (press_y - a.y - dy * share) * (press_y - a.y - dy * share);
                if (off < best)
                {
                    best = off;
                    nearest = index;
                }
            }
            // its two ends: a point of the route between, or the wire's own end - a port where this frame placed it, a
            // joint at its record
            uint64_t ends[2] = {wire.from.id, wire.to.id};
            bool between[2] = {nearest > 0, nearest + 2 < count};
            _diagram_point_t points[2] = {drawn[nearest], drawn[nearest + 1]};
            diagram::side_t sides[2] = {};
            for (uint32_t side = 0; side < 2; side++)
            {
                if (!between[side] && !_diagram_end_point(*pass, ends[side], &points[side], &sides[side]))
                {
                    return;
                }
            }
            // a segment down moves across, one across moves down, a slanted one freely
            uint32_t axis = points[0].x == points[1].x ? 1u : (points[0].y == points[1].y ? 2u : 0u);
            // each end's joints made: none where it moves as it is, a joint; one where a joint moves in its place - a
            // waypoint, or one off a joint that stands; two where one stands and one moves - a port's lead, or a waypoint
            // the route goes on in line from: a fold, where the route turns back along its own line, which a route keeps
            // as it merges three points in a line only where they go on one way (`_diagram_push`, `_push_point`). Where
            // two, the one that stands at `leads`, the one that moves at `points`
            uint32_t made[2] = {};
            _diagram_point_t leads[2] = {points[0], points[1]};
            for (uint32_t side = 0; side < 2; side++)
            {
                if (between[side])
                {
                    _diagram_point_t step = {};
                    uint32_t from = side == 0 ? nearest : nearest + 1;
                    bool goes_on = _diagram_step_from(drawn, count, from, side == 0 ? -1 : 1, &step);
                    made[side] = axis == 0 || !goes_on || _diagram_along_drag(step, axis) ? 1u : 2u;
                }
                else if (diagram::element(*pass->graph, ends[side]) == diagram::element_t::port)
                {
                    // the lead stands a lead's length out along the port's normal, and the joint that moves stands on the
                    // segment's line at the lead's coordinate along it, as the value's jog places it:
                    // where the port faces along the drag, at the port's own place, the lead folding back to it
                    float64_t lead = (float64_t)DIAGRAM_ORTHOGONAL_LEAD;
                    leads[side].x += sides[side] == diagram::side_t::left ? -lead : (sides[side] == diagram::side_t::right ? lead : 0.0);
                    leads[side].y += sides[side] == diagram::side_t::top ? -lead : (sides[side] == diagram::side_t::bottom ? lead : 0.0);
                    points[side].x = axis == 1u ? points[side].x : leads[side].x;
                    points[side].y = axis == 2u ? points[side].y : leads[side].y;
                    made[side] = 2;
                }
                else
                {
                    made[side] = axis == 0 || _diagram_end_follows(*pass, ends[side], wire.id, axis) ? 0u : 1u;
                }
            }
            list_t<diagram::edit_t> events = {};
            list_init(&events, allocator_temporary());
            _diagram_group_reset(state);
            // the joints first, so the wires changed and made after them name joints that are there: where two, the one
            // that stands and then the one that moves
            uint64_t moving[2] = {ends[0], ends[1]};
            uint64_t stands[2] = {};
            for (uint32_t side = 0; side < 2; side++)
            {
                diagram::joint_description_t place = {};
                if (made[side] == 2)
                {
                    place.x = leads[side].x;
                    place.y = leads[side].y;
                    stands[side] = diagram::add_joint(pass->graph, place, &events).id;
                }
                if (made[side] >= 1)
                {
                    place.x = points[side].x;
                    place.y = points[side].y;
                    moving[side] = diagram::add_joint(pass->graph, place, &events).id;
                }
            }
            if (made[0] || made[1])
            {
                // **made of edits that touch each record once**: the wire's id kept on its from part, as split keeps it,
                // its `to` end moved onto the first joint made, then the new parts from it on to its to end. A split per
                // joint would add a part and then change it, and a group holds one event a record (_diagram_group_add):
                // that one event, at the add's place, would name a joint before the group had added it.
                uint64_t chain[6] = {};
                uint32_t length = 0;
                chain[length++] = ends[0];
                if (stands[0])
                {
                    chain[length++] = stands[0];
                }
                if (made[0])
                {
                    chain[length++] = moving[0];
                }
                if (made[1])
                {
                    chain[length++] = moving[1];
                }
                if (stands[1])
                {
                    chain[length++] = stands[1];
                }
                chain[length++] = ends[1];
                bool joined = diagram::reconnect(pass->graph, diagram::wire_t{wire.id}, diagram::wire_end_t::to, diagram::endpoint_t{chain[1]}, &events);
                for (uint32_t link = 1; joined && link + 1 < length; link++)
                {
                    joined = diagram::connect(pass->graph, diagram::endpoint_t{chain[link]}, diagram::endpoint_t{chain[link + 1]}, wire.shape, &events).id != 0;
                }
                PYCO_ASSERT(joined); // a joint takes any wire, and the far end is the one the wire just left
                _diagram_group_add(state, events.data, events.length);
                event->changed = true;
            }
            list_clear(&state->moving);
            list_push(&state->moving, moving[0]);
            list_push(&state->moving, moving[1]);
            state->grabbed = moving[0];
            state->place_x = points[0].x;
            state->place_y = points[0].y;
            state->move_axis = points[0].x == points[1].x ? 1u : (points[0].y == points[1].y ? 2u : 0u);
            state->segment = true;
            state->gesture = _diagram_gesture_t::move;
            _diagram_anchor_at_press(pass, holder, at);
            _diagram_guides_carry(pass);
        }

        // One frame of a move: the grabbed node's corner where the pointer's travel puts it, snapped
        // where the view snaps, and everything moved by that one delta.
        static void _diagram_move_step(builder_t builder, _diagram_pass_t *pass, const _diagram_pass_t *before, const _diagram_pointer_t &at, diagram_event_t *event)
        {
            _diagram_state_t *state = pass->state;
            float64_t raw_x = state->move_axis == 2 ? 0.0 : at.x - state->anchor_x;
            float64_t raw_y = state->move_axis == 1 ? 0.0 : at.y - state->anchor_y;
            // **an axis lands on a coordinate** - the grid's, or a guide's, which wins over it - and the
            // record is put on it; a free axis follows the hand by its travel. Command held sets the grid and the guides aside.
            bool free = (at.modifiers & DIAGRAM_COMMAND) != 0;
            _diagram_move_target_t target = {};
            target.now_x = state->place_x;
            target.now_y = state->place_y;
            _diagram_grabbed_at(*pass, &target.now_x, &target.now_y);
            target.landed_x = !free && pass->options.snap && state->move_axis != 2;
            target.landed_y = !free && pass->options.snap && state->move_axis != 1;
            target.x = _diagram_snap(*pass, state->place_x + raw_x);
            target.y = _diagram_snap(*pass, state->place_y + raw_y);
            if (!free && pass->options.guides)
            {
                _diagram_move_guides(pass, before, raw_x, raw_y, &target);
            }
            float64_t want_x = target.landed_x ? target.x - state->place_x : raw_x;
            float64_t want_y = target.landed_y ? target.y - state->place_y : raw_y;
            // **the grabbed record put down where it lands, exactly** - what shares its line landing with
            // it - and on a free axis moved by what the hand's travel lacks
            float64_t to_x = target.landed_x ? target.x : target.now_x + (want_x - state->moved_x);
            float64_t to_y = target.landed_y ? target.y : target.now_y + (want_y - state->moved_y);
            if (to_x != target.now_x || to_y != target.now_y)
            {
                list_t<diagram::edit_t> events = {};
                list_init(&events, allocator_temporary());
                bool put_down = diagram::move_to(pass->graph, state->moving.data, state->moving.length, state->grabbed, to_x, to_y, pass->options.flow, &events);
                PYCO_ASSERT(put_down); // the grabbed record is among what moves: the node pressed, a member of a frame moved, the joint, the segment's
                _diagram_group_add(state, events.data, events.length);
                state->moved_x = want_x;
                state->moved_y = want_y;
                event->changed = true;
            }
            _diagram_light(builder, pass);
        }

        // The move let go: where every node it moved stands now decides its frame, and the group is told.
        static void _diagram_move_end(builder_t builder, _diagram_pass_t *pass, diagram_event_t *event)
        {
            _diagram_state_t *state = pass->state;
            list_t<uint64_t> roots = {};
            list_init(&roots, allocator_temporary());
            // refused, and said: the move stands where the person put it - its group is the gesture's -
            // and no frame changes nor separation is made of a list short of what it moved: the separation asked stays
            // asked, for the next
            bool rooted = _diagram_moved_roots(state, *pass->graph, state->moving.data, state->moving.length, &roots);
            list_t<diagram::edit_t> events = {};
            list_init(&events, allocator_temporary());
            // membership first, by geometry - the gesture's one decision, which the preview played too -
            // then the separation: the moved roots held where the person put them, as one with
            // every separation asked while the move was held, in its group
            _diagram_records_t records = {};
            list_t<_diagram_member_t> decided = {};
            list_init(&decided, allocator_temporary());
            if (rooted && _diagram_records_copy(*pass->graph, allocator_temporary(), &records) && _diagram_membership_of_gesture(*pass, &records, &decided)) // refused, and said: no node's frame changes
            {
                _diagram_membership_apply(pass, decided, &events);
            }
            if (rooted)
            {
                _diagram_separation_join(builder, pass, roots.data, roots.length, &events);
            }
            _diagram_group_add(state, events.data, events.length);
            event->changed = event->changed || state->group.length > 0;
            // **then the run tidied**: told after the group, in the frame's one event and so the gesture's
            // undo step - never folded into the group, whose one event a record would take a bend out before the wires
            // that name it are changed
            list_t<diagram::edit_t> tidied = {};
            list_init(&tidied, allocator_temporary());
            _diagram_tidy(pass, state->group.data, state->group.length, &tidied);
            _diagram_commit(builder, pass, event);
            _diagram_tell(builder, tidied.data, tidied.length, event);
        }

        // A frame's edge or corner, dragged: its rectangle from the press's, the edges that move snapped
        // where the view snaps and the frame never under DIAGRAM_MINIMUM_FRAME. Its members stay where
        // they stand (`resize` takes the rectangle).
        // A moving edge where it lands: on a guide's line where one snaps - each edge alone, a line on its axis against the
        // boxes - else on the grid where the view snaps; under Command where the hand puts it.
        static float64_t _diagram_edge(_diagram_pass_t *pass, const _diagram_pass_t *before, const _diagram_pointer_t &at, diagram::axis_t axis, float64_t raw, float64_t from,
                                       float64_t to)
        {
            float64_t guided = raw;
            if (at.modifiers & DIAGRAM_COMMAND)
            {
                return raw;
            }
            return _diagram_resize_guide(pass, before, axis, raw, from, to, &guided) ? guided : _diagram_snap(*pass, raw);
        }

        static void _diagram_resize_step(_diagram_pass_t *pass, const _diagram_pass_t *before, const _diagram_pointer_t &at, diagram_event_t *event)
        {
            _diagram_state_t *state = pass->state;
            float64_t left = state->place_x;
            float64_t top = state->place_y;
            float64_t right = state->place_x + (float64_t)state->place_width;
            float64_t bottom = state->place_y + (float64_t)state->place_height;
            float64_t dx = at.x - state->anchor_x;
            float64_t dy = at.y - state->anchor_y;
            const float64_t across_from = top;
            const float64_t across_to = bottom;
            const float64_t down_from = left;
            const float64_t down_to = right;
            if (state->edges & DIAGRAM_EDGE_LEFT)
            {
                left = minimum(_diagram_edge(pass, before, at, diagram::axis_t::across, left + dx, across_from, across_to), right - DIAGRAM_MINIMUM_FRAME);
            }
            if (state->edges & DIAGRAM_EDGE_RIGHT)
            {
                right = maximum(_diagram_edge(pass, before, at, diagram::axis_t::across, right + dx, across_from, across_to), left + DIAGRAM_MINIMUM_FRAME);
            }
            if (state->edges & DIAGRAM_EDGE_TOP)
            {
                top = minimum(_diagram_edge(pass, before, at, diagram::axis_t::down, top + dy, down_from, down_to), bottom - DIAGRAM_MINIMUM_FRAME);
            }
            if (state->edges & DIAGRAM_EDGE_BOTTOM)
            {
                bottom = maximum(_diagram_edge(pass, before, at, diagram::axis_t::down, bottom + dy, down_from, down_to), top + DIAGRAM_MINIMUM_FRAME);
            }
            list_t<diagram::edit_t> events = {};
            list_init(&events, allocator_temporary());
            if (diagram::resize(pass->graph, diagram::node_t{state->grabbed}, left, top, (float32_t)(right - left), (float32_t)(bottom - top), &events) && events.length)
            {
                _diagram_group_add(state, events.data, events.length);
                event->changed = true;
            }
        }

        // A resize let go: one rule for every gesture - the frame itself goes into the
        // innermost frame that holds it, leaving one it no longer fits in; then the nodes wholly inside
        // it and in no frame inside it are its members, and a member no longer wholly inside leaves.
        // The frame first, each by the frames as they then stand: where it went is what a node inside
        // it asks of its depth.
        static void _diagram_resize_end(builder_t builder, _diagram_pass_t *pass, diagram_event_t *event)
        {
            _diagram_state_t *state = pass->state;
            diagram::node_description_t frame = {};
            if (state->group.length && diagram::describe(*pass->graph, diagram::node_t{state->grabbed}, &frame))
            {
                // the gesture's one decision - the frame, then what it touches - which the preview played too
                list_t<diagram::edit_t> events = {};
                list_init(&events, allocator_temporary());
                _diagram_records_t records = {};
                list_t<_diagram_member_t> decided = {};
                list_init(&decided, allocator_temporary());
                if (_diagram_records_copy(*pass->graph, allocator_temporary(), &records) && _diagram_membership_of_gesture(*pass, &records, &decided)) // refused, and said: no node's frame changes
                {
                    _diagram_membership_apply(pass, decided, &events);
                }
                // then the separation: the frame held, its new members separated inside it
                _diagram_separation_join(builder, pass, &frame.id, 1, &events);
                _diagram_group_add(state, events.data, events.length);
            }
            else if (pass->state->separating->wanted)
            {
                // a resize that changed nothing made no overlap: what was asked while it was held, alone
                list_t<diagram::edit_t> events = {};
                list_init(&events, allocator_temporary());
                _diagram_separation_join(builder, pass, nullptr, 0, &events);
                _diagram_group_add(state, events.data, events.length);
            }
            _diagram_commit(builder, pass, event);
        }

        // **What the pointer is over and what was pressed**: what the diagram has at the
        // pointer by the one function diagram_hit_at answers with (`_diagram_hit`), wherever the item
        // under it is the view's own - the canvas, a port, a joint, a node or something in it, a
        // frame's header or edge - and nothing where it is the app's: a marker. A press likewise,
        // where one of those was pressed, by its button - in a read-only view and under the app's
        // tool too. The press acts by its item, and the two agree but within half a device pixel of
        // a mark's edge, where the solve's snapped rectangle and the exact mark part.
        static void _diagram_hover_and_press(builder_t builder, _diagram_pass_t *pass, const _diagram_pass_t *before, const item_t &canvas, const _diagram_pointer_t &at, diagram_event_t *event)
        {
            bool over = canvas.hot;
            uint32_t button = canvas.pressed ? canvas.button : 0;
            _diagram_point_t point = _diagram_exact_pointer(*pass, at);
            if (before)
            {
                for (uint32_t index = 0; index < before->ports.length; index++)
                {
                    const _diagram_port_t &port = *before->ports.data[index];
                    item_t item = port.item ? interaction(builder, port.item) : item_t{};
                    over = over || item.hot;
                    button = item.pressed ? item.button : button;
                }
                for (uint32_t index = 0; index < before->joints.length; index++)
                {
                    item_t item = interaction(builder, before->joints.data[index].item);
                    over = over || item.hot;
                    button = item.pressed ? item.button : button;
                }
                for (uint32_t index = 0; index < before->labels.length; index++)
                {
                    item_t item = interaction(builder, before->labels.data[index]->item);
                    over = over || item.hot;
                    button = item.pressed ? item.button : button;
                }
                for (uint32_t index = 0; index < before->declared_count; index++)
                {
                    const _diagram_declared_t &declared = before->declared[index];
                    item_t item = interaction(builder, declared.item);
                    over = over || item.hovered; // the node the hot item stands in: one chain of items is hovered
                    button = item.pressed ? item.button : button;
                    for (uint32_t edge = 0; declared.frame && before->edits && edge < DIAGRAM_EDGE_COUNT; edge++)
                    {
                        item_t resizing = interaction(builder, child_id(declared.box, "edge", edge + 1));
                        over = over || resizing.hot;
                        button = resizing.pressed ? resizing.button : button;
                    }
                }
            }
            diagram_hit_t hit = {};
            if (over || button)
            {
                _diagram_hit(builder, before, *pass->state->drawn, point.x, point.y, (float64_t)DIAGRAM_WIRE_GRAB / (float64_t)pass->zoom, &hit);
                if (hit.element == diagram::element_t::none)
                {
                    hit.x = point.x; // the ground's: the pointer's point
                    hit.y = point.y;
                }
            }
            event->hovered = over ? hit : diagram_hit_t{};
            if (button)
            {
                event->pressed = hit;
                event->pressed_button = button;
            }
            pass->hovered_wire = event->hovered.element == diagram::element_t::wire ? event->hovered.id : 0;
            pass->hovered_joint = event->hovered.element == diagram::element_t::joint ? event->hovered.id : 0;
            if (pass->hovered_wire && !canvas.held)
            {
                // a wire is a zone of the canvas's own item and no element: a press there acts on it
                set_cursor(context(builder), application::cursor_t::pointer);
            }
        }

        void _diagram_gestures(builder_t builder, _diagram_pass_t *pass, const _diagram_pass_t *before, const item_t &canvas, const _diagram_pointer_t &at, diagram_event_t *event)
        {
            _diagram_state_t *state = pass->state;
            diagram_view_t *view = pass->view;
            bool selects = (pass->options.interactions & DIAGRAM_SELECT) != 0;

            // ---- a rename the frame before ended, told now (the tile view's: its field is the node's) --
            if (state->rename_told)
            {
                size_t length = strlen(state->rename_text);
                char *name = allocate_array<char>(frame_allocator(builder), length + 1);
                memcpy(name, state->rename_text, length);
                event->renamed = true;
                event->name = name;
                event->node = {state->rename_node};
                state->rename_told = false;
                state->rename_node = 0;
                state->rename_text[0] = 0;
            }
            if (view->_rename)
            {
                if (pass->edits && diagram::element(*pass->graph, view->_rename) == diagram::element_t::node)
                {
                    state->renaming = view->_rename;
                    state->rename_begins = true;
                }
                view->_rename = 0;
            }

            _diagram_hover_and_press(builder, pass, before, canvas, at, event);
            _diagram_point_t told = _diagram_exact_pointer(*pass, at); // what a menu, an activation and a double click are told at, and the wire a press is on
            // **under the app's tool the left's press on anything of the view's own is the app's**: told
            // as `pressed` above and acted on by nothing below - and under the pen, the pen's
            bool tool = pass->options.tool != diagram_tool_t::select;

            // ---- what the frame before declared, answered by this frame's resolve -------------------
            for (uint32_t index = 0; before && index < before->declared_count; index++)
            {
                const _diagram_declared_t &declared = before->declared[index];
                if (diagram::element(*pass->graph, declared.node) != diagram::element_t::node)
                {
                    continue; // gone since: the app took it out
                }
                item_t item = interaction(builder, declared.item);
                if (declared.chevron)
                {
                    item_t chevron = interaction(builder, declared.chevron);
                    diagram::node_description_t record = {};
                    if (chevron.clicked && pass->edits && !tool && diagram::describe(*pass->graph, diagram::node_t{declared.node}, &record))
                    {
                        list_t<diagram::edit_t> events = {};
                        list_init(&events, allocator_temporary());
                        if (diagram::set_collapsed(pass->graph, diagram::node_t{declared.node}, !record.collapsed, &events))
                        {
                            _diagram_tell(builder, events.data, events.length, event);
                            // **an expand against the size it will have**: its open
                            // footprint, where it holds one, in the chevron's frame - one never seen open is
                            // marked and separated where that footprint is first written
                            if (record.collapsed && pass->options.overlaps.nodes && (record.open_width != 0.0f || record.open_height != 0.0f))
                            {
                                _diagram_separation_ask(pass, &declared.node, 1);
                            }
                        }
                    }
                }
                if (item.pressed && !(tool && item.button == POINTER_BUTTON_LEFT))
                {
                    _diagram_node_press(pass, declared, item, at, event);
                }
                if (item.right_clicked)
                {
                    event->context_menu = true;
                    event->node = {declared.node};
                    event->x = told.x;
                    event->y = told.y;
                }
                if (item.double_clicked)
                {
                    if (declared.frame)
                    {
                        if (pass->edits && !tool)
                        {
                            state->renaming = declared.node;
                            state->rename_begins = true;
                        }
                    }
                    else
                    {
                        // a node's header, not its body: what is in the body is the app's - and a symbol,
                        // which has no header, is its header whole
                        element_result_t header = element_result(builder, declared.header);
                        if (declared.symbol || (header.present && item.pointer.y < header.rectangle.height))
                        {
                            event->activated = true;
                            event->node = {declared.node};
                            event->x = told.x;
                            event->y = told.y;
                        }
                    }
                }
                // **its labels are the node's**: a press on "R1" selects and moves R1, a menu on
                // it is R1's, and a double click activates it, as its header's would
                for (uint32_t label_at = declared.labels_first; label_at < declared.labels_end && label_at < before->labels.length; label_at++)
                {
                    item_t label = interaction(builder, before->labels.data[label_at]->item);
                    if (label.pressed && !(tool && label.button == POINTER_BUTTON_LEFT))
                    {
                        _diagram_node_press(pass, declared, label, at, event);
                    }
                    if (label.right_clicked || label.double_clicked)
                    {
                        event->context_menu = event->context_menu || label.right_clicked;
                        event->activated = event->activated || label.double_clicked;
                        event->node = {declared.node};
                        event->x = told.x;
                        event->y = told.y;
                    }
                }
                if (declared.frame && pass->edits && !tool && state->gesture == _diagram_gesture_t::none)
                {
                    for (uint32_t edge = 0; edge < DIAGRAM_EDGE_COUNT; edge++)
                    {
                        item_t grip = interaction(builder, child_id(declared.box, "edge", edge + 1));
                        diagram::node_description_t record = {};
                        if (grip.pressed && grip.button == POINTER_BUTTON_LEFT && diagram::describe(*pass->graph, diagram::node_t{declared.node}, &record))
                        {
                            _diagram_group_reset(state);
                            _diagram_begin(state, _diagram_gesture_t::resize, grip.id, declared.node, at);
                            _diagram_separation_drop_eases(pass, &declared.node, 1); // the frame held stands where the person puts it
                            state->edges = DIAGRAM_EDGES[edge];
                            state->place_x = record.x;
                            state->place_y = record.y;
                            state->place_width = record.width;
                            state->place_height = record.height;
                            break;
                        }
                    }
                }
            }

            // ---- the joints: pressed, selected and moved as a node is ------------------------
            for (uint32_t index = 0; before && index < before->joints.length; index++)
            {
                const _diagram_joint_declared_t &joint = before->joints.data[index];
                if (diagram::element(*pass->graph, joint.joint) != diagram::element_t::joint)
                {
                    continue;
                }
                item_t item = interaction(builder, joint.item);
                if (item.pressed && !(tool && item.button == POINTER_BUTTON_LEFT))
                {
                    _diagram_declared_t as = {};
                    as.node = joint.joint;
                    as.item = joint.item;
                    _diagram_node_press(pass, as, item, at, event);
                }
            }

            // ---- the ground: a click, a marquee, a menu, a double click - and a wire on it ------------
            diagram_hit_t wire = {};
            bool on_wire = (canvas.pressed || canvas.double_clicked || canvas.right_clicked) &&
                           _diagram_hit(builder, before, *state->drawn, told.x, told.y, (float64_t)DIAGRAM_WIRE_GRAB / (float64_t)pass->zoom, &wire) &&
                           wire.element == diagram::element_t::wire; // what `pressed` said, by the one function
            if (canvas.pressed && canvas.button == POINTER_BUTTON_LEFT && state->gesture == _diagram_gesture_t::none && selects && !tool)
            {
                if (on_wire)
                {
                    // a wire, pressed as a node is: the selection decided at the press, the canvas
                    // holding the gesture with the wire grabbed
                    _diagram_declared_t as = {};
                    as.node = wire.id;
                    as.item = pass->canvas_id;
                    _diagram_node_press(pass, as, canvas, at, event);
                }
                else
                {
                    _diagram_begin(state, _diagram_gesture_t::press, pass->canvas_id, 0, at);
                    state->additive = (at.modifiers & application::MODIFIER_SHIFT) != 0;
                    state->toggles = (at.modifiers & (application::MODIFIER_CONTROL | application::MODIFIER_SUPER)) != 0;
                    state->ground = !state->additive && !state->toggles;
                    if (!_diagram_take_before(state, *pass->graph))
                    {
                        _diagram_end(state); // refused, and said: the press arms nothing
                    }
                }
            }
            // **a menu is about what it was opened on, a wire too**: a right press on a wire
            // selects it first where it is not, as a node's does, and the menu names it
            if (canvas.pressed && canvas.button == POINTER_BUTTON_RIGHT && on_wire && selects && !diagram::selected(*pass->graph, wire.id))
            {
                _diagram_select_alone(pass, wire.id, event);
            }
            if (canvas.right_clicked)
            {
                event->context_menu = true;
                event->node = {};
                event->wire = on_wire ? diagram::wire_t{wire.id} : diagram::wire_t{};
                event->x = told.x;
                event->y = told.y;
            }
            if (canvas.double_clicked && canvas.button == POINTER_BUTTON_LEFT)
            {
                if (on_wire && pass->edits && !tool)
                {
                    // a joint where the wire was double-clicked: one group, the joint selected
                    list_t<diagram::edit_t> events = {};
                    list_init(&events, allocator_temporary());
                    diagram::joint_t made = diagram::split(pass->graph, diagram::wire_t{wire.id}, wire.x, wire.y, &events);
                    if (made.id)
                    {
                        _diagram_tell(builder, events.data, events.length, event);
                        _diagram_select(pass, &made.id, 1, made.id, event);
                    }
                    _diagram_end(state);
                }
                else if (pass->options.tool != diagram_tool_t::wire) // under the pen a double click is the pen's: a drawing ended
                {
                    event->double_clicked = true;
                    event->node = {};
                    event->x = told.x;
                    event->y = told.y;
                }
            }

            // ---- the gesture in flight ---------------------------------------------------------------
            if (state->gesture == _diagram_gesture_t::none || state->gesture == _diagram_gesture_t::pan)
            {
                return;
            }
            item_t holder = interaction(builder, state->holder);
            // **A gesture lives while its item is held, by its own button** - one neither held nor
            // released ended some other way (the focus lost, the queue full), and what it did stands
            // as its last frame in flight left it.
            bool over = !holder.held || holder.button != POINTER_BUTTON_LEFT;
            bool ground = state->holder == pass->canvas_id;
            if (state->gesture == _diagram_gesture_t::resize && holder.drag_started && !over)
            {
                _diagram_anchor_at_press(pass, holder, at); // a press, the threshold and a move in one frame's events: where the press was
            }
            if (state->gesture == _diagram_gesture_t::press && holder.drag_started && !over)
            {
                if (ground && !state->grabbed)
                {
                    state->gesture = _diagram_gesture_t::marquee; // anchored at the press, as a point of the diagram
                    _diagram_anchor_at_press(pass, holder, at);
                }
                else if (ground)
                {
                    _diagram_segment_begin(pass, holder, at, event); // a wire: the segment nearest the press, dragged across
                }
                else if (pass->moves)
                {
                    _diagram_move_begin(pass, holder, at);
                }
            }
            if (!over && !state->over)
            {
                if (state->gesture == _diagram_gesture_t::marquee)
                {
                    // its other corner is the pointer through this frame's view, so it grows as the view scrolls under it
                    _diagram_box_t box = {minimum(state->anchor_x, at.x), minimum(state->anchor_y, at.y), maximum(state->anchor_x, at.x), maximum(state->anchor_y, at.y)};
                    _diagram_marquee(pass, box, event);
                    pass->marquee = true;
                    pass->marquee_box = box;
                }
                else if (state->gesture == _diagram_gesture_t::move)
                {
                    _diagram_move_step(builder, pass, before, at, event);
                }
                else if (state->gesture == _diagram_gesture_t::resize && (holder.dragging || holder.drag_started))
                {
                    _diagram_resize_step(pass, before, at, event);
                }
            }
            if (!over)
            {
                return;
            }
            // ---- let go -----------------------------------------------------------------------------
            if (state->gesture == _diagram_gesture_t::move && !state->over)
            {
                // **a segment's drag let go where it began is no edit**: what its begin made taken back
                // whole, as Escape takes back a drag - no tidy, no step of the history, and a split point the person made
                // stays
                float64_t now_x = state->place_x;
                float64_t now_y = state->place_y;
                _diagram_grabbed_at(*pass, &now_x, &now_y);
                if (state->segment && now_x == state->place_x && now_y == state->place_y)
                {
                    _diagram_cancel(builder, pass, event);
                }
                else
                {
                    _diagram_move_end(builder, pass, event);
                }
            }
            else if (state->gesture == _diagram_gesture_t::resize && !state->over)
            {
                _diagram_resize_end(builder, pass, event);
            }
            else if (state->gesture == _diagram_gesture_t::press && holder.clicked)
            {
                if (ground && state->ground)
                {
                    _diagram_select(pass, nullptr, 0, 0, event); // a click on nothing
                }
                else if ((!ground || state->grabbed) && state->narrow == state->grabbed && state->narrow)
                {
                    _diagram_select_alone(pass, state->narrow, event); // a press on one of several, let go with no drag
                }
            }
            _diagram_group_reset(state);
            _diagram_end(state);
        }
    } // namespace ui
} // namespace pyco
