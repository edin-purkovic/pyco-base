#pragma once
// pyco_base/src/ui/components/diagram/internal.h - what the diagram view's files share.
// Like every family under components/ it is built on the public core alone - pyco_base.h
// and the tool family's own shared header - and the value it edits is `diagram::graph_t`, public
// too. view.cpp is the canvas: the mapping, the origin, the pan and the zoom, the eased view, the
// requests, the ground and the overview, and begin_diagram / end_diagram round everything.
// nodes.cpp is a node: what is seen, begin_diagram_node with its frame, header and collapse, and
// the sizes written back. gestures.cpp is what the pointer does to the graph: the selection, the
// marquee, a move and its net group, a frame's resize and the membership every gesture ends in.
// keys.cpp is the keyboard: the chords, the clipboard, duplicate and a frame made round the
// selection.
//
// **Two lifetimes, two stores.** What a gesture holds and the view's own easing live in one
// `while_declared` entry under the canvas's id (_diagram_state_t) - written once a frame by
// begin_diagram, its pointer kept in the frame's pass so every later call writes the same copy,
// and given back by its release hook when the view stops being declared. What one frame declared
// - which nodes, at which detail - lives in the frame's own memory (_diagram_pass_t), and the
// frame after finds it through a `frame` entry: a frame's word to the frame after, no term of the
// settle, so a view at rest rests.

#include "../internal.h"
#include <math.h>
#include <string.h>

namespace pyco
{
    namespace ui
    {
        constexpr float64_t DIAGRAM_REACH_PIXELS = 1048576.0; // 2^20: how far from the view, in device pixels, the content runs - a float32 placed there errs by under an eighth of a pixel
        constexpr float32_t DIAGRAM_SELECTION_WIDTH = 2.0f;   // device pixels of a selected node's outline, and a lit frame's
        constexpr float32_t DIAGRAM_MARQUEE_WASH = 0.12f;     // of the marquee's paint, inside its hairline
        constexpr float32_t DIAGRAM_FRAME_WASH = 0.08f;       // a frame's ground, of the accent
        constexpr float32_t DIAGRAM_CHEVRON = 12.0f;          // points of the header's chevron, at the node's zoom

        // A resize's edges, as bits: a corner is two.
        constexpr uint32_t DIAGRAM_EDGE_LEFT = 1u << 0;
        constexpr uint32_t DIAGRAM_EDGE_RIGHT = 1u << 1;
        constexpr uint32_t DIAGRAM_EDGE_TOP = 1u << 2;
        constexpr uint32_t DIAGRAM_EDGE_BOTTOM = 1u << 3;
        constexpr uint32_t DIAGRAM_EDGE_COUNT = 8; // the four sides and the four corners

        // **Command**: the chords' modifier, and held while dragging it sets the grid and the guides aside.
        // A press with it toggles the selection all the same.
        constexpr uint32_t DIAGRAM_COMMAND = application::MODIFIER_COMMAND;
        constexpr float32_t DIAGRAM_GUIDE_TICK = 6.0f; // points of a gap mark's two ends, across its bar
        extern const uint32_t DIAGRAM_EDGES[DIAGRAM_EDGE_COUNT];

        enum class _diagram_gesture_t : uint32_t
        {
            none = 0,
            press,   // a press on a node or a frame's header that has not become a drag
            move,    // the selection dragged
            marquee, // a rectangle dragged out from the ground
            pan,     // the middle, or Space with the left
            resize,  // a frame's edge or corner
        };

        // A rectangle of the diagram, units.
        struct _diagram_box_t
        {
            float64_t left, top, right, bottom;
        };

        // What the view wrote back of a record, and the scale of the measure it wrote: the record
        // errs by a device pixel at that scale for as long as it holds what was written. A node's
        // footprint, or a port's offset along its side - one map, ids being one space.
        struct _diagram_written_t
        {
            float32_t width, height; // a node's
            float32_t offset;        // a port's
            float32_t scale;         // device pixels a unit
        };

        // **A shaped node's words as last measured**, by node: what they were measured from
        // - the words, the width the app held the node to, the outline and whether it stands sideways
        // (the room a held width leaves is theirs), the face, the size and the scale - and the rectangle
        // they take, upright in units. A frame at rest lays nothing out.
        struct _diagram_measured_t
        {
            uint64_t words;             // a hash of the title
            float32_t width;            // diagram_node_options_t::width, units; 0 none
            diagram::outline_t outline; // the record's
            bool sideways;              // turned a quarter or three
            uint64_t face;              // the face's handle
            float32_t size;             // points
            float32_t scale;            // device pixels a unit
            float64_t inner_width, inner_height;
        };

        struct _diagram_point_t // a point of the diagram, units
        {
            float64_t x, y;
        };

        // A wire's route as the last frame drew it: what the frame after's input hits and the doors
        // answer from - kept on the view's state (heap), rewritten by every frame's drawing.
        struct _diagram_route_t
        {
            uint64_t wire;
            uint64_t from, to;     // its ends' ids: what nets it by (diagram_overlaps)
            uint32_t first, count; // its points in the pass's `route_points`
            float64_t length;      // units
            _diagram_box_t bounds;
            // how it was drawn: its look resolved, whether that paint is the app's word - the
            // wire's or its kind's - and where its first point stands along its run, which way it runs along it
            diagram_wire_look_t look;
            bool said_paint;
            float64_t flow_from;
            float64_t flow_way;
            float64_t flow_first; // its pattern's first mark, a distance along it from its first point
            uint32_t flow_marks;  // ... and the marks it laid: none where it flows not or too small to see
            uint32_t flow_held;   // ... and those left out for reaching into a hop's span
        };

