// routing.cpp - the view's router. With `overlaps.wires` the view routes its
// graph's orthogonal wires with a diagram::router_t of its own, through the graph's door with its
// flow and its grid, so an app with no view routes the same input to the same bits; the routes
// it draws are that router's where both ends of a wire stand as their records say, and
// `_diagram_route`'s anywhere else (wires.cpp, one door).
//
// **When**: at the first reader of a route in a frame - a marker's anchor on a wire, inside the
// solve, or `placed` after the frame's write-backs - and only where the graph, its version or the
// options moved since it routed. A move is applied at declaration, before anything is placed, so a
// marker and the wire it rides agree through a drag; `placed` asks again where its write-backs
// moved the version, incrementally.
//
// **Where**: on the main thread, or - where a call would search ROUTER_WORKER_CONNECTORS
// connectors or more, no move is held and the app handed a pool - on a worker, which routes a copy
// of the router and of its input. One job a view; its result is handed back through
// `run_on_main` and taken where the view routed nothing since it began, then routed on to the
// version then current by the same decision. A held move routes on the main thread whatever it
// searches: on a worker the dragged node's wires would trail the hand by the job's frames.
//
// **A refused room**: the router answers false, as it was or empty. On the main thread the frame is
// marked refused, the wires it has no route for are drawn as unrouted ones are, and the next frame asks again. A job
// refused is thrown away where it lands - the view's own router stands - and asked again; a job that cannot begin is
// routed here instead, as when the queue is full. Each is said once until it routes.

#include "internal.h"

namespace pyco
{
    namespace ui
    {
        diagram::router_options_t _diagram_router_options(const _diagram_pass_t &pass)
        {
            diagram::router_options_t options = {};
            options.flow = pass.options.flow;
            options.grid = pass.options.grid;
            return options;
        }

        static bool _diagram_same_router_options(const diagram::router_options_t &a, const diagram::router_options_t &b)
        {
            return a.flow == b.flow && a.grid == b.grid && a.margin == b.margin && a.spacing == b.spacing && a.bend_penalty == b.bend_penalty && a.expansions == b.expansions;
        }

        // A routing refused its room: the frame is marked short - its wires drawn from what the router
        // answers, unrouted where it answers nothing - the next frame asked for, to route them again, and it said once
        // until a routing lands.
        static void _diagram_routing_refused(builder_t builder, _diagram_routing_t *routing, const char *what)
        {
            mark_refused(builder);
            request_frame(builder);
            if (!routing->refusal_said)
            {
                set_error("ui: diagram_view: the room to %s was refused: the wires are drawn as they stand and routed again next frame", what);
                routing->refusal_said = true;
            }
        }

        // **A channel too large for the router**: an answer for this graph, version and options, not a room
        // to ask for again - so not asked again until one of them changes, and said once, by its cause.
        static void _diagram_routing_too_large(_diagram_routing_t *routing, const diagram::graph_t *graph, uint64_t version, const diagram::router_options_t &options)
        {
            routing->routed = false;
            routing->too_large = true;
            routing->graph = graph;
            routing->version = version;
            routing->options = options;
            if (!routing->refusal_said)
            {
                set_error("ui: diagram_view: a channel holds more wires than the router orders (ROUTER_MAXIMUM_CHANNEL_ELEMENTS, %u): the wires are drawn unrouted until the diagram changes",
                          diagram::ROUTER_MAXIMUM_CHANNEL_ELEMENTS);
                routing->refusal_said = true;
            }
        }

        // A job that could not begin: routed on the main thread instead, and said once until a job begins.
        static void _diagram_job_refused(_diagram_routing_t *routing)
        {
            if (!routing->job_refusal_said)
            {
                set_error("ui: diagram_view: the room to hand a routing to a worker was refused: it is routed on the main thread");
                routing->job_refusal_said = true;
            }
        }

        // ---- the worker ------------------------------------------------------------------------------

        static void _diagram_job_free(_diagram_job_t *job)
        {
            diagram::router_free(&job->router);
            list_free(&job->obstacles);
            list_free(&job->connectors);
            list_free(&job->runs);
            list_free(&job->run_points);
            free(job->allocator, job, sizeof(*job));
        }

        // The main thread's turn, inside an iteration: the jobs hook says a frame follows it, so a loop
        // waiting for a reason draws what landed.
        static void _diagram_job_landed(void *user_data, uint32_t worker_index)
        {
            PYCO_UNUSED(worker_index); // the main thread's: there is one of it
            _diagram_job_t *job = (_diagram_job_t *)user_data;
            if (job->abandoned)
            {
                _diagram_job_free(job); // the view went first: nobody else holds it
                return;
            }
            job->landed = true;
        }

