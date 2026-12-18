// separating.cpp - the view's separation. With `overlaps.nodes` the view separates
// its graph through the graph's door - diagram::separate, its grid the margin and its frames' header
// `header` - so an app with no view separates the same input to the same bits.
//
// **When**: where an overlap is made - a move let go, an arrow, a frame's resize let go, a
// paste and a duplicate, an expand at its chevron, a field grown as the keyboard leaves its node - each
// holding what the person placed; and the app's door. **Never while a gesture of the view is held**
// (10): what is asked meanwhile is made as one with the gesture's own at its end, in its group, holding
// the union of what the person placed - or, where the gesture has no group, as its own step in that
// end's frame - so one separation answers, never two in a row whose answer would be their order. Escape
// on a move puts back the move and its own separation alone; what was asked during it is still made.
//
// **Where**: at declaration, before anything is placed or routed, so the router routes against the
// records where the nodes will stand (6); an expand's first write in `placed`, after the write-backs and
// before the routing, told by the next begin_diagram (8).
//
// **What a person sees** (5, 6, 11): what it moved eases from where it was drawn to its record in
// diagram units - never `box_t::motion`, which reads every step of the content's origin and every zoom
// as a move - its ports standing where it is drawn and its wires drawn from their drawn ends until it
// arrives; and while a move or a resize is held, the plan the release would apply is drawn at its
// would-be places - past DIAGRAM_SEPARATION_WORKER_NODES on the view's worker, the two arrays the plan
// over records reads copied on the main thread, the newest landing for the gesture under way drawn and
// none from before it.

#include "internal.h"

namespace pyco
{
    namespace ui
    {
        diagram::separation_options_t _diagram_separation_options(builder_t builder, const _diagram_pass_t &pass)
        {
            diagram::separation_options_t options = {};
            options.margin = pass.options.grid;
            // a frame's header as _diagram_frame declares it in the content, whose points are units: what
            // a frame keeps clear at its top, whatever the zoom
            options.header = _metrics(builder).control_height;
            options.flow = pass.options.flow; // the side an automatic port stands on, where the runs its places move are kept square
            return options;
        }

        bool _diagram_gesture_held(const _diagram_pass_t &pass)
        {
            return pass.state->gesture != _diagram_gesture_t::none || pass.connecting || pass.overview_held;
        }

        // ---- the ease --------------------------------------------------------------------------------------

        static float64_t _diagram_ease_amount(const _diagram_pass_t &pass, const _diagram_ease_t &ease)
        {
            float32_t seconds = DIAGRAM_VIEW_SECONDS * pass.motion;
            float32_t amount = seconds > 0.0f ? clamp(ease.elapsed / seconds, 0.0f, 1.0f) : 1.0f;
            return (float64_t)easing_evaluate(easing_t{}, amount);
        }

        bool _diagram_eased(const _diagram_pass_t &pass, uint64_t id, float64_t *x, float64_t *y, float32_t *width, float32_t *height)
        {
            const _diagram_separating_t *separating = pass.state ? pass.state->separating : nullptr;
            const _diagram_ease_t *ease = separating && separating->eases.length ? map_get(&separating->eases, id) : nullptr;
            if (!ease || ease->to_x != *x || ease->to_y != *y || ease->to_width != *width || ease->to_height != *height)
            {
                return false; // at its record: never moved, arrived, or moved since by something else
            }
            float64_t eased = _diagram_ease_amount(pass, *ease);
            *x = ease->from_x + (ease->to_x - ease->from_x) * eased;
            *y = ease->from_y + (ease->to_y - ease->from_y) * eased;
            *width = (float32_t)((float64_t)ease->from_width + ((float64_t)ease->to_width - (float64_t)ease->from_width) * eased);
            *height = (float32_t)((float64_t)ease->from_height + ((float64_t)ease->to_height - (float64_t)ease->from_height) * eased);
            return true;
        }