        struct _diagram_drawn_t // the routes the last frame drew (heap, behind the state's pointer)
        {
            list_t<_diagram_route_t> routes;
            list_t<_diagram_point_t> points;
            float32_t zoom; // the view they were drawn at
            // the router's obstacles they were drawn among (diagram_overlaps): the graph's
            // nodes that are no frames, by the records that frame drew - built again where the graph or
            // its version moved
            list_t<diagram::route_obstacle_t> obstacles;
            const diagram::graph_t *obstacles_graph;
            uint64_t obstacles_version;
            bool obstacles_refused; // their room was refused and that was said: none drawn among, asked again
        };

        // ---- the view's router ----------------------------------------------------------

        // **A routing on a worker** (decision 7, the thumbnails' pattern): a copy of the view's router
        // and of its input, routed by the job and handed back through `run_on_main`. Two owners, both
        // on the main thread at every write of the two flags: the landing frees it where the view let
        // go first, and the view takes it where it landed first.
        struct _diagram_job_t
        {
            allocator_t *allocator; // the ui context's, used on the worker
            jobs::context_t jobs;
            diagram::router_t router;
            list_t<diagram::route_obstacle_t> obstacles;
            list_t<diagram::route_connector_t> connectors;
            list_t<diagram::route_run_t> runs; // the runs the person drew, their spans in `run_points`
            list_t<diagram::route_point_t> run_points;
            diagram::router_options_t options;
            const diagram::graph_t *graph; // what it routed: the graph, its version,
            uint64_t version;              //
            uint64_t routings;             // ... and the view's count of routings as it began - taken only where the view routed nothing since
            bool landed;                   // handed back: the view takes it at its next routing
            bool abandoned;                // the view went first: the landing frees it
            bool refused;                  // its route() was refused a room: thrown away at the landing
        };

        // **The view's router** (heap, behind the state's pointer, given back by its release hook): the
        // routes it draws and what they were routed from, and a job in flight.
        struct _diagram_routing_t
        {
            diagram::router_t router;
            bool routed;                                 // it has routed: the graph, its version and the options it routed
            const diagram::graph_t *graph;               //
            uint64_t version;                            //
            diagram::router_options_t options;           //
            uint64_t routings;                           // routings made on the main thread or taken from a job
            _diagram_job_t *job;                         // in flight, or landed and not yet taken
            list_t<diagram::route_obstacle_t> obstacles; // the input, built where it routes
            list_t<diagram::route_connector_t> connectors;
            list_t<diagram::route_run_t> runs; // the runs the person drew, their spans in `run_points`
            list_t<diagram::route_point_t> run_points;
            bool refusal_said; // a routing refused its room, said - once until a routing lands
            // The router answered channel_too_large for `graph`, `version` and `options`: a channel past
            // ROUTER_MAXIMUM_CHANNEL_ELEMENTS, which asking again refuses again - so the wires are drawn unrouted, by
            // their own shapes, and the view asks again only when one of the three changes, never each frame.
            bool too_large;
            uint64_t asked;        // routings asked of the router - here, or handed to a worker: what a case counts a frame's re-ask by
            bool job_refusal_said; // a job refused its room, said - once until a job begins
        };

        // ---- the view's separation --------------------------------------------------------

        // **A node or a joint the separation moved, drawn on its way**: from where it
        // was drawn when the separation moved it to the record it moved it to, in diagram units over
        // DIAGRAM_VIEW_SECONDS times the motion scale - a frame's whole rectangle, a node's and a joint's
        // place. Its record moved by anything else ends it: the node stands at its record.
        struct _diagram_ease_t
        {
            float64_t from_x, from_y;
            float32_t from_width, from_height;
            float64_t to_x, to_y;
            float32_t to_width, to_height;
            float32_t elapsed; // stepped from the next begin on: the frame it is begun in takes nothing
        };

        // **A preview's plan on a worker**: the two arrays the plan over records
        // reads, copied on the main thread, planned over by the job and handed back through `run_on_main`.
        // Two owners, as the router's job: the landing frees it where the view let go first.
        struct _diagram_separation_job_t
        {
            allocator_t *allocator; // the ui context's, used on the worker
            jobs::context_t jobs;
            list_t<diagram::node_description_t> nodes;
            list_t<diagram::joint_description_t> joints;
            list_t<diagram::node_t> held;
            diagram::separation_options_t options;
            list_t<diagram::separation_move_t> plan; // the job's answer
            uint64_t gesture;                        // the gesture it was asked for: a landing from another is never drawn
            const diagram::graph_t *graph;           // ... and the graph and version it read,
            uint64_t version;                        //
            uint32_t asked;                          // ... with this many asked meanwhile among what it held
            bool landed;
            bool abandoned;
            bool refused; // its plan's room refused on the worker: thrown away at its landing, never drawn
        };

        // **The view's separation** (heap, behind the state's pointer, given back by its release hook).
        struct _diagram_separating_t
        {
            map_t<uint64_t, _diagram_ease_t> eases;
            // **a separation asked** - a paste's, an arrow's, an expand's, a field's, the door's:
            // the held nodes of every one asked since the last was made, made as one at rest or joined to
            // the separation a held gesture's end makes (decided at the build, S10)
            list_t<uint64_t> asked;
            bool wanted;                  // asked at all: the door may hold nothing
            list_t<diagram::edit_t> told; // a separation made in `placed` - an expand's first write - told by the next begin_diagram
            // **the expand's mark**: the nodes shut with no open footprint as the graph last
            // stood, and those opened since, separated where their open footprint is first written
            list_t<uint64_t> shut;
            const diagram::graph_t *shut_graph;
            uint64_t shut_version;
            bool shut_valid;
            list_t<uint64_t> expanded;
            // **the keyboard's node**: its footprint as the keyboard came into it
            uint64_t keyboard;
            float32_t keyboard_width, keyboard_height;
            // **the preview**: the plan of the move or resize held, for the gesture under way
            uint64_t gesture;  // its serial: one a held move or resize
            bool gesture_live; // a move or a resize is held, not put back
            bool planned;      // `plan` is this gesture's, made over `planned_version` with `planned_asked` asked
            uint64_t planned_version;
            uint32_t planned_asked;
            const diagram::graph_t *planned_graph;
            list_t<diagram::separation_move_t> plan;
            _diagram_separation_job_t *job; // in flight, or landed and not yet taken
            // **a separation's room refused**: said once - the frame marked, the next one asked for -
            // until a separation lands; `ask_refused` an ask or an expand's mark that could not be kept, said at the next begin
            bool refusal_said;
            bool ask_refused;
        };