        static void _diagram_job_run(void *user_data, uint32_t worker_index)
        {
            PYCO_UNUSED(worker_index); // a routing keeps nothing per worker
            _diagram_job_t *job = (_diagram_job_t *)user_data;
            // refused, its router is the copy's as it was or empty: thrown away at the landing, never taken
            job->refused = !diagram::route(&job->router, job->obstacles.data, job->obstacles.length, job->connectors.data, job->connectors.length, job->runs.data, job->runs.length, job->options);
            while (!jobs::run_on_main(job->jobs, {_diagram_job_landed, job}))
            {
                thread_yield(); // the main thread's queue is full: it empties at its next turn, and the view waits on this
            }
        }

        static bool _diagram_job_begin(const _diagram_pass_t &pass, _diagram_routing_t *routing, uint64_t version, const diagram::router_options_t &options)
        {
            allocator_t *allocator = pass.state->allocator;
            _diagram_job_t *job = allocate_struct<_diagram_job_t>(allocator);
            if (!job)
            {
                _diagram_job_refused(routing);
                return false; // routed here instead
            }
            *job = {};
            job->allocator = allocator;
            job->jobs = pass.options.jobs;
            job->options = options;
            job->graph = pass.graph;
            job->version = version;
            job->routings = routing->routings;
            job->router.allocator = allocator;
            list_init(&job->obstacles, allocator);
            list_init(&job->connectors, allocator);
            list_init(&job->runs, allocator);
            list_init(&job->run_points, allocator);
            // **The copy and the input whole, or no job**: a run's span names the job's own copy of its
            // points, so every room comes first; refused, the view routes here instead
            if (!diagram::router_copy(routing->router, &job->router) || !list_reserve(&job->obstacles, routing->obstacles.length) ||
                !list_reserve(&job->connectors, routing->connectors.length) || !list_reserve(&job->runs, routing->runs.length) ||
                !list_reserve(&job->run_points, routing->run_points.length))
            {
                _diagram_job_free(job);
                _diagram_job_refused(routing);
                return false;
            }
            for (uint32_t index = 0; index < routing->obstacles.length; index++)
            {
                list_push_reserved(&job->obstacles) = routing->obstacles.data[index];
            }
            for (uint32_t index = 0; index < routing->connectors.length; index++)
            {
                list_push_reserved(&job->connectors) = routing->connectors.data[index];
            }
            // the runs, their spans named in the job's own copy of their points
            for (uint32_t index = 0; index < routing->run_points.length; index++)
            {
                list_push_reserved(&job->run_points) = routing->run_points.data[index];
            }
            for (uint32_t index = 0; index < routing->runs.length; index++)
            {
                diagram::route_run_t run = routing->runs.data[index];
                run.points = job->run_points.data + (run.points - routing->run_points.data);
                list_push_reserved(&job->runs) = run;
            }
            if (!jobs::run(job->jobs, {_diagram_job_run, job}))
            {
                _diagram_job_free(job); // the queue is full: this one is routed here
                return false;
            }
            routing->job = job;
            routing->job_refusal_said = false;
            routing->asked++;
            return true;
        }

        // A landed job's router taken where the view routed nothing since it began - an older
        // landing, behind a held move routed here meanwhile, is thrown away, and so is a refused one: the view's own
        // router stands, and the version it routed is left behind, so this frame asks again.
        static void _diagram_job_take(builder_t builder, _diagram_routing_t *routing)
        {
            _diagram_job_t *job = routing->job;
            routing->job = nullptr;
            if (job->refused && diagram::router_statistics(job->router).channel_too_large)
            {
                _diagram_routing_too_large(routing, job->graph, job->version, job->options);
            }
            else if (job->refused)
            {
                _diagram_routing_refused(builder, routing, "route the view's wires on a worker");
            }
            else if (job->routings == routing->routings)
            {
                diagram::router_free(&routing->router);
                routing->router = job->router;
                job->router = {};
                routing->routed = true;
                routing->too_large = false;
                routing->graph = job->graph;
                routing->version = job->version;
                routing->options = job->options;
                routing->routings++;
                routing->refusal_said = false;
            }
            _diagram_job_free(job);
        }

        void _diagram_routing_free(_diagram_routing_t *routing, allocator_t *allocator)
        {
            if (routing->job)
            {
                if (routing->job->landed)
                {
                    _diagram_job_free(routing->job);
                }
                else
                {
                    routing->job->abandoned = true; // in flight: its landing frees it
                }
            }
            diagram::router_free(&routing->router);
            list_free(&routing->obstacles);
            list_free(&routing->connectors);
            list_free(&routing->runs);
            list_free(&routing->run_points);
            free(allocator, routing, sizeof(*routing));
        }

        // ---- routing ---------------------------------------------------------------------------------

