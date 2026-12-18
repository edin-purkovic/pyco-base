#pragma once
// pyco_base/src/diagram/internal.h - what the files under pyco_base/src/diagram/ share.
// graph.cpp is the value: its state on first use, the ids, the interned names, the one
// path a record goes in, out and changes by with the adjacency it keeps, the reads, the selection,
// the version and where a port stands. edits.cpp is every edit with the events that undo it, and
// undo and redo, and the one rule every record is asked. walks.cpp is a net and
// what a rectangle holds. copies.cpp is copy, extract and merge. graph.cpp also holds the door a
// graph is restored through from any format, and document.cpp the .pdoc form, one client of it. outlines.cpp is a node's outline: its polyline, its
// inner rectangle, where a side's port meets it (place) and its containment, by place()'s mapping.
//
// **A list's position is no order**: every list is kept in id order, an id being minted in order
// and an undone removal restoring its id, so an element put back stands where it stood. Inside an
// edit or a group of undone events a record goes in at the end of its list and comes out as a
// hole - its id written 0 and its id out of the map - and the edit or the group settles every list
// once as it ends (_graph_settle): the holes closed and what went in out of place merged into its
// place, so removing many, or putting many back, is one pass and never a shift a record.
// Everything that walks a list before it settles passes over a hole and asks no order of it.
//
// **The adjacency is the value's, kept by that one path**: an endpoint's wires, a node's ports and
// a frame's members, each a sorted set of ids under the id they stand at. Every rule asked of a
// record asks it, so a rule costs the record's degree and never the value's size.

#include "../internal.h"
#include <string.h>

namespace pyco
{
    namespace diagram
    {
        struct _locator_t // where an id's record stands
        {
            element_t element;
            uint32_t index;
        };

        // The ids standing at one id, sorted: two inline, which is every port of a chain and every
        // joint that reroutes, so an endpoint of degree one or two allocates nothing.
        struct _ids_t
        {
            uint32_t count;
            uint32_t capacity; // of `spill`; 0 while they fit inline
            uint64_t held[2];
            uint64_t *spill;
        };
        inline const uint64_t *_ids_data(const _ids_t *ids) { return ids->capacity ? ids->spill : ids->held; }

        constexpr uint32_t _NO_TAIL = 0xffffffffu;

        struct _graph_t
        {
            allocator_t *allocator;
            uint64_t next;    // the counter: the id the next record is minted with
            uint64_t version; // the records'; the selection moves none
            list_t<node_description_t> nodes;
            list_t<port_description_t> ports;
            list_t<joint_description_t> joints;
            list_t<wire_description_t> wires;
            map_t<uint64_t, _locator_t> ids;
            map_t<uint64_t, _ids_t> wires_at;   // an endpoint's wires
            map_t<uint64_t, _ids_t> ports_at;   // a node's ports
            map_t<uint64_t, _ids_t> members_at; // a frame's nodes and joints
            uint32_t holes;                     // records taken out by the edit or group under way
            // Where each list's records stop standing in id order, by kind (node, port, joint,
            // wire): _NO_TAIL while none went in out of place, and the greatest id put in since it settled.
            uint32_t tail_from[4];
            uint64_t top[4];
            // The interned names - a port's name and kind - each allocated once and never freed
            // before graph_free, so a pointer in an event outlives every edit and a clear.
            list_t<char *> names;
            map_t<uint64_t, uint32_t> name_index; // a name's hash (combined with a probe on a clash) to its index in `names`
            list_t<uint64_t> selection;           // sorted
            uint64_t active;
        };