        // **The gesture and the view's own easing** - the canvas's `while_declared` entry. Its
        // lists and its overview cache are heap, the context's, given back by the release hook;
        // at rest none of its bytes move.
        struct _diagram_state_t
        {
            _diagram_gesture_t gesture;
            uint64_t holder;                       // the item whose result the gesture is read from
            uint64_t grabbed;                      // the node a press, a move or a resize is of
            uint32_t edges;                        // a resize's DIAGRAM_EDGE_*
            uint64_t narrow;                       // a selected node pressed with nothing held: the selection narrowed to it at a release with no drag
            bool ground;                           // a plain press on the ground: the selection cleared at a release with no drag
            float64_t anchor_x, anchor_y;          // the press, diagram units
            float64_t place_x, place_y;            // the grabbed record's corner at the press
            float32_t place_width, place_height;   // ... and its size, a resize's
            float64_t moved_x, moved_y;            // what a move has applied so far
            uint32_t move_axis;                    // a move held to one axis - a wire's segment dragged across: 1 across, 2 down, 0 both
            bool segment;                          // ... that move a segment's: let go where it began, taken back whole
            vector2_t pan_pointer;                 // a pan: the pointer at its press, the canvas's points
            float64_t pan_x, pan_y;                // ... and the view's corner then
            bool additive, toggles;                // a marquee's Shift and Command
            bool over;                             // Escape ended it: the rest of the gesture does nothing
            list_t<uint64_t> before;               // the selection the gesture found
            uint64_t before_active;                //
            list_t<uint64_t> moving;               // what a move hands diagram::move
            bool roots_refusal_said;               // the moved roots' room refused, said - once until a call has room
            list_t<uint64_t> carried;              // ... and what that move takes along (diagram::carried), in id order: never a guide's candidate
            list_t<diagram::edit_t> group;         // the gesture's group, net
            map_t<uint64_t, uint32_t> group_index; // a record's place in it
            // the view's own easing: a fit, a reveal, a zoom to a point - the centre straight, the zoom geometric
            bool leg;
            float64_t from_x, from_y, to_x, to_y; // centres, diagram units
            float32_t from_zoom, to_zoom;
            float32_t elapsed;
            // a rename in place
            uint64_t renaming;
            bool rename_begins;
            bool rename_told;     // ended renamed: told by the next begin_diagram
            uint64_t rename_node; // ... of this node
            char rename_text[LIST_RENAME_CAPACITY];
            // the bounds of every node, by the graph's version
            uint64_t bounds_version;
            bool bounds_valid, bounds_any;
            _diagram_box_t bounds;
            // the overview's runs of cells, by the version and its own mapping
            uint64_t overview_version;
            _diagram_box_t overview_area; // the diagram it pictures
            vector2_t overview_size;      // points
            float32_t overview_scale;     //
            bool overview_valid;
            list_t<rectangle_t> overview_runs;              // the nodes', the overview's points
            list_t<rectangle_t> overview_frames;            // the frames'
            map_t<uint64_t, _diagram_written_t> *written;   // heap: the sizes and offsets the view wrote back, by node and by port
            map_t<uint64_t, _diagram_measured_t> *measured; // heap: a shaped node's words as last measured
            _diagram_drawn_t *drawn;                        // heap: the routes the last frame drew
            _diagram_routing_t *routing;                    // heap: the view's router
            _diagram_separating_t *separating;              // heap: the view's separation
            allocator_t *allocator;                         // the lists'
            // **the pen**: a drawing under way, from its first click to its last - what it starts at, the
            // points put down since, and the way the elbow to the pointer leads
            bool pen;
            uint64_t pen_start;                  // a port or a joint drawn from, 0 for a point: on `pen_wire` a junction, else a loose end
            uint64_t pen_wire;                   //
            list_t<_diagram_point_t> pen_points; // the start's point, then each put down
            uint32_t pen_lead;                   // 1 across first, 2 down first, 0 not yet off the last point
            bool pen_flipped;                    // `/`: the other way
        };

        // What one frame declared of one node, for the frame after's input and for this frame's
        // write-backs.
        struct _diagram_declared_t
        {
            uint64_t node;
            uint64_t item;   // the node's item (a frame's: its header's)
            uint64_t header; // the header's element
            uint64_t box;    // the node's box, whose rectangle is its footprint
            uint64_t chevron;
            bool frame;
            bool sized;                        // its rectangle is its footprint this frame: declared whole, or collapsed and shut
            bool gathered;                     // drawn as its header - at its header's detail, or collapsed and shut: its connected ports gathered
            uint32_t ports_first, ports_end;   // its ports in the pass's list, declared after it and over it
            bool easing;                       // drawn on its way to its record: its ports stand where it is drawn, and its record is not yet where it is
            bool symbol;                       // drawn as its figure: no header, no collapse - its whole footprint its header for a double click
            uint32_t labels_first, labels_end; // its labels in the pass's list, declared after it and under its ports
            // **A shaped node's footprint as it computed it**, units: what its record takes,
            // never its rectangle read back - a size worked out in units, held exact where the app holds a width
            bool shaped;
            float32_t shaped_width, shaped_height;
        };