        // A node's or a joint's record, as a rectangle: a joint's of no size.
        static bool _diagram_record_rect(const diagram::graph_t &graph, uint64_t id, float64_t *x, float64_t *y, float32_t *width, float32_t *height)
        {
            diagram::node_description_t node = {};
            if (diagram::describe(graph, diagram::node_t{id}, &node))
            {
                *x = node.x;
                *y = node.y;
                *width = node.width;
                *height = node.height;
                return true;
            }
            diagram::joint_description_t joint = {};
            if (diagram::describe(graph, diagram::joint_t{id}, &joint))
            {
                *x = joint.x;
                *y = joint.y;
                *width = 0.0f;
                *height = 0.0f;
                return true;
            }
            return false;
        }

        bool _diagram_drawn_rect(const _diagram_pass_t &pass, uint64_t id, float64_t *x, float64_t *y, float32_t *width, float32_t *height)
        {
            if (!_diagram_record_rect(*pass.graph, id, x, y, width, height))
            {
                return false;
            }
            _diagram_eased(pass, id, x, y, width, height);
            return true;
        }

        bool _diagram_easing(const _diagram_pass_t &pass, uint64_t id)
        {
            float64_t x = 0.0;
            float64_t y = 0.0;
            float32_t width = 0.0f;
            float32_t height = 0.0f;
            return _diagram_record_rect(*pass.graph, id, &x, &y, &width, &height) && _diagram_eased(pass, id, &x, &y, &width, &height);
        }

        // **A clock that begins in a frame begins at nothing**: each ease takes the frame's delta from the
        // next begin on - stepped here, before anything this frame asks begins another - and one whose
        // record moved by anything else, or went, ends there.
        static void _diagram_eases_step(builder_t builder, _diagram_pass_t *pass)
        {
            _diagram_separating_t *separating = pass->state->separating;
            if (!separating->eases.length)
            {
                return;
            }
            float32_t seconds = DIAGRAM_VIEW_SECONDS * pass->motion;
            float32_t step = delta(builder);
            for (uint32_t slot = 0; map_next(&separating->eases, &slot); slot++)
            {
                uint64_t id = separating->eases.keys[slot];
                _diagram_ease_t &ease = separating->eases.values[slot];
                float64_t x = 0.0;
                float64_t y = 0.0;
                float32_t width = 0.0f;
                float32_t height = 0.0f;
                bool there = _diagram_record_rect(*pass->graph, id, &x, &y, &width, &height) && x == ease.to_x && y == ease.to_y && width == ease.to_width && height == ease.to_height;
                ease.elapsed += step;
                if (!there || !(seconds > 0.0f) || ease.elapsed >= seconds)
                {
                    map_remove(&separating->eases, id);
                }
            }
            if (separating->eases.length)
            {
                request_frame(builder, 0.0f, pass->source); // still on its way
            }
        }

        void _diagram_separation_drop_eases(_diagram_pass_t *pass, const uint64_t *ids, uint32_t count)
        {
            _diagram_separating_t *separating = pass->state->separating;
            for (uint32_t index = 0; separating->eases.length && index < count; index++)
            {
                map_remove(&separating->eases, ids[index]);
            }
        }

        // ---- made ------------------------------------------------------------------------------------------

        static bool _diagram_listed(const list_t<uint64_t> &list, uint64_t id)
        {
            for (uint32_t index = 0; index < list.length; index++)
            {
                if (list.data[index] == id)
                {
                    return true;
                }
            }
            return false;
        }

        // The ids not yet listed added - **whole or none**: the room for all of them first; refused, false
        // with `into` as it was.
        static bool _diagram_list_union(list_t<uint64_t> *into, const uint64_t *ids, uint32_t count)
        {
            if (!list_reserve_more(into, count))
            {
                return false;
            }
            for (uint32_t index = 0; index < count; index++)
            {
                if (ids[index] && !_diagram_listed(*into, ids[index]))
                {
                    list_push_reserved(into) = ids[index];
                }
            }
            return true;
        }

        // A separation made and not to be told, put back whole. `undo` is all or nothing; its own room refused, the edits
        // stand untold - the one way left, and said where it happens.
        static void _diagram_separation_undo(_diagram_pass_t *pass, const diagram::edit_t *edits, uint32_t count)
        {
            if (count && !diagram::undo(pass->graph, edits, count))
            {
                set_error("ui: diagram_view: a separation's edits could be neither told nor put back: they stand, untold");
            }
        }