        // ---- graph.cpp ---------------------------------------------------------------------
        _graph_t *_graph_state(graph_t *graph);                 // made on first use
        const char *_intern(_graph_t *state, const char *text); // null and "" stay null; else the table's copy
        const _locator_t *_locate(const _graph_t *state, uint64_t id);
        node_description_t *_node(_graph_t *state, uint64_t id); // null for an id that is no node
        port_description_t *_port(_graph_t *state, uint64_t id);
        joint_description_t *_joint(_graph_t *state, uint64_t id);
        wire_description_t *_wire(_graph_t *state, uint64_t id);
        const node_description_t *_node(const _graph_t *state, uint64_t id);
        const port_description_t *_port(const _graph_t *state, uint64_t id);
        const joint_description_t *_joint(const _graph_t *state, uint64_t id);
        const wire_description_t *_wire(const _graph_t *state, uint64_t id);
        // **The one path**: a record put in at the end of its list, changed in place, or taken out
        // as a hole - its links in the adjacency following each time. Nothing else writes a record.
        void _insert_node(_graph_t *state, const node_description_t &record);
        void _insert_port(_graph_t *state, const port_description_t &record);
        void _insert_joint(_graph_t *state, const joint_description_t &record);
        void _insert_wire(_graph_t *state, const wire_description_t &record);
        void _replace_node(_graph_t *state, node_description_t *record, const node_description_t &after);
        void _replace_port(_graph_t *state, port_description_t *record, const port_description_t &after);
        void _replace_joint(_graph_t *state, joint_description_t *record, const joint_description_t &after);
        void _replace_wire(_graph_t *state, wire_description_t *record, const wire_description_t &after);
        void _hole(_graph_t *state, uint64_t id);
        void _graph_settle(_graph_t *state);                 // the holes closed, what went in out of place merged in, the map following, the selection dropping what went
        void _graph_reset(_graph_t *state, bool keep_names); // the records, the adjacency and the selection emptied
        // The adjacency, read: null where nothing stands at the id.
        const _ids_t *_wires_at(const _graph_t *state, uint64_t endpoint);
        const _ids_t *_ports_at(const _graph_t *state, uint64_t node);
        const _ids_t *_members_at(const _graph_t *state, uint64_t frame);

        // ---- edits.cpp ---------------------------------------------------------------------
        // **The one rule**: why a record would break the value, `none` where it keeps
        // every invariant - asked by every add before it mints, by undo and redo, by the door and by the
        // check, so each rule is said once. The first three words are the door's own (graph.cpp), which
        // asks an id against the records given before it asks the rule.
        enum class _refusal_t : uint32_t
        {
            none = 0,
            id_zero,      // the door's
            id_twice,     // the door's
            id_past_next, // the door's
            id_last,      // UINT64_MAX: the counter past it would wrap to 0
            not_finite,   // a place, a size or an offset
            word_unknown, // an enum past its set (a turn is read modulo four, as everywhere)
            frame_outline,
            frame_invalid,
            frame_ports,
            members_held,
            port_node,
            port_name_empty,
            port_name_twice,
            port_against_wire,
            port_full,
            joint_frame,
            wire_missing,
            wire_same_end,
            wire_two_outs,
            wire_two_ins,
            wire_twice,
            wire_full,
            wire_backwards,
            element_unknown,
        };
        const char *_refusal_words(_refusal_t refusal);
        // The record's own id not counted against itself; a record about to be added asked with the id the
        // counter stands at. It costs the record's degree.
        _refusal_t _record_refusal(const _graph_t *state, element_t element, const element_description_t &record);
        // Whether the counter can mint `count` more ids: never UINT64_MAX, so a counter standing there is
        // spent, and an edit that would mint past it is refused whole, before it changes anything.
        bool _room(const _graph_t *state, uint64_t count);
        // Whether the record would break an invariant standing in the value with `ignored` (a wire
        // being replaced, 0 none) not counted - what connect, reconnect, set_port, undo, redo, the
        // read and the check all ask, so the rules are said once.
        connection_t _wire_valid(const _graph_t *state, endpoint_t from, endpoint_t to, uint64_t ignored);
        void _wire_orient(const _graph_t *state, endpoint_t *from, endpoint_t *to); // swapped where from is an in port or to an out port
        bool _frame_valid(const _graph_t *state, uint64_t member, uint64_t frame);  // frame 0, or a frame the member is not and does not hold
        element_description_t _flat(const node_description_t &record);
        element_description_t _flat(const port_description_t &record);
        element_description_t _flat(const joint_description_t &record);
        element_description_t _flat(const wire_description_t &record);
        bool _graph_check(const graph_t &graph); // every invariant of the whole value, its adjacency against its records both ways: the cases', after every event

        // ---- walks.cpp ---------------------------------------------------------------------
        bool _bend(const _graph_t *state, uint64_t joint); // a joint of exactly two wires, both straight
        // run_of's walk on the records: the run's wires in order from its `from`, and where it stops - its ends and its bends
        // in order - into `stops` where given.
        bool _run_walk(const _graph_t *state, uint64_t wire, list_t<uint64_t> *wires, list_t<uint64_t> *stops, run_t *out);
        // The separation's places written as one edit (separation.cpp's door): each node at its corner,
        // a frame at its rectangle too, and each joint at its place - one event a record that changes,
        // in the order given.
        void _place(graph_t *graph, const separation_move_t *places, uint32_t count, flow_t flow, list_t<edit_t> *edits);