        // ---- ports, wires, joints and markers -------------------------------------

        // **A port as this frame declared it** (frame memory, the pass): the user_data of its
        // anchor, which writes where it stood, and what the wires, the write-back and
        // the frame after's input read. A port of a node not declared has none: its point is
        // place() of the record.
        struct _diagram_pass_t;
        struct _diagram_port_t
        {
            const _diagram_pass_t *pass;
            uint64_t port, node;
            uint64_t item;                  // its item; 0 where it is gathered
            uint64_t node_box;              // its node's box element
            uint64_t header;                // ... and its header's
            uint64_t row;                   // the element a `row` port stands level with, 0 else
            diagram::side_t side;           // as drawn
            diagram::placement_t placement; //
            bool inside;                    // diagram_port_options_t::inside
            bool gathered;                  // its node is drawn as its header: it stands at its side's gather point
            bool held;                      // its node is declared whole and open, its rectangle its footprint: it stands where its record says, within the write-back's error
            uint32_t spaced, spaced_of;     // a `spaced` port: its place among its side's, in id order
            bool placed;                    // its anchor ran this frame: what follows is this frame's
            float64_t offset;               // along its side as unturned, units: what is written back
            _diagram_point_t at;            // its centre, units
            uint32_t kind;                  // its kind's index in the options' table, or UINT32_MAX for the look's
            bool pin;                       // a symbol's: drawn in `diagram.pin`, nothing at rest
        };

        // **A connecting drag's format and bytes**: what a port asked whether it takes the drag
        // reads. The process's own format (OWN_FORMAT_PREFIX) - no wildcard target takes it and no other application hands
        // it in - so a drag of a port's is taken by a port and by nothing else.
        inline constexpr application::format_name_t DIAGRAM_PORT_FORMAT = application::own_format("diagram");
        struct _diagram_payload_t
        {
            uint64_t graph;  // the graph's address: a drag is taken only by a view of the same graph
            uint64_t canvas; // the view it began in
            uint64_t port;   // the port it was dragged from
            uint64_t wire;   // a wire picked up by its end, 0 for a new connection
            uint32_t end;    // ... the end that moves: diagram::wire_end_t
        };

        struct _diagram_row_t // a `row` port named inside the node being declared: diagram_port
        {
            uint64_t port;
            uint64_t row;
            bool inside;
        };

        // **A part's label**: said inside its node (diagram_label) and declared after it, in
        // the content - the user_data of its anchor, which stands it beside its side as drawn, and what
        // the frame after's input and hit read. Frame memory: the anchor keeps the address.
        struct _diagram_label_t
        {
            const _diagram_pass_t *pass;
            uint64_t node;
            uint64_t node_box;    // its node's box: the footprint it stands beside
            const char *text;     // copied into the frame's memory as it is said
            const char *name;     // its box's id, and its key
            uint64_t key;         //
            diagram::side_t side; // of the node as unturned
            float32_t offset;     // along it, units
            float32_t gap;        // out from it as drawn, units
            source_t source;      //
            uint64_t item;        // declared: its item, which a press, a hover and a hit take as its node's
        };

        struct _diagram_joint_declared_t
        {
            uint64_t joint;
            uint64_t item;
            float64_t x, y; // its point, units: its mark's middle
            float32_t size; // its mark's side, units - a junction's half again
        };

        // A marker's anchor: at a point, or a distance along a wire's route this frame.
        struct _diagram_marker_t
        {
            const _diagram_pass_t *pass;
            float64_t x, y;
            uint64_t wire;
            float64_t along;
        };