        // **A separation's room refused** - its plan's, its events', an ease's, an ask's: the frame marked
        // refused, the next one asked for, and it said once until a separation lands - the view's one refusal line.
        static void _diagram_separation_refused(builder_t builder, _diagram_separating_t *separating, const char *what)
        {
            mark_refused(builder);
            request_frame(builder);
            if (!separating->refusal_said)
            {
                set_error("ui: diagram_view: the room to %s was refused: the nodes stand where they are and it is asked again", what);
                separating->refusal_said = true;
            }
        }

        bool _diagram_separation_now(builder_t builder, _diagram_pass_t *pass, const uint64_t *held, uint32_t count, list_t<diagram::edit_t> *events)
        {
            allocator_t *scratch = allocator_temporary();
            list_t<diagram::node_t> holding = {};
            list_init(&holding, scratch);
            list_t<uint64_t> holding_ids = {};
            list_init(&holding_ids, scratch);
            if (!list_reserve(&holding, count) || !list_reserve(&holding_ids, count))
            {
                _diagram_separation_refused(builder, pass->state->separating, "separate the nodes asked");
                return false;
            }
            for (uint32_t index = 0; index < count; index++)
            {
                if (diagram::element(*pass->graph, held[index]) == diagram::element_t::node)
                {
                    list_push_reserved(&holding) = diagram::node_t{held[index]};
                    list_push_reserved(&holding_ids) = held[index];
                }
            }
            // what it moves eases from where it is drawn now, which an ease in flight answers
            list_t<diagram::edit_t> made = {};
            list_init(&made, scratch);
            if (!diagram::separate(pass->graph, holding.data, holding.length, _diagram_separation_options(builder, *pass), &made))
            {
                _diagram_separation_refused(builder, pass->state->separating, "separate the nodes asked"); // no edit made
                return false;
            }
            // **nothing made that is not told**: the events' room for what the separation made - its count
            // known only once made, a run kept square making wires' and joints' events too - and refused, the group
            // undone whole, the graph as it was
            if (!list_reserve_more(events, made.length))
            {
                _diagram_separation_undo(pass, made.data, made.length);
                _diagram_separation_refused(builder, pass->state->separating, "tell what a separation made");
                return false;
            }
            _diagram_ease_events(builder, pass, made.data, made.length, holding_ids.data, holding_ids.length);
            for (uint32_t index = 0; index < made.length; index++)
            {
                list_push_reserved(events) = made.data[index];
            }
            pass->state->separating->refusal_said = false; // landed: a refusal after it is said again
            return true;
        }

        void _diagram_ease_events(builder_t builder, _diagram_pass_t *pass, const diagram::edit_t *edits, uint32_t count, const uint64_t *held, uint32_t held_count)
        {
            _diagram_separating_t *separating = pass->state->separating;
            bool eases = DIAGRAM_VIEW_SECONDS * pass->motion > 0.0f;
            for (uint32_t index = 0; index < count; index++)
            {
                const diagram::element_description_t &before = edits[index].before;
                const diagram::element_description_t &after = edits[index].after;
                bool placed = edits[index].element == diagram::element_t::node || edits[index].element == diagram::element_t::joint;
                if (!placed || !before.id || before.id != after.id)
                {
                    continue; // a node or a joint moved in place, nothing made or taken out
                }
                uint64_t id = after.id;
                bool holds = false;
                for (uint32_t at = 0; at < held_count && !holds; at++)
                {
                    holds = held[at] == id;
                }
                if (!eases || holds)
                {
                    map_remove(&separating->eases, id); // held nodes stand where the person put them, and at a motion scale of 0 at once
                    continue;
                }
                _diagram_ease_t ease = {};
                ease.from_x = before.x;
                ease.from_y = before.y;
                ease.from_width = before.width;
                ease.from_height = before.height;
                _diagram_eased(*pass, id, &ease.from_x, &ease.from_y, &ease.from_width, &ease.from_height); // moved again on its way: from where it is drawn
                ease.to_x = after.x;
                ease.to_y = after.y;
                ease.to_width = after.width;
                ease.to_height = after.height;
                if (!map_set(&separating->eases, id, ease))
                {
                    _diagram_separation_refused(builder, separating, "ease a separated node"); // placed at once, without its ease - and said
                }
            }
            if (separating->eases.length)
            {
                request_frame(builder, 0.0f, pass->source); // its first step is the next begin's
            }
        }