        void _diagram_route_wires(builder_t builder, const _diagram_pass_t &pass)
        {
            _diagram_routing_t *routing = pass.state ? pass.state->routing : nullptr;
            if (!routing || !pass.options.overlaps.wires || !pass.graph)
            {
                return;
            }
            if (routing->job && routing->job->landed)
            {
                _diagram_job_take(builder, routing);
            }
            diagram::router_options_t options = _diagram_router_options(pass);
            uint64_t version = diagram::version(*pass.graph);
            if ((routing->routed || routing->too_large) && routing->graph == pass.graph && routing->version == version && _diagram_same_router_options(routing->options, options))
            {
                return;
            }
            bool held = pass.state->gesture == _diagram_gesture_t::move;
            if (routing->job && !held)
            {
                return; // one job a view: what it lands is routed on, and the routes it had are drawn meanwhile
            }
            list_clear(&routing->obstacles);
            list_clear(&routing->connectors);
            list_clear(&routing->runs);
            list_clear(&routing->run_points);
            if (!diagram::route_input(*pass.graph, options, &routing->obstacles, &routing->connectors, &routing->runs, &routing->run_points))
            {
                routing->routed = false; // its input refused: the router not asked, and asked again next frame
                _diagram_routing_refused(builder, routing, "gather the view's wires to route");
                return;
            }
            if (!held && !routing->job && jobs::is_valid(pass.options.jobs) &&
                diagram::route_searches(routing->router, routing->obstacles.data, routing->obstacles.length, routing->connectors.data, routing->connectors.length, options) >= diagram::ROUTER_WORKER_CONNECTORS &&
                _diagram_job_begin(pass, routing, version, options))
            {
                return;
            }
            routing->asked++;
            if (!diagram::route(&routing->router, routing->obstacles.data, routing->obstacles.length, routing->connectors.data, routing->connectors.length, routing->runs.data,
                                routing->runs.length, options))
            {
                if (diagram::router_statistics(routing->router).channel_too_large)
                {
                    _diagram_routing_too_large(routing, pass.graph, version, options);
                    return;
                }
                routing->routed = false; // the router as it was or empty: drawn from what it answers, and asked again next frame
                _diagram_routing_refused(builder, routing, "route the view's wires");
                return;
            }
            routing->refusal_said = false;
            routing->too_large = false;
            routing->routed = true;
            routing->graph = pass.graph;
            routing->version = version;
            routing->options = options;
            routing->routings++;
        }

        // Where the router stands an end: place() of a port's record, a joint's record - what the
        // graph's door hands it.
        static bool _diagram_record_end(const _diagram_pass_t &pass, uint64_t endpoint, _diagram_point_t *at)
        {
            diagram::element_t kind = diagram::element(*pass.graph, endpoint);
            if (kind == diagram::element_t::joint)
            {
                diagram::joint_description_t joint = {};
                if (!diagram::describe(*pass.graph, diagram::joint_t{endpoint}, &joint))
                {
                    return false;
                }
                *at = {joint.x, joint.y};
                return true;
            }
            diagram::port_place_t place = {};
            if (kind != diagram::element_t::port || !diagram::place(*pass.graph, diagram::port_t{endpoint}, pass.options.flow, &place))
            {
                return false;
            }
            *at = {place.x, place.y};
            return true;
        }

        bool _diagram_end_held(const _diagram_pass_t &pass, uint64_t endpoint)
        {
            if (diagram::element(*pass.graph, endpoint) == diagram::element_t::joint)
            {
                return !_diagram_easing(pass, endpoint);
            }
            const uint32_t *index = pass.ports.length ? map_get(&pass.port_index, endpoint) : nullptr;
            return !index || pass.ports.data[*index]->held;
        }

        bool _diagram_routed_route(const _diagram_pass_t &pass, const diagram::wire_description_t &wire, list_t<_diagram_point_t> *out)
        {
            const _diagram_routing_t *routing = pass.state ? pass.state->routing : nullptr;
            if (!pass.options.overlaps.wires || wire.shape != diagram::shape_t::orthogonal || pass.zoom < pass.options.header_zoom || !routing || !routing->routed || routing->graph != pass.graph)
            {
                return false;
            }
            if (!_diagram_end_held(pass, wire.from.id) || !_diagram_end_held(pass, wire.to.id))
            {
                return false;
            }
            uint32_t count = 0;
            const diagram::route_point_t *points = diagram::routed(routing->router, wire.id, &count);
            _diagram_point_t from = {};
            _diagram_point_t to = {};
            if (!points || count < 2 || !_diagram_record_end(pass, wire.from.id, &from) || !_diagram_record_end(pass, wire.to.id, &to))
            {
                return false;
            }
            if (points[0].x != from.x || points[0].y != from.y || points[count - 1].x != to.x || points[count - 1].y != to.y)
            {
                return false; // routed before its ends moved: a job in flight, or a version not yet routed
            }
            for (uint32_t index = 0; index < count; index++)
            {
                list_push(out, _diagram_point_t{points[index].x, points[index].y});
            }
            return true;
        }