        // **One frame of the view**, in the frame's own memory: what begin_diagram worked out and
        // every later call reads, and - found through the `frame` entry by the frame after - what
        // was declared.
        struct _diagram_pass_t
        {
            diagram_view_t *view;
            diagram::graph_t *graph;
            diagram_options_t options; // its defaults resolved
            _diagram_state_t *state;   // this frame's copy of the canvas's entry
            source_t source;
            // ids
            uint64_t outer_id, canvas_id, content_id, overview_id, cover_id;
            // the view laid out this frame
            float64_t x, y;
            float32_t zoom;
            float64_t origin_x, origin_y;
            float64_t content_width, content_height;
            vector2_t viewport; // the canvas's points
            float32_t points;   // begin_diagram's scope
            float32_t motion;   // the motion scale: at 0 the view's moves are where they go at once
            bool laid;          // a viewport is known: the nodes are declared
            bool lost;          // the view's state was refused its room: unlaid, its outer box closed by begin_diagram
            bool interactive;   // the view takes input at all
            bool edits;         // ... and changes the graph: not read-only, DIAGRAM_EDIT
            bool moves;         // ... DIAGRAM_MOVE, not read-only
            // what is seen, in the order to declare it
            uint64_t *seen;
            uint32_t seen_count;
            uint64_t forced[5]; // declared wherever they are: the node with the keyboard, the gesture's, the rename's, and the two whose ports the input acted on - a drop told, a connection picked up
            uint32_t forced_count;
            // what was declared
            _diagram_declared_t *declared;
            uint32_t declared_count;
            uint32_t declared_capacity;
            bool node_open; // between begin_diagram_node and end_diagram_node
            bool node_body; // ... with a body box open
            // what end_diagram draws over the nodes
            bool marquee;
            _diagram_box_t marquee_box;
            uint64_t *lit; // the frames a move would join
            uint32_t lit_count;
            bool cover;         // Space is armed: the cover that pans
            bool overview_held; // the overview held by the left: its area and its map stand as they were at the press
            // the ports, the routes, the joints and the kinds, this frame's
            list_t<_diagram_port_t *> ports;      // each its own allocation: an anchor keeps the address it was handed
            map_t<uint64_t, uint32_t> port_index; // a port's record by its id
            list_t<_diagram_row_t> rows;          // named by diagram_port inside the node being declared
            list_t<_diagram_label_t *> said;      // said by diagram_label inside the node being declared
            list_t<_diagram_label_t *> labels;    // declared, each its own allocation: an anchor keeps the address
            list_t<_diagram_joint_declared_t> joints;
            uint64_t node_box_open;  // the node being declared: its box, and its body - what a row is never
            uint64_t node_body_open; //
            bool node_labels;        // ... and whether its labels are drawn: not at its header's detail
            uint64_t hovered_wire;   // what this frame's input found the pointer over: drawn stronger
            uint64_t hovered_joint;  // ... and a joint: a bend drawn where it is under the pointer
            // the pen's preview this frame: the drawing's points, then the elbow to where a click would put
            // it down
            bool pen_previewed;
            _diagram_point_t pen_target;
            bool pen_free;   // Shift: a single segment to it, no elbow
            uint64_t pen_on; // the port under the pointer the drawing would end at: lit as a connection lights it
            // the guides a snapping gesture or the pen's drawing found this frame, drawn over the nodes
            list_t<diagram::guide_line_t> guide_lines;
            list_t<diagram::guide_gap_t> guide_gaps;
            diagram_kind_t *kinds; // the options' table, copied
            uint32_t kind_count;
            map_t<uint64_t, uint32_t> kind_of; // an interned kind's index in it, UINT32_MAX for none
            // a connecting drag of this view in flight, as this frame's declaration sees it
            bool connecting;
            uint64_t connect_from;                  // the port the drag holds the wire by: its other end, for a wire picked up
            uint64_t connect_wire;                  // a wire picked up, 0 a fresh one
            uint32_t connect_end;                   // the wire's end that moves: diagram::wire_end_t
            uint64_t connect_over;                  // the port a release now would end at, 0 none
            uint64_t dropped_port;                  // a port this frame's input read a drop on, and one whose connection it picked up: each
            uint64_t picked_port;                   // ... declared this frame, wherever its node is and however it is drawn
            uint32_t markers_open, markers_refused; // begin_diagram_marker's, until their ends
        };

        // ---- snapping.cpp ---------------------------------------------------------
        struct _diagram_move_target_t // where a held move's step puts the grabbed record's corner, axis by axis
        {
            float64_t now_x, now_y;  // where it stands
            float64_t x, y;          // where it lands, on an axis that lands
            bool landed_x, landed_y; // on a coordinate - the grid's, or a guide's - and not by a delta summed frame by frame
            bool guided_x, guided_y; // ... a guide's
        };
        void _diagram_guides_carry(_diagram_pass_t *pass);                                 // at a move's begin: what it takes along, which no guide snaps to
        void _diagram_grabbed_at(const _diagram_pass_t &pass, float64_t *x, float64_t *y); // the grabbed record's corner as it stands
        void _diagram_move_guides(_diagram_pass_t *pass, const _diagram_pass_t *before, float64_t raw_x, float64_t raw_y, _diagram_move_target_t *target);
        bool _diagram_resize_guide(_diagram_pass_t *pass, const _diagram_pass_t *before, diagram::axis_t axis, float64_t edge, float64_t from, float64_t to, float64_t *out);
        bool _diagram_pen_guide(_diagram_pass_t *pass, const _diagram_pass_t *before, _diagram_point_t pointer, bool drawn, bool *across, bool *down, _diagram_point_t *out);
        void _diagram_guides_draw(builder_t builder, const _diagram_pass_t &pass, render_buffer_t buffer); // over the nodes, in `diagram.guide`

        // ---- view.cpp -------------------------------------------------------------------------
        state_kind_t _diagram_state_kind(context_t owner);
        _diagram_box_t _diagram_bounds(_diagram_state_t *state, const diagram::graph_t &graph); // every node's footprint, by the graph's version; a box of nothing where none
        bool _diagram_box_empty(const _diagram_box_t &box);
        float64_t _diagram_snap(const _diagram_pass_t &pass, float64_t value);                            // to the grid, where the view snaps
        void _diagram_leg(_diagram_pass_t *pass, float64_t centre_x, float64_t centre_y, float32_t zoom); // an eased move of the view begun: from where it is
        float32_t _diagram_clamp_zoom(const _diagram_pass_t &pass, float32_t zoom);
        style_t _diagram_look(builder_t builder, const char *name, control_state_t state, const style_t &flat);                   // a named style over the flat look the tokens give: a skin says only what it changes
        _diagram_box_t _diagram_fit_box(const _diagram_pass_t &pass, bool selection);                                             // what a fit shows: everything, or the selection
        void _diagram_fit_to(_diagram_pass_t *pass, const _diagram_box_t &box);                                                   // a leg to it
        const _diagram_pass_t *_diagram_last_pass(builder_t builder, uint64_t canvas_id);                                         // the last frame's, through the `frame` entry: valid through this frame
        rectangle_t _diagram_on_pixels(const _diagram_pass_t &pass, float64_t x, float64_t y, float64_t width, float64_t height); // a rectangle of the diagram on the content's device pixels, as a box there is drawn