        // **An ask whole or not at all**: its held ids are the frame's, so a refused one cannot be kept for
        // the next frame - it is said at the next begin, and nothing of it is asked: never a separation holding some of
        // what it was asked to hold.
        bool _diagram_separation_ask(_diagram_pass_t *pass, const uint64_t *held, uint32_t count)
        {
            _diagram_separating_t *separating = pass->state->separating;
            if (!_diagram_list_union(&separating->asked, held, count))
            {
                separating->ask_refused = true;
                return false;
            }
            separating->wanted = true;
            return true;
        }

        void _diagram_separation_join(builder_t builder, _diagram_pass_t *pass, const uint64_t *held, uint32_t count, list_t<diagram::edit_t> *events)
        {
            _diagram_separating_t *separating = pass->state->separating;
            bool own = pass->options.overlaps.nodes;
            if (!own && !separating->wanted)
            {
                return;
            }
            list_t<uint64_t> all = {};
            list_init(&all, allocator_temporary());
            if ((own && !_diagram_list_union(&all, held, count)) || !_diagram_list_union(&all, separating->asked.data, separating->asked.length))
            {
                _diagram_separation_refused(builder, separating, "separate the nodes asked"); // asked kept: tried again
                return;
            }
            if (_diagram_separation_now(builder, pass, all.data, all.length, events))
            {
                list_clear(&separating->asked); // made: what was asked is done - refused, it is kept and tried again
                separating->wanted = false;
            }
        }

        void _diagram_separation_settle(builder_t builder, _diagram_pass_t *pass, diagram_event_t *event)
        {
            _diagram_separating_t *separating = pass->state->separating;
            if (!separating->wanted || _diagram_gesture_held(*pass))
            {
                return;
            }
            list_t<uint64_t> asked = {};
            list_init(&asked, allocator_temporary());
            list_t<diagram::edit_t> events = {};
            list_init(&events, allocator_temporary());
            if (!_diagram_list_union(&asked, separating->asked.data, separating->asked.length))
            {
                _diagram_separation_refused(builder, separating, "separate the nodes asked"); // asked kept: tried again
                return;
            }
            if (_diagram_separation_now(builder, pass, asked.data, asked.length, &events))
            {
                list_clear(&separating->asked); // made - refused, kept and tried again
                separating->wanted = false;
                _diagram_tell(builder, events.data, events.length, event);
            }
        }

        void _diagram_separation_begin(builder_t builder, _diagram_pass_t *pass, const _diagram_pass_t *before, diagram_event_t *event)
        {
            _diagram_separating_t *separating = pass->state->separating;
            _diagram_eases_step(builder, pass);
            if (separating->ask_refused)
            {
                separating->ask_refused = false;
                _diagram_separation_refused(builder, separating, "keep a separation asked"); // its ids were the frame's: not kept
            }
            if (separating->told.length)
            {
                _diagram_tell(builder, separating->told.data, separating->told.length, event); // what `placed` made the frame before: its own step
                list_clear(&separating->told);
            }
            diagram_view_t *view = pass->view;
            if (view->_separate)
            {
                _diagram_separation_ask(pass, view->_separate_held, view->_separate_count); // out of the frame's memory before it goes
                view->_separate = false;
                view->_separate_held = nullptr;
                view->_separate_count = 0;
            }
            // **a field's growth**: the node the keyboard is in noted as it comes in, and
            // separated as it leaves where it grew - holding the node the keyboard went to as well, so the
            // press that took it there does not send the node under the pointer away
            if (!pass->options.overlaps.nodes || !before)
            {
                return;
            }
            uint64_t now = 0;
            for (uint32_t index = 0; index < before->declared_count && !now; index++)
            {
                const _diagram_declared_t &declared = before->declared[index];
                if (!declared.frame && diagram::element(*pass->graph, declared.node) == diagram::element_t::node && focus_within(builder, declared.box))
                {
                    now = declared.node;
                }
            }
            if (now == separating->keyboard)
            {
                return;
            }
            diagram::node_description_t record = {};
            if (separating->keyboard && diagram::describe(*pass->graph, diagram::node_t{separating->keyboard}, &record) &&
                (record.width > separating->keyboard_width || record.height > separating->keyboard_height))
            {
                uint64_t held[2] = {separating->keyboard, now};
                _diagram_separation_ask(pass, held, now ? 2u : 1u);
            }
            separating->keyboard = now;
            record = {};
            diagram::describe(*pass->graph, diagram::node_t{now}, &record);
            separating->keyboard_width = record.width;
            separating->keyboard_height = record.height;
        }