        // ---- graph.cpp: the door ------------------------------------------
        // A graph made from records given in any order, built kind by kind into a scratch value and asked
        // the one rule as it goes, then assigned onto `graph` - its state kept, so an alias and an
        // event's name from before stay alive - or nothing touched. Where it is refused: the kind, the
        // record's place in the span as given (graph_read maps it to a line), and why; `none` built.
        struct _refusal_at_t
        {
            element_t element;
            uint32_t index;
            _refusal_t refusal;
        };
        _refusal_at_t _graph_restore(const graph_records_t &records, graph_t *graph);
        const char *_element_words(element_t element); // "node", "port", "joint", "wire"

        // ---- document.cpp: the .pdoc form, one client of the door ----------------------------
        // A record's rows as read, a kind each in the file's order, and beside each kind the line every
        // row stood on - what a refusal of the door, which names a row by its place in its kind, is said
        // with (_form_line). graph_read is these rows handed to the door; the cases hand them to
        // graph_restore too, so that the form's refusals and the door's are one table.
        struct _form_rows_t
        {
            const document::record_t *record;
            allocator_t *allocator;
            uint64_t next;
            list_t<node_description_t> nodes;
            list_t<port_description_t> ports;
            list_t<joint_description_t> joints;
            list_t<wire_description_t> wires;
            list_t<uint32_t> lines[4]; // by kind: node, port, joint, wire
            list_t<string_t> texts;    // the names as read - each freed by its exact length + 1 - given back once the graph has interned them
        };
        // False, said with its line through error(), for a key or a word unknown and a `next` missing or
        // 0; the caller gives `rows` back with _form_rows_free either way.
        bool _form_read_rows(const document::record_t &record, allocator_t *allocator, _form_rows_t *rows);
        graph_records_t _form_records(const _form_rows_t &rows); // spans into the rows
        uint32_t _form_line(const _form_rows_t &rows, const _refusal_at_t &at);
        void _form_rows_free(_form_rows_t *rows);

        // ---- copies.cpp --------------------------------------------------------------------
        void _graph_assign(graph_t *to, const _graph_t *from); // `to`'s records, counter and selection made `from`'s, its names re-interned

        // ---- vpsc.cpp ----------------------------------------------------------------------
        // **The positions that move each variable least from where it wants to be**, weighted
        // squares, with every constraint `right >= left + gap` held - Dwyer, Marriott and Stuckey's
        // VPSC (satisfy, then refine by the Lagrange multipliers), what the router's nudging solves
        // per axis and the separation (6b) per axis. Every choice is by index, so the caller orders
        // its variables and constraints by geometry and the answer follows the geometry alone.
        // False where the constraints hold a cycle or are not met at the end; `positions` is then
        // whatever the solve reached. **Where a variable is answered**: one that ended in a block of its
        // own - held by no constraint - at its `desired`, to the bit; a fixed one where its block stands
        // it - its `desired` up to the reference's rounding where the fixed ones in its block agree, and
        // elsewhere where they clash, which is how a caller learns that they do (the router's walls).
        struct _vpsc_variable_t
        {
            float64_t desired;
            float64_t weight; // > 0; INFINITY: fixed - solved at a great weight, its block stood where its first one says
        };
        struct _vpsc_constraint_t
        {
            uint32_t left, right;
            float64_t gap;
        };
        // `splits_made`, where asked, has each split's constraint pushed onto it in the order refine made them: the cases'.
        // **False also when a room was refused**, `positions` then unwritten: `refused`, where asked,
        // tells the two apart for a caller with no latch of its own.
        bool _vpsc_solve(allocator_t *allocator, const _vpsc_variable_t *variables, uint32_t variable_count, const _vpsc_constraint_t *constraints, uint32_t constraint_count, float64_t *positions,
                         list_t<uint32_t> *splits_made = nullptr, bool *refused = nullptr);