        // ---- nodes.cpp ------------------------------------------------------------------------
        void _diagram_cull(builder_t builder, _diagram_pass_t *pass, const _diagram_pass_t *before); // `seen`, in the order to declare it
        uint64_t _diagram_node_id(const _diagram_pass_t &pass, uint64_t node);                       // the node's box
        uint32_t _diagram_depth(const diagram::graph_t &graph, uint64_t node);                       // frames it stands in
        void _diagram_placed(void *user_data, builder_t builder, element_t element);                 // the content's: the ground, the sizes written back, the routing and the wires

        // ---- gestures.cpp ---------------------------------------------------------------------
        // What the pointer did since the frame before, read from the items it declared: the
        // selection, a marquee, a move, a resize, a click, a menu. `pointer` is in diagram units
        // through this frame's view, `valid` whether it is over the canvas.
        struct _diagram_pointer_t
        {
            float64_t x, y;   // diagram units, through this frame's view
            vector2_t canvas; // the canvas's points
            bool over;        // over the canvas
            uint32_t modifiers;
        };
        // The pointer through this frame's view, exact: what `pointer_x`, `pointer_y` say, and the point
        // `hovered` and `pressed` are told at and hit with - the app's diagram_hit_at of that point
        // being the same answer. A gesture works from `_diagram_pointer_t`'s, through what was drawn.
        _diagram_point_t _diagram_exact_pointer(const _diagram_pass_t &pass, const _diagram_pointer_t &pointer);
        void _diagram_gestures(builder_t builder, _diagram_pass_t *pass, const _diagram_pass_t *before, const item_t &canvas, const _diagram_pointer_t &pointer, diagram_event_t *event);
        void _diagram_group_add(_diagram_state_t *state, const diagram::edit_t *edits, uint32_t count); // folded in net: a record's first before, its last after
        void _diagram_group_reset(_diagram_state_t *state);
        void _diagram_commit(builder_t builder, _diagram_pass_t *pass, diagram_event_t *event);                                    // the gesture's group told under `committed`, after what the frame told, and let go
        void _diagram_tell(builder_t builder, const diagram::edit_t *edits, uint32_t count, diagram_event_t *event);               // a single edit, a group of its own: never through a gesture's
        void _diagram_tidy(_diagram_pass_t *pass, const diagram::edit_t *edits, uint32_t count, list_t<diagram::edit_t> *out);     // the joints a gesture's events changed, tidied
        void _diagram_cancel(builder_t builder, _diagram_pass_t *pass, diagram_event_t *event);                                    // Escape: the group undone whole - or, refused, committed as it stands
        void _diagram_select(_diagram_pass_t *pass, const uint64_t *ids, uint32_t count, uint64_t active, diagram_event_t *event); // the selection made exactly these
        // **Where a node's footprint goes at a gesture's end**: the innermost
        // frame that holds it whole - the deepest by membership, then the smallest, then the
        // newest - leaving out the node itself and every frame inside it. **Membership's one
        // implementation is a pure function over records** (decided at the build O): node records in
        // id order, the graph's own or a copy a decision plays on.
        uint64_t _diagram_innermost_over(const diagram::node_description_t *nodes, uint32_t count, uint64_t node, float64_t x, float64_t y, float32_t width, float32_t height);
        uint64_t _diagram_innermost(const diagram::graph_t &graph, uint64_t node, float64_t x, float64_t y, float32_t width, float32_t height); // over the graph's own records
        struct _diagram_records_t                                                                                                               // a copy of the graph's records a decision plays on, each list in id order
        {
            list_t<diagram::node_description_t> nodes;
            list_t<diagram::joint_description_t> joints;
        };
        struct _diagram_member_t // a node or a joint, and the frame a gesture's end puts it in
        {
            uint64_t id;
            uint64_t frame;
        };
        bool _diagram_records_copy(const diagram::graph_t &graph, allocator_t *allocator, _diagram_records_t *out); // false, said, both lists empty, when the room was refused
        // One step: each id's frame decided against the records as they stand, then every change applied
        // to them and appended to `out` in the order decided.
        void _diagram_membership_step(_diagram_records_t *records, const uint64_t *ids, uint32_t count, list_t<_diagram_member_t> *out);
        // **A gesture's decision**, played on `records`: a move's moved roots, one step; a resize's frame,
        // then the nodes it touches against the records as the frame's step left them. The release
        // applies it to the graph; the separation's preview applies it to its own copy and plans over it.
        // **Refused** - the moved roots' room - false with `out` as it was and no record changed: nothing is
        // decided this frame.
        bool _diagram_membership_of_gesture(const _diagram_pass_t &pass, _diagram_records_t *records, list_t<_diagram_member_t> *out);
        void _diagram_membership_apply(_diagram_pass_t *pass, const list_t<_diagram_member_t> &decided, list_t<diagram::edit_t> *events); // with set_frame, in its order
        void _diagram_membership(_diagram_pass_t *pass, const uint64_t *nodes, uint32_t count, list_t<diagram::edit_t> *events);          // one step over a copy, applied: an arrow's
        // The nodes moved whose frame did not move with them. **Whole or none**: its room for every one first
        // - refused, false with `out` as it was, said once until a call has room. A list short of a root lets a separation
        // move what the person holds, a membership skip a node, a frame round the selection leave one out: so on false its
        // caller does nothing it would have decided of them.
        bool _diagram_moved_roots(_diagram_state_t *state, const diagram::graph_t &graph, const uint64_t *moving, uint32_t count, list_t<uint64_t> *out);