        // ---- an expand's first write ------------------------------------------------------------

        // The nodes shut with no open footprint, as the graph stands before this frame's write-backs: one
        // of them open since - by the person's chevron or by the app - is marked, and separated at its
        // open footprint's first write. A node never shut, first written because a pan reached it, is
        // never marked: panning a diagram made in code sets nothing jumping.
        void _diagram_separation_scan(_diagram_pass_t *pass)
        {
            _diagram_separating_t *separating = pass->state->separating;
            if (!pass->options.overlaps.nodes)
            {
                return;
            }
            uint64_t version = diagram::version(*pass->graph);
            if (separating->shut_valid && separating->shut_graph == pass->graph && separating->shut_version == version)
            {
                return;
            }
            uint32_t count = 0;
            const diagram::node_description_t *nodes = diagram::node_list(*pass->graph, &count);
            // **both rooms before anything changes**: refused, the shut and its version as they were, so
            // the next frame scans again - said at the next begin
            if (!list_reserve_more(&separating->expanded, separating->shut.length) || !list_reserve(&separating->shut, count))
            {
                separating->ask_refused = true;
                return;
            }
            if (separating->shut_valid && separating->shut_graph == pass->graph)
            {
                // the nodes and the shut both in id order: a walk of the two
                uint32_t at = 0;
                for (uint32_t index = 0; index < separating->shut.length; index++)
                {
                    uint64_t id = separating->shut.data[index];
                    while (at < count && nodes[at].id < id)
                    {
                        at++;
                    }
                    if (at < count && nodes[at].id == id && !nodes[at].collapsed && nodes[at].open_width == 0.0f && nodes[at].open_height == 0.0f &&
                        !_diagram_listed(separating->expanded, id))
                    {
                        list_push_reserved(&separating->expanded) = id;
                    }
                }
            }
            list_clear(&separating->shut);
            for (uint32_t index = 0; index < count; index++)
            {
                const diagram::node_description_t &node = nodes[index];
                if (!node.is_frame && node.collapsed && node.open_width == 0.0f && node.open_height == 0.0f)
                {
                    list_push_reserved(&separating->shut) = node.id;
                }
            }
            separating->shut_graph = pass->graph;
            separating->shut_version = version;
            separating->shut_valid = true;
        }

        void _diagram_separation_placed(builder_t builder, _diagram_pass_t *pass)
        {
            _diagram_separating_t *separating = pass->state->separating;
            if (!pass->options.overlaps.nodes || !separating->expanded.length)
            {
                return;
            }
            list_t<uint64_t> written = {};
            list_init(&written, allocator_temporary());
            if (!list_reserve(&written, separating->expanded.length))
            {
                _diagram_separation_refused(builder, separating, "separate an expanded node"); // the marks kept: tried again
                return;
            }
            for (uint32_t index = 0; index < separating->expanded.length; index++)
            {
                uint64_t id = separating->expanded.data[index];
                diagram::node_description_t record = {};
                if (diagram::describe(*pass->graph, diagram::node_t{id}, &record) && !record.collapsed && (record.open_width != 0.0f || record.open_height != 0.0f))
                {
                    list_push_reserved(&written) = id; // first written: separated at it
                }
            }
            // **the marks go only with what they asked done**: a separation, or an ask, refused keeps them,
            // and the next frame tries again; nothing is made that the app is not told of
            bool done = !written.length;
            if (written.length && _diagram_gesture_held(*pass))
            {
                done = _diagram_separation_ask(pass, written.data, written.length); // made at the gesture's end
            }
            else if (written.length)
            {
                list_t<diagram::edit_t> events = {};
                list_init(&events, allocator_temporary());
                done = _diagram_separation_now(builder, pass, written.data, written.length, &events);
                if (done && !list_reserve_more(&separating->told, events.length))
                {
                    _diagram_separation_undo(pass, events.data, events.length); // told by nobody: put back whole
                    _diagram_separation_refused(builder, separating, "tell what a separation made");
                    done = false;
                }
                for (uint32_t index = 0; done && index < events.length; index++)
                {
                    list_push_reserved(&separating->told) = events.data[index]; // told by the next begin_diagram, as its own step
                }
            }
            uint32_t kept = 0;
            for (uint32_t index = 0; index < separating->expanded.length; index++)
            {
                uint64_t id = separating->expanded.data[index];
                diagram::node_description_t record = {};
                if (!diagram::describe(*pass->graph, diagram::node_t{id}, &record) || record.collapsed)
                {
                    continue; // gone, or shut again: the mark goes with it
                }
                if (done && (record.open_width != 0.0f || record.open_height != 0.0f))
                {
                    continue; // separated at its first write, or asked: the mark done
                }
                separating->expanded.data[kept++] = id;
            }
            separating->expanded.length = kept;
        }