        // ---- detecting -------------------------------------------------------------------------------

        struct _diagram_spread_t // a node drawn, as a rectangle
        {
            float64_t left, top, right, bottom;
            uint64_t id;
        };

        static int _diagram_spread_order(const void *first, const void *second)
        {
            const _diagram_spread_t *a = (const _diagram_spread_t *)first;
            const _diagram_spread_t *b = (const _diagram_spread_t *)second;
            if (a->left != b->left)
            {
                return a->left < b->left ? -1 : 1;
            }
            return a->id < b->id ? -1 : (a->id > b->id ? 1 : 0);
        }

        static int _diagram_pair_order(const void *first, const void *second)
        {
            const diagram::overlap_t *a = (const diagram::overlap_t *)first;
            const diagram::overlap_t *b = (const diagram::overlap_t *)second;
            if (a->first != b->first)
            {
                return a->first < b->first ? -1 : 1;
            }
            return a->second < b->second ? -1 : (a->second > b->second ? 1 : 0);
        }

        void diagram_overlaps(builder_t builder, const diagram_view_t &view, list_t<diagram::overlap_t> *out)
        {
            const _diagram_pass_t *last = _diagram_last_pass(builder, view._frame.canvas_id);
            const _diagram_state_t *state = view._frame.canvas_id ? (const _diagram_state_t *)ui::state(builder, view._frame.canvas_id, _diagram_state_kind(context(builder))) : nullptr;
            if (!last || !state || !state->drawn)
            {
                return;
            }
            const _diagram_drawn_t &drawn = *state->drawn;
            allocator_t *scratch = allocator_temporary();
            list_t<diagram::route_point_t> points = {};
            list_init(&points, scratch, drawn.points.length);
            for (uint32_t index = 0; index < drawn.points.length; index++)
            {
                list_push(&points, diagram::route_point_t{drawn.points.data[index].x, drawn.points.data[index].y});
            }
            list_t<diagram::route_polyline_t> routes = {};
            list_init(&routes, scratch, drawn.routes.length);
            for (uint32_t index = 0; index < drawn.routes.length; index++)
            {
                // each end's obstacle, its port's node - a joint none - so an end on an outline, inside its
                // footprint, leaves it by its lead and no `through`
                const _diagram_route_t &route = drawn.routes.data[index];
                diagram::port_description_t from = {};
                diagram::port_description_t to = {};
                uint64_t from_node = diagram::describe(*last->graph, diagram::port_t{route.from}, &from) ? from.node.id : 0;
                uint64_t to_node = diagram::describe(*last->graph, diagram::port_t{route.to}, &to) ? to.node.id : 0;
                list_push(&routes, diagram::route_polyline_t{route.wire, route.from, route.to, points.data + route.first, route.count, from_node, to_node});
            }
            diagram::route_overlaps(routes.data, routes.length, drawn.obstacles.data, drawn.obstacles.length, out);
            // **and two of those nodes lying over each other**: at a margin of 0 - touching is
            // none - whatever frame each stands in, what a person sees; swept by their left edges
            uint32_t count = drawn.obstacles.length;
            _diagram_spread_t *spread = allocate_array<_diagram_spread_t>(scratch, (size_t)count + 1);
            for (uint32_t index = 0; index < count; index++)
            {
                const diagram::route_obstacle_t &node = drawn.obstacles.data[index];
                spread[index] = {node.x, node.y, node.x + node.width, node.y + node.height, node.id};
            }
            qsort(spread, count, sizeof(_diagram_spread_t), _diagram_spread_order);
            list_t<diagram::overlap_t> pairs = {};
            list_init(&pairs, scratch);
            for (uint32_t first = 0; first < count; first++)
            {
                for (uint32_t second = first + 1; second < count && spread[second].left < spread[first].right; second++)
                {
                    if (spread[second].top < spread[first].bottom && spread[first].top < spread[second].bottom)
                    {
                        uint64_t a = spread[first].id;
                        uint64_t b = spread[second].id;
                        list_push(&pairs, diagram::overlap_t{diagram::overlap_kind_t::nodes, a < b ? a : b, a < b ? b : a});
                    }
                }
            }
            qsort(pairs.data, pairs.length, sizeof(diagram::overlap_t), _diagram_pair_order);
            for (uint32_t index = 0; index < pairs.length; index++)
            {
                list_push(out, pairs.data[index]);
            }
        }
    } // namespace ui
} // namespace pyco