        // ---- ports.cpp ---------------------------------------------------------------
        void _diagram_connecting(builder_t builder, _diagram_pass_t *pass, const _diagram_pass_t *before);                           // what the drag in flight is to this view: a connection of its graph's
        void _diagram_declare_ports(builder_t builder, _diagram_pass_t *pass, const _diagram_declared_t &declared, source_t source); // a node's ports, after it
        void _diagram_ports_input(builder_t builder, _diagram_pass_t *pass, const _diagram_pass_t *before, const _diagram_pointer_t &at, diagram_event_t *event);
        void _diagram_preview(builder_t builder, _diagram_pass_t *pass);                                                                // the wire under the hand, over the nodes
        void _diagram_ports_write_back(_diagram_pass_t *pass);                                                                          // the content's `placed`: a row or spaced port's offset
        bool _diagram_drawn_node(builder_t builder, const _diagram_pass_t &pass, uint64_t node_box, diagram::node_description_t *node); // its record with the footprint this frame laid out, units; false where it laid none

        // ---- pen.cpp --------------------------------------------------------
        // **The pen**, under `tool = wire`: what this frame's clicks and pointer did to the drawing under way - begun, put down,
        // ended and made as one group - and its keys: Backspace takes the last point back, `/` flips the elbow, Escape puts
        // the drawing down undrawn. True where a key was the pen's.
        void _diagram_pen(builder_t builder, _diagram_pass_t *pass, const _diagram_pass_t *before, const item_t &canvas, const _diagram_pointer_t &at, diagram_event_t *event);
        bool _diagram_pen_key(builder_t builder, _diagram_pass_t *pass, const key_event_t &key, diagram_event_t *event);
        void _diagram_pen_preview(builder_t builder, _diagram_pass_t *pass); // the drawing and its elbow, over the nodes

        // ---- labels.cpp --------------------------------------------------------------
        void _diagram_declare_labels(builder_t builder, _diagram_pass_t *pass, const _diagram_declared_t &declared); // a node's labels said inside it, after it and under its ports

        // ---- wires.cpp ---------------------------------------------------------------
        // **A wire's route, one function** for the drawing, the hit, the marquee, the preview, a
        // marker's place and the doors: a polyline in units between two ends, each a point and the
        // side it leaves by (automatic: a joint, or the preview's free end, which go with the flow).
        bool _diagram_end_point(const _diagram_pass_t &pass, uint64_t endpoint, _diagram_point_t *at, diagram::side_t *side);                                                                                    // a port where this frame placed it, gathered or not declared; a joint at its record
        void _diagram_route(const _diagram_pass_t &pass, _diagram_point_t from, diagram::side_t from_side, _diagram_point_t to, diagram::side_t to_side, diagram::shape_t shape, list_t<_diagram_point_t> *out); // appended
        bool _diagram_wire_route(const _diagram_pass_t &pass, uint64_t wire, list_t<_diagram_point_t> *out);
        bool _diagram_route_point(const _diagram_point_t *points, uint32_t count, float64_t along, _diagram_point_t *at);        // where a distance along a route stands, held to its ends
        bool _diagram_wire_at(const _diagram_drawn_t &drawn, float64_t x, float64_t y, float64_t tolerance, diagram_hit_t *hit); // the wire nearest a point within `tolerance` units, of the routes drawn
        const _diagram_route_t *_diagram_drawn_route(const _diagram_drawn_t &drawn, uint64_t wire);
        uint32_t _diagram_kind_index(_diagram_pass_t *pass, const char *kind); // the options' table's entry for an interned kind, UINT32_MAX for none
        diagram_wire_look_t _diagram_wire_resolved(builder_t builder, _diagram_pass_t *pass, uint32_t from_kind, uint32_t to_kind, const diagram_wire_look_t *own, const _diagram_point_t *route,
                                                   uint32_t count, bool *said_paint = nullptr);
        void _diagram_stroke_route(builder_t builder, _diagram_pass_t *pass, render_buffer_t buffer, const _diagram_point_t *route, uint32_t count, const diagram_wire_look_t &look, bool selected,
                                   bool hovered, bool to_port);
        void _diagram_wires_draw(builder_t builder, _diagram_pass_t *pass, render_buffer_t buffer); // the content's `placed`: every wire seen, drawn, its route kept on the state, and the router's marks over them
        void _diagram_declare_joints(builder_t builder, _diagram_pass_t *pass);                     // the joints in view, items under the nodes

        // ---- routing.cpp -------------------------------------------------------------
        diagram::router_options_t _diagram_router_options(const _diagram_pass_t &pass); // the view's: its flow and its grid, the rest the router's own
        // **The view routes at the first reader of a route** - a marker's anchor on a wire, or `placed`
        // after its write-backs - where the graph, its version or the options moved since it routed: on
        // the main thread, or past ROUTER_WORKER_CONNECTORS to search with no move held, on a worker.
        void _diagram_route_wires(builder_t builder, const _diagram_pass_t &pass);
        // The router's route for a wire, where the view routes it and it stands as its records say: the
        // switch on, an orthogonal wire, the view at or above the header's zoom, each end a joint or a
        // port whose node is not declared or declared whole and open, and a route of the router's whose
        // two ends are those records' places now. Appended to `out`; false where any of it fails.
        bool _diagram_routed_route(const _diagram_pass_t &pass, const diagram::wire_description_t &wire, list_t<_diagram_point_t> *out);
        void _diagram_routing_free(_diagram_routing_t *routing, allocator_t *allocator); // the state's release: a job in flight left to free itself
        // An end stands as its record says: a joint not on its way, a port whose node this frame did not declare, or
        // one it declared whole and open and at its record - where the router's route for it, or its run, is what is drawn.
        bool _diagram_end_held(const _diagram_pass_t &pass, uint64_t endpoint);