        // ---- the preview -----------------------------------------------------------------------

        static void _diagram_separation_job_free(_diagram_separation_job_t *job)
        {
            list_free(&job->nodes);
            list_free(&job->joints);
            list_free(&job->held);
            list_free(&job->plan);
            free(job->allocator, job, sizeof(*job));
        }

        static void _diagram_separation_job_landed(void *user_data, uint32_t worker_index)
        {
            PYCO_UNUSED(worker_index); // the main thread's: there is one of it
            _diagram_separation_job_t *job = (_diagram_separation_job_t *)user_data;
            if (job->abandoned)
            {
                _diagram_separation_job_free(job); // the view went first: nobody else holds it
                return;
            }
            job->landed = true;
        }

        static void _diagram_separation_job_run(void *user_data, uint32_t worker_index)
        {
            PYCO_UNUSED(worker_index); // a plan keeps nothing per worker
            _diagram_separation_job_t *job = (_diagram_separation_job_t *)user_data;
            // refused, a plan never drawn: thrown away at its landing, and asked again
            job->refused = !diagram::separation_plan(job->nodes.data, job->nodes.length, job->joints.data, job->joints.length, job->held.data, job->held.length, job->options, &job->plan);
            while (!jobs::run_on_main(job->jobs, {_diagram_separation_job_landed, job}))
            {
                thread_yield(); // the main thread's queue is full: it empties at its next turn, and the view waits on this
            }
        }

        bool _diagram_separation_hand_off(builder_t builder, _diagram_pass_t *pass, const _diagram_records_t &records, const diagram::node_t *held, uint32_t count)
        {
            _diagram_separating_t *separating = pass->state->separating;
            allocator_t *allocator = pass->state->allocator;
            uint32_t node_count = records.nodes.length;
            uint32_t joint_count = records.joints.length;
            const diagram::node_description_t *nodes = records.nodes.data;
            const diagram::joint_description_t *joints = records.joints.data;
            _diagram_separation_job_t *job = allocate_struct<_diagram_separation_job_t>(allocator);
            if (!job)
            {
                set_error("ui: diagram_view: the room for a separation job was refused: planned on the main thread");
                return false;
            }
            *job = {};
            job->allocator = allocator;
            job->jobs = pass->options.jobs;
            job->options = _diagram_separation_options(builder, *pass);
            job->gesture = separating->gesture;
            job->graph = pass->graph;
            job->version = diagram::version(*pass->graph);
            job->asked = separating->asked.length;
            // **the records, never the whole value**: the two arrays the plan over records reads, with the
            // release's membership played on them - a copy of the graph would copy its ports and wires too
            list_init(&job->nodes, allocator);
            list_init(&job->joints, allocator);
            list_init(&job->held, allocator);
            list_init(&job->plan, allocator);
            // `held` too: a plan short of a held node moves what the person holds
            if (!list_resize(&job->nodes, node_count) || !list_resize(&job->joints, joint_count) || !list_reserve(&job->held, count))
            {
                // refused: no job, said - planned here instead, as when the queue is full
                set_error("ui: diagram_view: the room to hand %u nodes and %u joints to a separation job was refused: planned on the main thread", node_count, joint_count);
                _diagram_separation_job_free(job);
                return false;
            }
            if (node_count)
            {
                memcpy(job->nodes.data, nodes, sizeof(diagram::node_description_t) * node_count);
            }
            if (joint_count)
            {
                memcpy(job->joints.data, joints, sizeof(diagram::joint_description_t) * joint_count);
            }
            for (uint32_t index = 0; index < count; index++)
            {
                list_push_reserved(&job->held) = held[index];
            }
            if (!jobs::run(job->jobs, {_diagram_separation_job_run, job}))
            {
                _diagram_separation_job_free(job); // the queue is full: planned here instead
                return false;
            }
            separating->job = job;
            return true;
        }