        // ---- separation.cpp ----------------------------------------------------------------
        // One pass of one level as it was solved, for the cases' brute force: its variables - the
        // corner's wall first where there is one, then the boxes in the pass's order - the constraints
        // it generated, what each variable was answered (its desired place where there was nothing to
        // solve) and each variable's box, _SEPARATION_WALL the wall's.
        constexpr uint32_t _SEPARATION_WALL = 0xffffffffu;
        struct _separation_pass_t
        {
            list_t<_vpsc_variable_t> variables;
            list_t<_vpsc_constraint_t> constraints;
            list_t<float64_t> solved;
            list_t<uint32_t> box;
        };
        struct _separation_trace_t
        {
            _separation_pass_t across, down;
        };
        void _separate_traced(const separation_box_t *boxes, uint32_t count, const separation_options_t &options, const separation_corner_t *corner, allocator_t *allocator,
                              separation_place_t *out, _separation_trace_t *trace); // separate(), its passes written down
        void _separation_trace_free(_separation_trace_t *trace);
        uint64_t _separation_key(float64_t value);                                                                     // a place as a key whose unsigned order is its order, -0.0 +0.0's: what the passes' orders are sorted by
        float64_t _separation_slack(const separation_box_t *boxes, uint32_t count, const separation_corner_t *corner); // what "met" is over a level: the solver's and the query's
        // What a graph's separation left as it was: the nodes trapped across and down at their level -
        // a node trapped down left where it stands - and the nodes fixed at their level, two of which
        // are never constrained. Each list on `out`'s allocator, the caller's to free.
        struct _separation_report_t
        {
            list_t<uint64_t> trapped_across;
            list_t<uint64_t> trapped_down;
            list_t<uint64_t> fixed;
        };
        bool _separation_plan_reported(const graph_t &graph, const node_t *held, uint32_t held_count, const separation_options_t &options, list_t<separation_move_t> *out,
                                       _separation_report_t *report);

        // ---- graph.cpp: place()'s mapping, and outlines.cpp ----------------------
        // place()'s one mapping, for a port and an outline alike: a point of the node as unturned, from
        // its footprint's corner, mirrored across the vertical axis and then turned clockwise a quarter
        // at a time over a box whose extents swap each turn - `width` and `height` the extents
        // unturned. `_map_back` is its inverse: a point of the node as drawn, from its corner, to the
        // node unturned.
        void _map_unturned(uint32_t turns, bool mirror, float64_t width, float64_t height, float64_t *u, float64_t *v);
        void _map_back(uint32_t turns, bool mirror, float64_t width, float64_t height, float64_t *u, float64_t *v);
        // Where a side's offset line first meets an outline coming in from that side, unturned, from
        // the corner of a `width` x `height` footprint: the side's own point for `none`, to the bit.
        route_point_t _outline_meet(outline_t outline, float64_t width, float64_t height, side_t side, float64_t offset);

        // ---- router.cpp --------------------------------------------------------------------
        // A connector's route as its search left it, before nudging - what the cases count
        // nudging's crossings against. Null and 0 as routed().
        const route_point_t *_routed_raw(const router_t &router, uint64_t connector, uint32_t *count);

        // **A latch on a call's rooms**: an allocator passing everything to `backing` that remembers a
        // refusal. The router and the separation make every list, map and array of a call from `rooms`, so a refusal
        // anywhere - a push, a map's set, a sort's scratch - is seen at the call's next boundary without each site
        // being asked for it. A site still asks its own answer where going on would write or read past a block. The
        // latch is its own allocator's `user_data`, so it never moves while anything made from it lives: a router's is
        // in its state on the heap, a plan's on the plan's stack. No list handed to a caller is made from one.
        struct _latch_t
        {
            allocator_t rooms;
            allocator_t *backing;
            bool refused;
            bool channel_too_large; // ... and why: a channel past ROUTER_MAXIMUM_CHANNEL_ELEMENTS, said by router_statistics
            // **For the tests alone**: the pushes refused into a search's heap that already held an entry - the one place a
            // refused push once wrote past its block, sifting from where the entry never came. Nothing
            // in the library reads it; a refusal case asks it, through _router_search_refusals, to show it reached that
            // push. Kept across calls, given back with the state.
            uint64_t search_refusals;
        };
        void _latch_init(_latch_t *latch, allocator_t *backing);
        // A router's `search_refusals` (0 with no state): for the tests alone, as said there.
        uint64_t _router_search_refusals(const router_t &router);
    } // namespace diagram
} // namespace pyco