        // ---- separating.cpp ----------------------------------------------------------
        // **The view's separation**, `overlaps.nodes`: asked where an overlap is made, made at
        // declaration before anything is placed or routed - or, for an expand's first write, in
        // `placed` after the write-backs and before the routing - and never while a gesture of the view
        // is held; what it moved eased in diagram units, and the plan of a held move or resize
        // drawn as a preview, on a worker past DIAGRAM_SEPARATION_WORKER_NODES.
        diagram::separation_options_t _diagram_separation_options(builder_t builder, const _diagram_pass_t &pass);                                                    // the grid's margin, and the frame's header in units
        bool _diagram_gesture_held(const _diagram_pass_t &pass);                                                                                                      // a move, a resize, a press, a marquee, a pan, a connecting drag, the overview
        void _diagram_separation_begin(builder_t builder, _diagram_pass_t *pass, const _diagram_pass_t *before, diagram_event_t *event);                              // at begin: the eases stepped, what `placed` made told, the door taken, the keyboard's node
        bool _diagram_separation_ask(_diagram_pass_t *pass, const uint64_t *held, uint32_t count);                                                                    // made at rest, as one with every other asked; false where its room was refused (nothing of it asked)
        bool _diagram_separation_now(builder_t builder, _diagram_pass_t *pass, const uint64_t *held, uint32_t count, list_t<diagram::edit_t> *events);                // made: the edits appended, what it moved eased; false where a room was refused (no edit stands)
        void _diagram_separation_join(builder_t builder, _diagram_pass_t *pass, const uint64_t *held, uint32_t count, list_t<diagram::edit_t> *events);               // a held gesture's end: its own with every one asked meanwhile
        void _diagram_separation_settle(builder_t builder, _diagram_pass_t *pass, diagram_event_t *event);                                                            // at rest: what was asked, made as its own step
        void _diagram_separation_placed(builder_t builder, _diagram_pass_t *pass);                                                                                    // `placed`, after the write-backs: an expand's first write
        void _diagram_separation_preview(builder_t builder, _diagram_pass_t *pass);                                                                                   // end_diagram: the plan of a move or a resize held
        void _diagram_ease_events(builder_t builder, _diagram_pass_t *pass, const diagram::edit_t *edits, uint32_t count, const uint64_t *held, uint32_t held_count); // what they moved eased from where it is drawn to its record, but `held`: the separation's and the view's align and distribute
        void _diagram_separation_drop_eases(_diagram_pass_t *pass, const uint64_t *ids, uint32_t count);                                                              // held nodes never ease: at their record at once
        // Where a node or a joint is drawn this frame: on its way, or at its record. False for an id
        // that is neither; `width` and `height` a node's - a frame's eased - and 0 for a joint.
        bool _diagram_drawn_rect(const _diagram_pass_t &pass, uint64_t id, float64_t *x, float64_t *y, float32_t *width, float32_t *height);
        bool _diagram_easing(const _diagram_pass_t &pass, uint64_t id); // drawn on its way, not at its record
        // A record's place and size, in and out: where it is drawn where it is on its way - true then.
        bool _diagram_eased(const _diagram_pass_t &pass, uint64_t id, float64_t *x, float64_t *y, float32_t *width, float32_t *height);
        void _diagram_separation_scan(_diagram_pass_t *pass); // `placed`, before the write-backs: the nodes shut with no open footprint, and those opened since marked
        // The worker's hand-off, the main thread's side: the two arrays copied, the job begun. False where
        // the queue is full, nothing begun. Called by the preview; a case times it.
        bool _diagram_separation_hand_off(builder_t builder, _diagram_pass_t *pass, const _diagram_records_t &records, const diagram::node_t *held, uint32_t count);
        void _diagram_separating_free(_diagram_separating_t *separating, allocator_t *allocator); // the state's release: a job in flight left to free itself

        // ---- markers.cpp -------------------------------------------------------------
        // **What the diagram has at a point, as the frame `last` drew it - one function for `hovered`,
        // `pressed` and diagram_hit_at.** Topmost first, in the order that frame declared its own:
        // the nodes the later declared first, each under its ports; then the joints, under every
        // node; then on the ground a wire within `reach` units. A port and a joint by their marks, a
        // node by its footprint drawn, a frame by its header and - where it resized - its edges, its
        // body being ground. Of the diagram alone: what an item of the app's covers, a marker, it
        // does not know. `last` null is a view that drew nothing yet: the routes alone.
        bool _diagram_hit(builder_t builder, const _diagram_pass_t *last, const _diagram_drawn_t &drawn, float64_t x, float64_t y, float64_t reach, diagram_hit_t *hit);

        // ---- keys.cpp -------------------------------------------------------------------------
        uint32_t _diagram_chords(builder_t builder, const _diagram_pass_t &pass, bool canvas_focused, const chord_t **chords); // what the canvas declares this frame
        void _diagram_keys(builder_t builder, _diagram_pass_t *pass, const item_t &canvas, const _diagram_pointer_t &pointer, diagram_event_t *event);
        void _diagram_frame_round_selection(builder_t builder, _diagram_pass_t *pass, diagram_event_t *event);
        void _diagram_nudge(builder_t builder, _diagram_pass_t *pass, float64_t dx, float64_t dy, diagram_event_t *event); // the selection moved, a move let go, told
        // **The overview's grid**: cells of DIAGRAM_OVERVIEW_CELL device pixels over an overview `size`
        // points across at `points` device pixels a point, a side held to SOFTWARE_SURFACE_MAXIMUM / DIAGRAM_OVERVIEW_CELL
        // cells - past it the cell is enlarged so the grid still holds the whole area, coarser rather than cut - so at
        // most 5,461 by 5,461 cells, 29,822,521, the product in 64 bits. False for a scale that is no number: no overview.
        // What the overview builds on, and what a case reads the bound back from.
        bool _diagram_overview_grid(vector2_t size, float32_t points, float64_t *cell, uint32_t *columns, uint32_t *rows);
    } // namespace ui
} // namespace pyco