        // A landed job's plan taken where it is for the gesture under way - one from before it, or from
        // a move Escape put back, is thrown away.
        static void _diagram_separation_job_take(builder_t builder, _diagram_separating_t *separating)
        {
            _diagram_separation_job_t *job = separating->job;
            if (!job || !job->landed)
            {
                return;
            }
            separating->job = nullptr;
            if (job->refused)
            {
                // its plan's room refused on the worker: never drawn, and the preview asks again
                separating->planned = false;
                _diagram_separation_refused(builder, separating, "plan a separation on a worker");
            }
            else if (separating->gesture_live && job->gesture == separating->gesture)
            {
                list_t<diagram::separation_move_t> plan = separating->plan;
                separating->plan = job->plan;
                job->plan = plan;
                separating->planned = true;
                separating->planned_graph = job->graph;
                separating->planned_version = job->version;
                separating->planned_asked = job->asked;
                separating->refusal_said = false; // landed: a refusal after it is said again
            }
            _diagram_separation_job_free(job);
        }

        void _diagram_separation_preview(builder_t builder, _diagram_pass_t *pass)
        {
            _diagram_state_t *state = pass->state;
            _diagram_separating_t *separating = state->separating;
            _diagram_separation_job_take(builder, separating);
            bool held = state->gesture == _diagram_gesture_t::move || state->gesture == _diagram_gesture_t::resize;
            if (!pass->options.overlaps.nodes || !pass->laid || !held || state->over)
            {
                if (separating->gesture_live)
                {
                    separating->gesture_live = false; // let go, or put back: the preview gone, a landing for it never drawn
                    separating->planned = false;
                    list_clear(&separating->plan);
                }
                return;
            }
            if (!separating->gesture_live)
            {
                separating->gesture++;
                separating->gesture_live = true;
                separating->planned = false;
                list_clear(&separating->plan);
            }
            // what the release would hold: the moved roots, or the frame resized - and every one asked meanwhile
            list_t<uint64_t> holding = {};
            list_init(&holding, allocator_temporary());
            bool held_whole = true;
            if (state->gesture == _diagram_gesture_t::move)
            {
                held_whole = _diagram_moved_roots(state, *pass->graph, state->moving.data, state->moving.length, &holding);
            }
            else
            {
                held_whole = list_push(&holding, state->grabbed) != nullptr;
            }
            held_whole = held_whole && _diagram_list_union(&holding, separating->asked.data, separating->asked.length);
            list_t<diagram::node_t> nodes = {};
            list_init(&nodes, allocator_temporary());
            // what the plan holds, whole: a node left out of it would be moved by the preview
            held_whole = held_whole && list_reserve(&nodes, holding.length);
            if (!held_whole)
            {
                separating->planned = false;
                _diagram_separation_refused(builder, separating, "plan a separation");
                return;
            }
            for (uint32_t index = 0; index < holding.length; index++)
            {
                if (diagram::element(*pass->graph, holding.data[index]) == diagram::element_t::node)
                {
                    list_push_reserved(&nodes) = diagram::node_t{holding.data[index]};
                }
            }
            uint64_t version = diagram::version(*pass->graph);
            bool fresh = separating->planned && separating->planned_graph == pass->graph && separating->planned_version == version && separating->planned_asked == separating->asked.length;
            _diagram_records_t records = {};
            if (!fresh && !_diagram_records_copy(*pass->graph, allocator_temporary(), &records))
            {
                separating->planned = false; // refused, and said: no plan is drawn this frame, never one for another version
            }
            else if (!fresh)
            {
                // **what the release does, membership first** (decided at the build O): the gesture's one
                // decision played on a copy of the records, and the plan made over that copy
                list_t<_diagram_member_t> decided = {};
                list_init(&decided, allocator_temporary());
                if (!_diagram_membership_of_gesture(*pass, &records, &decided))
                {
                    separating->planned = false; // the moved roots' room refused: no plan drawn this frame, and asked again
                    _diagram_separation_refused(builder, separating, "plan a separation");
                    return;
                }
                uint32_t node_count = records.nodes.length;
                if (node_count >= DIAGRAM_SEPARATION_WORKER_NODES && jobs::is_valid(pass->options.jobs))
                {
                    if (!separating->job && !_diagram_separation_hand_off(builder, pass, records, nodes.data, nodes.length))
                    {
                        node_count = 0; // the queue full: planned here
                    }
                }
                if (node_count < DIAGRAM_SEPARATION_WORKER_NODES || !jobs::is_valid(pass->options.jobs))
                {
                    list_clear(&separating->plan);
                    // refused, no plan drawn this frame - never a part of one - and asked again
                    separating->planned = diagram::separation_plan(records.nodes.data, records.nodes.length, records.joints.data, records.joints.length, nodes.data, nodes.length,
                                                                   _diagram_separation_options(builder, *pass), &separating->plan);
                    if (!separating->planned)
                    {
                        _diagram_separation_refused(builder, separating, "plan a separation");
                    }
                    else
                    {
                        separating->refusal_said = false;
                    }
                    separating->planned_graph = pass->graph;
                    separating->planned_version = version;
                    separating->planned_asked = separating->asked.length;
                }
                // else a job flies: its landing runs on the main thread inside an iteration, whose jobs hook
                // says a frame follows it - and until then the last landing for this gesture is drawn
            }
            if (!separating->planned || !separating->plan.length)
            {
                return;
            }
            // **a drawing is no element**: one box of no size at the content's corner, drawn past it
            box_t over = {};
            over.id = "separation";
            over.position = position_t::absolute;
            over.width = fixed(0.0f);
            over.height = fixed(0.0f);
            over.source = pass->source;
            ui::box(builder, over, pass->source);
            render_buffer_t buffer = element_render(builder, last(builder));
            const theme_t &tokens = theme(builder);
            _metrics_t metrics = _metrics(builder);
            style_t node_look = _diagram_look(builder, "diagram.separation", control_state_t::normal,
                                              {.border = solid(_fade(tokens.accent, 0.7f)), .border_width = pixels(1.0f), .corner_radius = corners(metrics.corner_radius)});
            style_t frame_look = node_look;
            frame_look.corner_radius = corners(metrics.corner_radius_large);
            for (uint32_t index = 0; index < separating->plan.length; index++)
            {
                const diagram::separation_move_t &move = separating->plan.data[index];
                diagram::node_description_t record = {};
                if (!diagram::describe(*pass->graph, diagram::node_t{move.id}, &record))
                {
                    continue; // a joint its frame carries: the frame's outline says where it goes
                }
                add_rect(buffer, _diagram_on_pixels(*pass, move.x, move.y, (float64_t)move.width, (float64_t)move.height), record.is_frame ? frame_look : node_look);
            }
        }

        void _diagram_separating_free(_diagram_separating_t *separating, allocator_t *allocator)
        {
            if (separating->job)
            {
                if (separating->job->landed)
                {
                    _diagram_separation_job_free(separating->job);
                }
                else
                {
                    separating->job->abandoned = true; // in flight: its landing frees it
                }
            }
            map_free(&separating->eases);
            list_free(&separating->asked);
            list_free(&separating->told);
            list_free(&separating->shut);
            list_free(&separating->expanded);
            list_free(&separating->plan);
            free(allocator, separating, sizeof(*separating));
        }
    } // namespace ui
} // namespace pyco
