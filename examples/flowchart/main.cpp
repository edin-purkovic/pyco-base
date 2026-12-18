// flowchart: an order through a shop as a flowchart - the diagram view's third consumer. The diagram
// view (ui::begin_diagram) over a diagram::graph_t the app owns, every node a **shaped node**: drawn as its
// ISO 5807 outline round its words (diagram::outline_t), the app holding each kind's width so a column
// stands straight and long words wrap. **The wires are the router's**: right-angled, routed round the
// shapes with a hop where two cross and an arrow at each `to` end; a decision's branches are "Yes" and
// "No", words the app keeps by wire and draws as markers a short way along from the decision. Add here
// from the ground's menu, a double click or a wire let go over nothing (which comes connected); a double
// click on a shape renames it in place; a shape's menu changes its outline, a wire's sets its branch -
// each one step of one history beside the view's own groups. **"Trace from Start"** on a shape's menu (the
// view's `wire_look`): the fewest wires from a start - a terminator with no way in - to
// the shape, across a connector pair, in the accent with its arrows flowing forward; "Clear trace" puts
// the look back. The look is a style file in the theme's tokens (assets/flowchart.pdoc), so the flowchart
// follows every preset.
//
//   flowchart                                the order: placed, read, checked, paid with three tries, filed, shipped
//   flowchart --software                     the ui's software backend (always, in the nographics build)
//   flowchart --theme <name>                 the chrome's preset under the look: default, dark, light (the
//                                            default), one_dark, tiniri_dark, tiniri_light
//   flowchart --width <w> --height <h>       the window, in points
//   flowchart --inspect                      the inspector over it
//   flowchart --screenshot out.png --frames N  render N frames, save the backbuffer, quit
//   flowchart --track-memory --close-after N every allocation through a tracking allocator; exit 1 on a leak
//   flowchart --selftest                     the gestures through real SDL events on a hidden window, the
//                                            routes against a router of the app's own; exit 0 on pass
//   flowchart --rest                         left alone on a hidden window until it asks for nothing; exit 1
//                                            if it does not
//   flowchart --benchmark [--nodes 1000] [--frames 300] [--warmup 30]
//                                            a thousand shapes: a full routing and a drag's step, headless,
//                                            then the frames at three views on a hidden window; printed
//
// Everything a screenshot shows comes from constants and nothing reads the clock. A tool on
// `application::run`, at rest until there is a reason to draw.

#include "pyco_base.h"
#include "pyco_sdl.h" // --selftest and --benchmark push real mouse and key events: SDL -> application -> the ui's hook -> the resolve

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

using namespace pyco;

// ---- the shapes ----------------------------------------------------------------------------------

constexpr float32_t GRID = 20.0f;                       // diagram units: what a move snaps to, and the router's grid
constexpr diagram::flow_t FLOW = diagram::flow_t::down; // the chart runs down: an automatic port's side, the view's, the router's and every edit's that keeps a run square
constexpr uint32_t TITLE_CAPACITY = 128;                // a shape's words, as the rename field holds them
constexpr float32_t TRACE_SPEED = 40.0f;                // units a second the traced path's arrows move forward
constexpr uint32_t PORT_NAME_CAPACITY = 16;             // a port's name in the clipboard's bytes
constexpr float64_t BRANCH_ALONG = 12.0;                // units along a wire from its decision where its branch's words stand
static constexpr application::format_name_t CLIPBOARD_FORMAT = application::own_format("flowchart");

constexpr uint32_t COMMAND = application::MODIFIER_COMMAND; // the platform's own: Command on macOS, Control elsewhere

// A kind of shape: its outline, its name in ISO 5807, a new one's words, and the width the app holds it to
// - the words wrap in what the outline leaves of it, and the shape grows down round them.
struct outline_shape_t
{
    diagram::outline_t outline;
    const char *name;
    const char *title;
    float32_t width;
};

constexpr uint32_t OUTLINE_COUNT = 10;
static const outline_shape_t OUTLINES[OUTLINE_COUNT] = {
    {diagram::outline_t::rectangle, "Process", "Process", 170.0f},
    {diagram::outline_t::rounded, "Alternate process", "Alternate process", 170.0f},
    {diagram::outline_t::pill, "Terminator", "Start", 140.0f},
    {diagram::outline_t::diamond, "Decision", "Decide?", 200.0f},
    {diagram::outline_t::parallelogram, "Data", "Data", 190.0f},
    {diagram::outline_t::hexagon, "Preparation", "Prepare", 180.0f},
    {diagram::outline_t::document, "Document", "Document", 170.0f},
    {diagram::outline_t::cylinder, "Stored data", "Stored data", 150.0f},
    {diagram::outline_t::subroutine, "Predefined process", "Predefined process", 170.0f},
    {diagram::outline_t::ellipse, "Connector", "A", 60.0f},
};

static const outline_shape_t &_outline_shape(diagram::outline_t outline)
{
    for (uint32_t index = 0; index < OUTLINE_COUNT; index++)
    {
        if (OUTLINES[index].outline == outline)
        {
            return OUTLINES[index];
        }
    }
    return OUTLINES[0];
}

// A shape's ports: its way in on its top, its way out on its bottom, and a decision's two more on its sides
// - each the middle of its side, which on an outline is where that side's middle line meets it.
constexpr uint32_t PORT_IN = 1u;
constexpr uint32_t PORT_OUT = 2u;
constexpr uint32_t PORT_SIDES = 4u;
constexpr uint32_t PORTS_ALL = PORT_IN | PORT_OUT;

enum class branch_t : uint32_t // the words on a decision's way out, the app's, kept by wire
{
    none = 0,
    yes,
    no,
};
static const char *const BRANCH_WORDS[3] = {"", "Yes", "No"};

static const char *const PRESET_LABELS[] = {"Default", "Dark", "Light", "One Dark", "Tiniri", "Tiniri Light"};
static const char *const THEME_NAMES[] = {"default", "dark", "light", "one_dark", "tiniri_dark", "tiniri_light"};

// What the app keeps of a shape, by its node's id: its words - kept when the shape goes, so an undo that
// brings it back finds them.
struct shape_record_t
{
    uint64_t id;
    char title[TITLE_CAPACITY];
};

// One step of the history: a group of the graph's events - the view's under `committed`, or the app's own -
// or a shape's words, or a wire's branch, each before and after.
enum class history_kind_t : uint32_t
{
    graph = 0,
    title,
    branch,
};
struct history_entry_t
{
    history_kind_t kind;
    list_t<diagram::edit_t> edits;
    uint64_t id; // the node a title is of, the wire a branch is of
    char title_before[TITLE_CAPACITY];
    char title_after[TITLE_CAPACITY];
    branch_t branch_before, branch_after;
};

// How the walk from the starts reached a shape: the shape it came from and the wire it came by - 0
// and 0 for a start, the connector and 0 for a connector's pair.
struct reach_t
{
    uint64_t from;
    uint64_t wire;
};

struct selftest_t;
struct benchmark_t;

struct app_t
{
    allocator_t *allocator; // everything the example owns, so --track-memory sees it
    application::window_t window;
    ui::context_t panel;
    jobs::context_t jobs; // the view's router routes on it where a routing is too large for a frame
#if !defined(PYCO_NO_GRAPHICS)
    graphics::context_t gpu;
#endif
    diagram::graph_t graph;
    ui::diagram_view_t view;
    list_t<shape_record_t> shapes;
    map_t<uint64_t, uint32_t> shape_index;
    map_t<uint64_t, uint32_t> branches; // a wire's branch_t, by its id; none is no entry
    list_t<history_entry_t> undo_stack;
    list_t<history_entry_t> redo_stack;
    bool snap, overview;
    bool guides; // a drag lines up with what it comes near
    ui::theme_preset_t preset;
    float32_t points_scale; // pixels per point, for the selftest's window points
    // the add menu: where it was asked, in units, and the port a wire was let go from, if any
    float64_t add_x, add_y;
    uint64_t add_from;
    // the menus: what each is about, as the menu was opened on it
    uint64_t menu_node;
    uint64_t menu_wire;
    uint64_t menu_outlines[OUTLINE_COUNT]; // each outline's row in the shape's menu, as this frame declared it
    uint64_t menu_branches[3];             // each branch's row in the wire's menu
    uint64_t menu_arrange[8];              // each alignment's row and each distribution's, in whichever menu offers them this frame
    uint64_t menu_trace[2];                // the shape menu's rows "Trace from Start" and "Clear trace"
    // **"Trace from Start"**: the fewest wires from a start to a shape, in the accent, flowing forward -
    // read by the view's `wire_look` as it draws, and walked again only where what it stands on moved
    uint64_t trace_target;            // the shape traced to; 0 none
    map_t<uint64_t, reach_t> reached; // every shape the walk from the starts reaches, and how
    uint64_t walked_version;          // ... the graph's version it was walked at, plus one: 0 never
    uint64_t walked_titles;           // ... and `titles` then
    uint64_t titles;                  // every change of a shape's words, counted: a connector pairs by its words
    uint64_t walks;                   // every walk, counted
    map_t<uint64_t, bool> traced;     // the path's wires, by id
    uint64_t traced_walk;             // ... the walk it was read from
    uint64_t traced_target;           // ... and the shape it was read to
    color_t trace_color;              // the accent, in this frame's theme
    char message[160];
    bool look_loaded;          // the look's file loaded whole
    ui::diagram_event_t event; // this frame's, for the selftest
    uint64_t view_box;         // the view's box id, as the frame declared it: what the selftest's reads are named under
    selftest_t *test;
    benchmark_t *benchmark;
};

static shape_record_t *_shape(app_t *app, uint64_t id)
{
    const uint32_t *index = map_get(&app->shape_index, id);
    return index ? &app->shapes.data[*index] : nullptr;
}

static const char *_title(const app_t &app, uint64_t id)
{
    const uint32_t *index = map_get(&app.shape_index, id);
    return index ? app.shapes.data[*index].title : "";
}

static void _set_title(app_t *app, uint64_t id, const char *title)
{
    shape_record_t *shape = _shape(app, id);
    if (!shape)
    {
        shape_record_t made = {};
        made.id = id;
        map_set(&app->shape_index, id, app->shapes.length);
        list_push(&app->shapes, made);
        shape = &app->shapes.data[app->shapes.length - 1];
    }
    snprintf(shape->title, sizeof(shape->title), "%s", title ? title : "");
    app->titles++;
}

static branch_t _branch(const app_t &app, uint64_t wire)
{
    const uint32_t *value = map_get(&app.branches, wire);
    return value ? (branch_t)*value : branch_t::none;
}

static void _set_branch(app_t *app, uint64_t wire, branch_t branch)
{
    if (branch == branch_t::none)
    {
        map_remove(&app->branches, wire);
    }
    else
    {
        map_set(&app->branches, wire, (uint32_t)branch);
    }
}

static float64_t _on_grid(float64_t value) { return floor(value / (float64_t)GRID + 0.5) * (float64_t)GRID; }

static void _add_port(app_t *app, diagram::node_t node, const char *name, diagram::side_t side, diagram::direction_t direction, list_t<diagram::edit_t> *edits)
{
    diagram::port_description_t port = {};
    port.node = node;
    port.name = name;
    port.side = side;
    port.placement = diagram::placement_t::spaced;
    port.direction = direction;
    port.capacity = diagram::capacity_t::any;
    diagram::add_port(&app->graph, port, edits);
}

// A shape of an outline with its corner at a point and its ports, every event into `edits`, the app's own
// group: held to its kind's width, its height a guess the view writes over once it has measured its words.
static diagram::node_t _add_shape(app_t *app, diagram::outline_t outline, const char *title, float64_t x, float64_t y, uint32_t ports, list_t<diagram::edit_t> *edits)
{
    diagram::node_description_t description = {};
    description.x = x;
    description.y = y;
    description.width = _outline_shape(outline).width;
    description.height = 40.0f;
    description.outline = outline;
    diagram::node_t node = diagram::add_node(&app->graph, description, edits);
    if (ports & PORT_IN)
    {
        _add_port(app, node, "in", diagram::side_t::top, diagram::direction_t::in, edits);
    }
    if (ports & PORT_OUT)
    {
        _add_port(app, node, "out", diagram::side_t::bottom, diagram::direction_t::out, edits);
    }
    if (ports & PORT_SIDES)
    {
        _add_port(app, node, "left", diagram::side_t::left, diagram::direction_t::out, edits);
        _add_port(app, node, "right", diagram::side_t::right, diagram::direction_t::out, edits);
    }
    _set_title(app, node.id, title);
    return node;
}

// A wire from a way out to a shape's way in: every wire's `to` end is an "in".
static diagram::wire_t _wire(app_t *app, diagram::node_t from, const char *from_port, diagram::node_t to, list_t<diagram::edit_t> *edits = nullptr)
{
    diagram::port_t out = diagram::port(app->graph, from, from_port);
    diagram::port_t in = diagram::port(app->graph, to, "in");
    return diagram::connect(&app->graph, diagram::endpoint(out), diagram::endpoint(in), diagram::shape_t::orthogonal, edits);
}

// ---- the history ---------------------------------------------------------------------------------

static void _stack_clear(list_t<history_entry_t> *stack)
{
    for (uint32_t index = 0; index < stack->length; index++)
    {
        list_free(&stack->data[index].edits);
    }
    stack->length = 0;
}

static void _push_entry(app_t *app, const history_entry_t &entry)
{
    list_push(&app->undo_stack, entry);
    _stack_clear(&app->redo_stack);
}

// A group of the graph's events - the view's under `committed`, or the app's own - as one step.
static void _record_graph(app_t *app, const diagram::edit_t *edits, uint32_t count)
{
    if (!count)
    {
        return;
    }
    history_entry_t entry = {};
    entry.kind = history_kind_t::graph;
    list_init(&entry.edits, app->allocator);
    for (uint32_t index = 0; index < count; index++)
    {
        list_push(&entry.edits, edits[index]);
    }
    _push_entry(app, entry);
}

// A shape's words renamed in place: the app's, before and after, one step.
static void _rename(app_t *app, uint64_t node, const char *title)
{
    const char *was = _title(*app, node);
    if (strcmp(was, title) == 0)
    {
        return;
    }
    history_entry_t entry = {};
    entry.kind = history_kind_t::title;
    entry.id = node;
    snprintf(entry.title_before, sizeof(entry.title_before), "%s", was);
    snprintf(entry.title_after, sizeof(entry.title_after), "%s", title);
    _set_title(app, node, title);
    _push_entry(app, entry);
}

// A wire's branch set from its menu: the app's, before and after, one step.
static void _branch_wire(app_t *app, uint64_t wire, branch_t branch)
{
    branch_t was = _branch(*app, wire);
    if (was == branch)
    {
        return;
    }
    history_entry_t entry = {};
    entry.kind = history_kind_t::branch;
    entry.id = wire;
    entry.branch_before = was;
    entry.branch_after = branch;
    _set_branch(app, wire, branch);
    _push_entry(app, entry);
    snprintf(app->message, sizeof(app->message), branch == branch_t::none ? "branch cleared" : "branch \"%s\"", BRANCH_WORDS[(uint32_t)branch]);
}

// One step back, or forward: the graph's group through the value's own undo and redo, or the app's words
// put to the other side.
static void _step(app_t *app, bool forward)
{
    list_t<history_entry_t> *from = forward ? &app->redo_stack : &app->undo_stack;
    list_t<history_entry_t> *to = forward ? &app->undo_stack : &app->redo_stack;
    if (!from->length)
    {
        return;
    }
    history_entry_t entry = from->data[from->length - 1];
    from->length--;
    switch (entry.kind)
    {
    case history_kind_t::graph:
    {
        bool done = forward ? diagram::redo(&app->graph, entry.edits.data, entry.edits.length) : diagram::undo(&app->graph, entry.edits.data, entry.edits.length);
        if (!done)
        {
            snprintf(app->message, sizeof(app->message), "%s refused: %s", forward ? "redo" : "undo", error());
        }
        break;
    }
    case history_kind_t::title:
        _set_title(app, entry.id, forward ? entry.title_after : entry.title_before);
        break;
    case history_kind_t::branch:
        _set_branch(app, entry.id, forward ? entry.branch_after : entry.branch_before);
        break;
    }
    list_push(to, entry);
}

// ---- the edits of the app's own ----------------------------------------------------------------------

// **A shape's outline changed from its menu**, one step: the outline, the width its kind is held to with
// its middle where it stood, and - turned into a decision - the two ways out on its sides it lacks.
static void _change_outline(app_t *app, uint64_t id, diagram::outline_t outline)
{
    diagram::node_t node = {id};
    diagram::node_description_t record = {};
    if (!diagram::describe(app->graph, node, &record) || record.outline == outline)
    {
        return;
    }
    list_t<diagram::edit_t> edits = {};
    list_init(&edits, allocator_temporary());
    if (!diagram::set_outline(&app->graph, node, outline, &edits))
    {
        snprintf(app->message, sizeof(app->message), "outline refused: %s", error());
        return;
    }
    float64_t shift = ((float64_t)record.width - (float64_t)_outline_shape(outline).width) * 0.5;
    if (shift != 0.0)
    {
        diagram::move(&app->graph, &id, 1, shift, 0.0, FLOW, &edits);
    }
    if (outline == diagram::outline_t::diamond && !diagram::port(app->graph, node, "left").id)
    {
        _add_port(app, node, "left", diagram::side_t::left, diagram::direction_t::out, &edits);
        _add_port(app, node, "right", diagram::side_t::right, diagram::direction_t::out, &edits);
    }
    _record_graph(app, edits.data, edits.length);
    snprintf(app->message, sizeof(app->message), "\"%s\" made a %s", _title(*app, id), _outline_shape(outline).name);
}

static void _delete_selection(app_t *app)
{
    uint32_t count = 0;
    const uint64_t *ids = diagram::selection(app->graph, &count);
    list_t<diagram::edit_t> edits = {};
    list_init(&edits, allocator_temporary());
    diagram::remove(&app->graph, ids, count, FLOW, &edits);
    _record_graph(app, edits.data, edits.length);
}

// ---- the clipboard: what the shapes copied mean --------------------------------------------------
// The view copies the shapes as the graph's .pdoc text and asks the app for its bytes beside it: each
// shape's id and words, and the branch of each wire it starts that the copy holds whole - by the port it
// leaves and the shape it goes to, whose way in is its "in". A paste and a duplicate hand them back with
// the ids they became, and the wires are found again by their two ends.

static void _write(list_t<uint8_t> *bytes, const void *data, size_t size)
{
    const uint8_t *from = (const uint8_t *)data;
    for (size_t index = 0; index < size; index++)
    {
        list_push(bytes, from[index]);
    }
}

static bool _copied(const uint64_t *nodes, uint32_t count, uint64_t id)
{
    for (uint32_t index = 0; index < count; index++)
    {
        if (nodes[index] == id)
        {
            return true;
        }
    }
    return false;
}

static bool _meaning(void *user_data, const uint64_t *nodes, uint32_t count, allocator_t *allocator, void **data, size_t *size)
{
    const app_t *app = (const app_t *)user_data;
    list_t<uint8_t> bytes = {};
    list_init(&bytes, allocator_temporary());
    for (uint32_t index = 0; index < count; index++)
    {
        char title[TITLE_CAPACITY] = {};
        snprintf(title, sizeof(title), "%s", _title(*app, nodes[index]));
        _write(&bytes, &nodes[index], sizeof(nodes[index]));
        _write(&bytes, title, sizeof(title));
        // the branches of the wires it starts that end at a shape copied with it
        list_t<diagram::port_t> ports = {};
        list_init(&ports, allocator_temporary());
        diagram::ports_of(app->graph, diagram::node_t{nodes[index]}, &ports);
        list_t<uint8_t> branches = {};
        list_init(&branches, allocator_temporary());
        uint32_t branch_count = 0;
        for (uint32_t port_index = 0; port_index < ports.length; port_index++)
        {
            diagram::port_description_t port = {};
            diagram::describe(app->graph, ports.data[port_index], &port);
            list_t<diagram::wire_t> wires = {};
            list_init(&wires, allocator_temporary());
            diagram::wires_of(app->graph, diagram::endpoint(ports.data[port_index]), &wires);
            for (uint32_t wire_index = 0; wire_index < wires.length; wire_index++)
            {
                diagram::wire_description_t wire = {};
                diagram::port_description_t to = {};
                branch_t branch = _branch(*app, wires.data[wire_index].id);
                if (branch == branch_t::none || !diagram::describe(app->graph, wires.data[wire_index], &wire) || wire.from.id != port.id ||
                    !diagram::describe(app->graph, diagram::port_t{wire.to.id}, &to) || !_copied(nodes, count, to.node.id))
                {
                    continue;
                }
                char name[PORT_NAME_CAPACITY] = {};
                snprintf(name, sizeof(name), "%s", port.name);
                uint32_t value = (uint32_t)branch;
                _write(&branches, name, sizeof(name));
                _write(&branches, &to.node.id, sizeof(to.node.id));
                _write(&branches, &value, sizeof(value));
                branch_count++;
            }
        }
        _write(&bytes, &branch_count, sizeof(branch_count));
        _write(&bytes, branches.data, branches.length);
    }
    if (!bytes.length)
    {
        return false;
    }
    *data = allocate(allocator, bytes.length, alignof(uint64_t));
    memcpy(*data, bytes.data, bytes.length);
    *size = bytes.length;
    return true;
}

static uint64_t _mapped(const ui::diagram_event_t &event, uint64_t old)
{
    for (uint32_t pair = 0; pair < event.map_count; pair++)
    {
        if (event.map[pair * 2] == old)
        {
            return event.map[pair * 2 + 1];
        }
    }
    return 0;
}

// A paste or a duplicate: each new shape given its old one's words, and each new wire its old one's branch.
static void _pasted(app_t *app, const ui::diagram_event_t &event)
{
    const uint8_t *cursor = (const uint8_t *)event.meaning;
    const uint8_t *end = cursor ? cursor + event.meaning_size : nullptr;
    constexpr size_t BRANCH_BYTES = PORT_NAME_CAPACITY + sizeof(uint64_t) + sizeof(uint32_t);
    while (cursor && cursor + sizeof(uint64_t) + TITLE_CAPACITY + sizeof(uint32_t) <= end)
    {
        uint64_t old = 0;
        char title[TITLE_CAPACITY] = {};
        uint32_t branch_count = 0;
        memcpy(&old, cursor, sizeof(old));
        cursor += sizeof(old);
        memcpy(title, cursor, sizeof(title));
        cursor += sizeof(title);
        memcpy(&branch_count, cursor, sizeof(branch_count));
        cursor += sizeof(branch_count);
        title[TITLE_CAPACITY - 1] = 0;
        if (cursor + BRANCH_BYTES * branch_count > end)
        {
            break;
        }
        uint64_t made = _mapped(event, old);
        if (made)
        {
            _set_title(app, made, title);
        }
        for (uint32_t index = 0; index < branch_count; index++)
        {
            char name[PORT_NAME_CAPACITY] = {};
            uint64_t to_old = 0;
            uint32_t value = 0;
            memcpy(name, cursor, sizeof(name));
            cursor += sizeof(name);
            memcpy(&to_old, cursor, sizeof(to_old));
            cursor += sizeof(to_old);
            memcpy(&value, cursor, sizeof(value));
            cursor += sizeof(value);
            name[PORT_NAME_CAPACITY - 1] = 0;
            uint64_t to_made = _mapped(event, to_old);
            if (!made || !to_made || value > (uint32_t)branch_t::no)
            {
                continue;
            }
            diagram::port_t from = diagram::port(app->graph, diagram::node_t{made}, name);
            diagram::port_t in = diagram::port(app->graph, diagram::node_t{to_made}, "in");
            list_t<diagram::wire_t> wires = {};
            list_init(&wires, allocator_temporary());
            diagram::wires_of(app->graph, diagram::endpoint(from), &wires);
            for (uint32_t wire_index = 0; wire_index < wires.length; wire_index++)
            {
                diagram::wire_description_t wire = {};
                if (diagram::describe(app->graph, wires.data[wire_index], &wire) && wire.to.id == in.id)
                {
                    _set_branch(app, wire.id, (branch_t)value);
                }
            }
        }
    }
}

// ---- the order -----------------------------------------------------------------------------------

struct placed_t
{
    diagram::outline_t outline;
    const char *title;
    float64_t middle_x; // the column it stands on: its middle
    float64_t y;        // its top
    uint32_t ports;
};
struct link_t
{
    uint32_t from;
    const char *from_port;
    uint32_t to; // its "in"
    branch_t branch;
};

constexpr float64_t MAIN = 300.0;  // the order's column
constexpr float64_t ASIDE = 640.0; // what a decision sends aside: a back order, the tries, a cancel
constexpr float64_t ON = 980.0;    // the next page, from its connector on

using diagram::outline_t;
// An order placed, its cart read and its stock checked - a back order where it is short, the customer told -
// then reserved and paid for, a declined card tried again at most three times before the order is
// cancelled; then the invoice written and the order stored, and on from connector A: picked, packed,
// shipped and tracked.
static const placed_t ORDER[] = {
    {outline_t::pill, "Order placed", MAIN, 0.0, PORT_OUT},                            // 0
    {outline_t::parallelogram, "Read the cart", MAIN, 120.0, PORTS_ALL},               // 1
    {outline_t::diamond, "In stock?", MAIN, 240.0, PORTS_ALL | PORT_SIDES},            // 2
    {outline_t::rectangle, "Reserve the items", MAIN, 560.0, PORTS_ALL},               // 3
    {outline_t::rectangle, "Take the payment", MAIN, 680.0, PORTS_ALL},                // 4
    {outline_t::diamond, "Paid?", MAIN, 800.0, PORTS_ALL | PORT_SIDES},                // 5
    {outline_t::document, "Write the invoice", MAIN, 940.0, PORTS_ALL},                // 6
    {outline_t::cylinder, "Store the order", MAIN, 1060.0, PORTS_ALL},                 // 7
    {outline_t::ellipse, "A", MAIN, 1220.0, PORT_IN},                                  // 8
    {outline_t::subroutine, "Back order the items", ASIDE, 340.0, PORTS_ALL},          // 9
    {outline_t::parallelogram, "Tell the customer", ASIDE, 460.0, PORTS_ALL},          // 10
    {outline_t::hexagon, "Count the tries", ASIDE, 920.0, PORTS_ALL},                  // 11
    {outline_t::diamond, "Under three tries?", ASIDE, 1040.0, PORTS_ALL | PORT_SIDES}, // 12
    {outline_t::rounded, "Cancel the order", ASIDE, 1220.0, PORTS_ALL},                // 13
    {outline_t::pill, "Cancelled", ASIDE, 1340.0, PORT_IN},                            // 14
    {outline_t::ellipse, "A", ON, 0.0, PORT_OUT},                                      // 15
    {outline_t::rounded, "Pick and pack", ON, 120.0, PORTS_ALL},                       // 16
    {outline_t::rectangle, "Ship the parcel", ON, 240.0, PORTS_ALL},                   // 17
    {outline_t::parallelogram, "Send the tracking number", ON, 360.0, PORTS_ALL},      // 18
    {outline_t::pill, "Delivered", ON, 480.0, PORT_IN},                                // 19
};
static const link_t ORDER_WIRES[] = {
    {0, "out", 1, branch_t::none},
    {1, "out", 2, branch_t::none},
    {2, "out", 3, branch_t::yes},
    {2, "right", 9, branch_t::no},
    {9, "out", 10, branch_t::none},
    {10, "out", 3, branch_t::none},
    {3, "out", 4, branch_t::none},
    {4, "out", 5, branch_t::none},
    {5, "out", 6, branch_t::yes},
    {5, "right", 11, branch_t::no},
    {11, "out", 12, branch_t::none},
    {12, "left", 4, branch_t::yes},
    {12, "out", 13, branch_t::no},
    {13, "out", 14, branch_t::none},
    {6, "out", 7, branch_t::none},
    {7, "out", 8, branch_t::none},
    {15, "out", 16, branch_t::none},
    {16, "out", 17, branch_t::none},
    {17, "out", 18, branch_t::none},
    {18, "out", 19, branch_t::none},
};
constexpr uint32_t ORDER_SHAPES = PYCO_COUNT_OF(ORDER);
constexpr uint32_t ORDER_WIRE_COUNT = PYCO_COUNT_OF(ORDER_WIRES);

static void _order(app_t *app)
{
    diagram::node_t made[ORDER_SHAPES] = {};
    for (uint32_t index = 0; index < ORDER_SHAPES; index++)
    {
        const placed_t &shape = ORDER[index];
        made[index] = _add_shape(app, shape.outline, shape.title, shape.middle_x - (float64_t)_outline_shape(shape.outline).width * 0.5, shape.y, shape.ports, nullptr);
    }
    for (uint32_t index = 0; index < ORDER_WIRE_COUNT; index++)
    {
        const link_t &link = ORDER_WIRES[index];
        diagram::wire_t wire = _wire(app, made[link.from], link.from_port, made[link.to]);
        _set_branch(app, wire.id, link.branch);
    }
    app->view = {}; // fitted once the view knows its room
}

// ---- "Trace from Start" ---------------------------------------------------------

// A shape's wires in and out over all its ports: a wire's `from` is its way out, its `to` its way in.
static void _ways(const app_t &app, uint64_t shape, uint32_t *in, uint32_t *out)
{
    *in = 0;
    *out = 0;
    list_t<diagram::port_t> ports = {};
    list_init(&ports, allocator_temporary());
    diagram::ports_of(app.graph, diagram::node_t{shape}, &ports);
    list_t<diagram::wire_t> wires = {};
    list_init(&wires, allocator_temporary());
    for (uint32_t port = 0; port < ports.length; port++)
    {
        wires.length = 0;
        diagram::wires_of(app.graph, diagram::endpoint(ports.data[port]), &wires);
        for (uint32_t index = 0; index < wires.length; index++)
        {
            diagram::wire_description_t wire = {};
            diagram::describe(app.graph, wires.data[index], &wire);
            *in += wire.to.id == ports.data[port].id ? 1u : 0u;
            *out += wire.from.id == ports.data[port].id ? 1u : 0u;
        }
    }
}

static void _reach(app_t *app, uint64_t shape, uint64_t from, uint64_t wire, list_t<uint64_t> *queue)
{
    map_set(&app->reached, shape, reach_t{from, wire});
    list_push(queue, shape);
}

// **A connector with a way in steps to its pairs**: each connector reading exactly its words with a
// way out, reached at no cost - no wire - and queued right behind it, so the path is still the fewest wires. A connector
// with no words pairs with nothing.
static void _pair(app_t *app, uint64_t connector, list_t<uint64_t> *queue)
{
    diagram::node_description_t record = {};
    const char *words = _title(*app, connector);
    if (!diagram::describe(app->graph, diagram::node_t{connector}, &record) || record.outline != diagram::outline_t::ellipse || !words[0])
    {
        return;
    }
    uint32_t in = 0;
    uint32_t out = 0;
    _ways(*app, connector, &in, &out);
    if (!in)
    {
        return;
    }
    uint32_t count = 0;
    const diagram::node_description_t *nodes = diagram::node_list(app->graph, &count);
    for (uint32_t index = 0; index < count; index++)
    {
        if (nodes[index].outline != diagram::outline_t::ellipse || map_has(&app->reached, nodes[index].id) || strcmp(_title(*app, nodes[index].id), words) != 0)
        {
            continue;
        }
        _ways(*app, nodes[index].id, &in, &out);
        if (out)
        {
            _reach(app, nodes[index].id, connector, 0, queue);
        }
    }
}

// **The walk from the starts**: breadth-first over the directed wires from every start at once,
// queued in id order - **a start a terminator by its role**, no wire in and at least one out, whatever its words. Every
// shape it reaches keeps the shape and the wire it came by, so a path is the fewest wires and a tie between equal ones is
// decided the same way every run. Walked again where the graph's version or a shape's words moved.
static void _walk(app_t *app)
{
    uint64_t version = diagram::version(app->graph) + 1;
    if (app->walked_version == version && app->walked_titles == app->titles)
    {
        return;
    }
    app->walked_version = version;
    app->walked_titles = app->titles;
    app->walks++;
    map_clear(&app->reached);
    list_t<uint64_t> queue = {};
    list_init(&queue, allocator_temporary());
    uint32_t count = 0;
    const diagram::node_description_t *nodes = diagram::node_list(app->graph, &count);
    for (uint32_t index = 0; index < count; index++)
    {
        uint32_t in = 0;
        uint32_t out = 0;
        if (nodes[index].outline != diagram::outline_t::pill)
        {
            continue;
        }
        _ways(*app, nodes[index].id, &in, &out);
        if (!in && out)
        {
            _reach(app, nodes[index].id, 0, 0, &queue);
        }
    }
    list_t<diagram::port_t> ports = {};
    list_init(&ports, allocator_temporary());
    list_t<diagram::wire_t> wires = {};
    list_init(&wires, allocator_temporary());
    for (uint32_t next = 0; next < queue.length; next++)
    {
        uint64_t shape = queue.data[next];
        ports.length = 0;
        diagram::ports_of(app->graph, diagram::node_t{shape}, &ports);
        for (uint32_t port = 0; port < ports.length; port++)
        {
            wires.length = 0;
            diagram::wires_of(app->graph, diagram::endpoint(ports.data[port]), &wires);
            for (uint32_t index = 0; index < wires.length; index++)
            {
                diagram::wire_description_t wire = {};
                diagram::port_description_t to = {};
                if (!diagram::describe(app->graph, wires.data[index], &wire) || wire.from.id != ports.data[port].id || !diagram::describe(app->graph, diagram::port_t{wire.to.id}, &to) ||
                    map_has(&app->reached, to.node.id))
                {
                    continue;
                }
                _reach(app, to.node.id, shape, wire.id, &queue);
                _pair(app, to.node.id, &queue);
            }
        }
    }
}

// The path the walk found to a shape, its wires appended to `out` from the shape back: false where no wire leads there -
// a shape no start reaches, and a start itself.
static bool _path_to(const app_t &app, uint64_t shape, list_t<uint64_t> *out)
{
    const reach_t *step = map_get(&app.reached, shape);
    while (step)
    {
        if (step->wire)
        {
            list_push(out, step->wire);
        }
        step = step->from ? map_get(&app.reached, step->from) : nullptr;
    }
    return out->length > 0;
}

// The traced path's wires, read again where the walk or the shape traced to moved; a shape gone takes its trace with it.
static void _read_trace(app_t *app)
{
    if (app->trace_target && diagram::element(app->graph, app->trace_target) == diagram::element_t::none)
    {
        app->trace_target = 0;
    }
    _walk(app);
    if (app->traced_walk == app->walks && app->traced_target == app->trace_target)
    {
        return;
    }
    app->traced_walk = app->walks;
    app->traced_target = app->trace_target;
    map_clear(&app->traced);
    list_t<uint64_t> path = {};
    list_init(&path, allocator_temporary());
    _path_to(*app, app->trace_target, &path);
    for (uint32_t index = 0; index < path.length; index++)
    {
        map_set(&app->traced, path.data[index], true);
    }
}

// **Each drawn wire's own look**, asked by the view as it draws: the traced path in the accent, its arrows flowing forward.
// What it reads is read again here, in the frame an edit lands.
static bool _wire_look(void *user_data, diagram::wire_t wire, ui::diagram_wire_look_t *out)
{
    app_t *app = (app_t *)user_data;
    _read_trace(app);
    if (!map_has(&app->traced, wire.id))
    {
        return false;
    }
    out->paint = ui::solid(app->trace_color);
    out->flow.speed = TRACE_SPEED;
    out->flow.pattern = ui::diagram_pattern_t::arrows;
    return true;
}

// ---- the window ----------------------------------------------------------------------------------

static uint32_t _builtin(const char *name)
{
    uint32_t index = 0;
    ui::icon_index(ui::builtin_icons(), name, &index);
    return index;
}

// **Align and distribute**: the view's commands on the selection, each one step of the history - the
// toolbar's Arrange and the shape's menu offer the same rows.
static const char *const ALIGN_LABELS[6] = {"Align left", "Align centres", "Align right", "Align tops", "Align middles", "Align bottoms"};
static const diagram::alignment_t ALIGNMENTS[6] = {diagram::alignment_t::left, diagram::alignment_t::center, diagram::alignment_t::right,
                                                   diagram::alignment_t::top, diagram::alignment_t::middle, diagram::alignment_t::bottom};

static void _arrange_rows(ui::builder_t frame, app_t *app)
{
    ui::menu_separator(frame, "Align");
    for (uint32_t index = 0; index < 6; index++)
    {
        bool chosen = ui::menu_item(frame, ALIGN_LABELS[index]);
        app->menu_arrange[index] = ui::element_id(frame, ui::last(frame));
        if (chosen)
        {
            ui::diagram_align(&app->view, ALIGNMENTS[index]);
        }
    }
    ui::menu_separator(frame, "Distribute");
    const char *const labels[2] = {"Distribute across", "Distribute down"};
    for (uint32_t index = 0; index < 2; index++)
    {
        bool chosen = ui::menu_item(frame, labels[index]);
        app->menu_arrange[6 + index] = ui::element_id(frame, ui::last(frame));
        if (chosen)
        {
            ui::diagram_distribute(&app->view, index ? diagram::axis_t::down : diagram::axis_t::across);
        }
    }
}

static void _toolbar(ui::builder_t frame, app_t *app)
{
    ui::begin_toolbar(frame);
    if (ui::toolbar_button(frame, {.label = "Fit", .show_label = true}))
    {
        ui::diagram_fit(&app->view, false);
    }
    ui::toolbar_separator(frame);
    if (ui::toolbar_button(frame, {.label = "Zoom out", .set = &ui::builtin_icons(), .icon = _builtin("minus")}))
    {
        ui::diagram_step_zoom(&app->view, -1);
    }
    ui::text(frame, ui::format(frame, "%.0f %%", (float64_t)app->view.zoom * 100.0), {.width = ui::fixed(52.0f), .align = pyco::text::align_t::center});
    if (ui::toolbar_button(frame, {.label = "Zoom in", .set = &ui::builtin_icons(), .icon = _builtin("plus")}))
    {
        ui::diagram_step_zoom(&app->view, 1);
    }
    ui::toolbar_separator(frame);
    if (ui::toolbar_button(frame, {.label = "Undo", .shortcut = "Cmd Z", .set = &ui::builtin_icons(), .icon = _builtin("arrow-back-up")}))
    {
        _step(app, false);
    }
    if (ui::toolbar_button(frame, {.label = "Redo", .shortcut = "Shift Cmd Z", .set = &ui::builtin_icons(), .icon = _builtin("arrow-forward-up")}))
    {
        _step(app, true);
    }
    if (ui::toolbar_button(frame, {.label = "Delete", .shortcut = "Delete", .set = &ui::builtin_icons(), .icon = _builtin("trash")}))
    {
        _delete_selection(app);
    }
    ui::toolbar_separator(frame);
    ui::toolbar_toggle(frame, {.label = "Snap", .show_label = true}, &app->snap);
    ui::toolbar_toggle(frame, {.label = "Guides", .show_label = true}, &app->guides);
    ui::toolbar_toggle(frame, {.label = "Overview", .show_label = true}, &app->overview);
    ui::toolbar_separator(frame);
    if (ui::toolbar_button(frame, {.label = "Arrange", .show_label = true}))
    {
        ui::open_popup(frame, "arrange");
    }
    ui::tooltip(frame, "Align or distribute the selected shapes");
    if (ui::begin_popup(frame, "arrange"))
    {
        _arrange_rows(frame, app);
        ui::end_popup(frame);
    }
    ui::end_toolbar(frame);
}

// The add menu, asked at a point of the flowchart - from the ground's menu, a double click there, or a wire
// let go over nothing, whose port the new shape comes connected to.
static void _ask_add(ui::builder_t frame, app_t *app, float64_t x, float64_t y, uint64_t from)
{
    app->add_x = x;
    app->add_y = y;
    app->add_from = from;
    ui::open_popup_at(frame, "add shape", ui::diagram_to_screen(app->view, x, y));
}

// Is a point the flowchart's ground - nothing the last frame drew there but wires? The view tells a
// connection let go over anything that took nothing; the add menu is offered on the ground alone.
static bool _on_ground(ui::builder_t frame, const app_t &app, float64_t x, float64_t y)
{
    ui::diagram_hit_t hit = {};
    return !ui::diagram_hit_at(frame, app.view, x, y, 0.0f, &hit) || hit.element == diagram::element_t::wire;
}

// A shape from the add menu, one step: its middle where it was asked - or, asked by a wire let go, **below
// the point and connected**: from a way out to its way in, its top's middle at the point; from a way in,
// above it, its way out at the point.
static void _add_from_menu(app_t *app, const outline_shape_t &kind)
{
    list_t<diagram::edit_t> edits = {};
    list_init(&edits, allocator_temporary());
    diagram::port_description_t from = {};
    bool connects = app->add_from && diagram::describe(app->graph, diagram::port_t{app->add_from}, &from);
    bool from_in = connects && from.direction == diagram::direction_t::in;
    uint32_t ports = PORTS_ALL | (kind.outline == diagram::outline_t::diamond ? PORT_SIDES : 0u);
    float64_t x = _on_grid(app->add_x - (float64_t)kind.width * 0.5);
    float64_t y = connects ? (from_in ? _on_grid(app->add_y - 80.0) : _on_grid(app->add_y)) : _on_grid(app->add_y - 20.0);
    diagram::node_t made = _add_shape(app, kind.outline, kind.title, x, y, ports, &edits);
    if (connects)
    {
        diagram::port_t near = diagram::port(app->graph, made, from_in ? "out" : "in");
        diagram::endpoint_t out = from_in ? diagram::endpoint(near) : diagram::endpoint_t{from.id};
        diagram::endpoint_t in = from_in ? diagram::endpoint_t{from.id} : diagram::endpoint(near);
        diagram::connect(&app->graph, out, in, diagram::shape_t::orthogonal, &edits);
    }
    _record_graph(app, edits.data, edits.length);
    diagram::clear_selection(&app->graph);
    diagram::select(&app->graph, &made.id, 1);
    diagram::set_active(&app->graph, made.id);
    snprintf(app->message, sizeof(app->message), "%s added", kind.name);
}

// **A decision's branch, by its wire**: the app's words a short way along from the decision, beside the
// wire - their box's lower left corner on it, so they stand right of a wire going down and over one going
// across. Declared after the shapes, a marker on a wire's place: it rides its wire in the frame a shape is
// dragged. Only for a wire whose decision is seen: the app culls its own markers.
static void _branch_markers(ui::builder_t frame, app_t *app, const map_t<uint64_t, uint32_t> &seen)
{
    ui::style_t words = ui::theme_style(app->panel, "flowchart.branch");
    for (uint32_t slot = 0; map_next(&app->branches, &slot); slot++)
    {
        uint64_t wire_id = app->branches.keys[slot];
        branch_t branch = (branch_t)app->branches.values[slot];
        diagram::wire_description_t wire = {};
        diagram::port_description_t from = {};
        if (branch == branch_t::none || !diagram::describe(app->graph, diagram::wire_t{wire_id}, &wire) || !diagram::describe(app->graph, diagram::port_t{wire.from.id}, &from) ||
            !map_get(&seen, from.node.id))
        {
            continue;
        }
        ui::diagram_marker_options_t marker = {};
        marker.box = {.id = "branch", .key = wire_id, .padding = ui::edges(4.0f, 1.0f)};
        marker.wire = {wire_id};
        marker.along = BRANCH_ALONG;
        marker.align_x = ui::alignment_t::start;
        marker.align_y = ui::alignment_t::end;
        ui::begin_diagram_marker(frame, &app->view, marker);
        ui::text(frame, BRANCH_WORDS[(uint32_t)branch], {.style = words});
        ui::end_diagram_marker(frame, &app->view);
    }
}

static void _selftest_read(ui::builder_t frame, app_t *app);

static void _diagram(ui::builder_t frame, app_t *app)
{
    const ui::theme_t &tokens = ui::theme(frame);
    app->trace_color = tokens.accent;
    ui::diagram_options_t options = {};
    options.flow = FLOW;
    options.interactions = ui::DIAGRAM_INTERACTIVE;
    options.ground = ui::diagram_ground_t::none;
    options.grid = GRID;
    options.snap = app->snap;
    options.guides = app->guides;
    options.overview = app->overview;
    options.wire_shape = diagram::shape_t::orthogonal;
    options.arrow = true;
    options.overlaps.wires = true;
    options.overlaps.nodes = true;
    options.hops = true;
    options.jobs = app->jobs;
    options.clipboard_format = CLIPBOARD_FORMAT.text;
    options.meaning = _meaning;
    options.wire_look = _wire_look;
    options.user_data = app;
    options.box = {.id = "flowchart", .width = ui::grow(), .height = ui::grow()};
    app->view_box = ui::id(frame, "flowchart");
    ui::diagram_event_t event = ui::begin_diagram(frame, &app->view, &app->graph, options);
    uint32_t count = 0;
    const uint64_t *seen = ui::diagram_seen(app->view, &count);
    map_t<uint64_t, uint32_t> shown = {};
    map_init(&shown, allocator_temporary());
    for (uint32_t index = 0; index < count; index++)
    {
        diagram::node_t node = {seen[index]};
        diagram::node_description_t record = {};
        if (!diagram::describe(app->graph, node, &record))
        {
            continue;
        }
        map_set(&shown, node.id, 1u);
        ui::diagram_node_options_t said = {.title = _title(*app, node.id), .width = _outline_shape(record.outline).width};
        if (record.outline == diagram::outline_t::diamond)
        {
            said.accent = ui::solid(tokens.warning); // a decision's color, the app's word
        }
        else if (record.outline == diagram::outline_t::pill)
        {
            said.accent = ui::solid(tokens.success); // a terminator's
        }
        if (ui::begin_diagram_node(frame, &app->view, node, said) != ui::diagram_detail_t::none)
        {
            ui::end_diagram_node(frame, &app->view);
        }
    }
    _branch_markers(frame, app, shown);
    ui::end_diagram(frame, &app->view);
    app->event = event;
    if (app->test)
    {
        _selftest_read(frame, app);
    }

    // what the view did, and what the app does with it
    if (event.committed)
    {
        _record_graph(app, event.edits, event.edit_count);
    }
    if (event.pasted)
    {
        _pasted(app, event);
    }
    if (event.renamed && event.node.id && event.name)
    {
        _rename(app, event.node.id, event.name);
    }
    if (event.activated && event.node.id)
    {
        ui::diagram_rename(&app->view, event.node); // a double click on a shape: its words in place
    }
    if (event.context_menu && event.wire.id)
    {
        app->menu_wire = event.wire.id;
        ui::open_popup_at(frame, "wire menu", ui::diagram_to_screen(app->view, event.x, event.y));
    }
    else if (event.context_menu && event.node.id)
    {
        app->menu_node = event.node.id;
        ui::open_popup_at(frame, "shape menu", ui::diagram_to_screen(app->view, event.x, event.y));
    }
    else if (event.context_menu)
    {
        _ask_add(frame, app, event.x, event.y, 0);
    }
    if (event.double_clicked)
    {
        _ask_add(frame, app, event.x, event.y, 0);
    }
    if (event.wire_dropped && _on_ground(frame, *app, event.x, event.y))
    {
        _ask_add(frame, app, event.x, event.y, event.dropped_from.id);
    }
    if (ui::begin_popup(frame, "add shape"))
    {
        ui::text_muted(frame, app->add_from ? "Add and connect" : "Add a shape");
        for (uint32_t kind = 0; kind < OUTLINE_COUNT; kind++)
        {
            if (ui::menu_item(frame, OUTLINES[kind].name))
            {
                _add_from_menu(app, OUTLINES[kind]);
            }
        }
        ui::end_popup(frame);
    }
    for (uint32_t kind = 0; kind < OUTLINE_COUNT; kind++)
    {
        app->menu_outlines[kind] = 0;
    }
    app->menu_trace[0] = 0;
    app->menu_trace[1] = 0;
    if (ui::begin_popup(frame, "shape menu"))
    {
        diagram::node_description_t record = {};
        diagram::describe(app->graph, diagram::node_t{app->menu_node}, &record);
        if (ui::menu_item(frame, "Rename", "Double click"))
        {
            ui::diagram_rename(&app->view, diagram::node_t{app->menu_node});
        }
        // **"Trace from Start"**: offered where a wire leads from a start to the shape
        _walk(app);
        list_t<uint64_t> path = {};
        list_init(&path, allocator_temporary());
        bool reachable = _path_to(*app, app->menu_node, &path);
        ui::begin_box(frame, {.id = "trace", .width = ui::grow(), .align_x = ui::alignment_t::stretch, .disabled = !reachable});
        bool trace = ui::menu_item(frame, "Trace from Start");
        app->menu_trace[0] = ui::element_id(frame, ui::last(frame));
        ui::end_box(frame);
        ui::begin_box(frame, {.id = "clear trace", .width = ui::grow(), .align_x = ui::alignment_t::stretch, .disabled = !app->trace_target});
        bool clear = ui::menu_item(frame, "Clear trace");
        app->menu_trace[1] = ui::element_id(frame, ui::last(frame));
        ui::end_box(frame);
        if (trace)
        {
            app->trace_target = app->menu_node;
        }
        if (clear)
        {
            app->trace_target = 0;
        }
        ui::menu_separator(frame, "Outline");
        for (uint32_t kind = 0; kind < OUTLINE_COUNT; kind++)
        {
            bool chosen = ui::menu_item(frame, OUTLINES[kind].name, nullptr, record.outline == OUTLINES[kind].outline);
            app->menu_outlines[kind] = ui::element_id(frame, ui::last(frame));
            if (chosen)
            {
                _change_outline(app, app->menu_node, OUTLINES[kind].outline);
            }
        }
        _arrange_rows(frame, app);
        ui::menu_separator(frame);
        if (ui::menu_item(frame, "Delete", "Delete"))
        {
            _delete_selection(app);
        }
        ui::end_popup(frame);
    }
    for (uint32_t branch = 0; branch < 3; branch++)
    {
        app->menu_branches[branch] = 0;
    }
    if (ui::begin_popup(frame, "wire menu"))
    {
        branch_t current = _branch(*app, app->menu_wire);
        ui::menu_separator(frame, "Branch");
        const branch_t order[3] = {branch_t::yes, branch_t::no, branch_t::none};
        for (uint32_t index = 0; index < 3; index++)
        {
            branch_t branch = order[index];
            bool chosen = ui::menu_item(frame, branch == branch_t::none ? "None" : BRANCH_WORDS[(uint32_t)branch], nullptr, current == branch);
            app->menu_branches[(uint32_t)branch] = ui::element_id(frame, ui::last(frame));
            if (chosen)
            {
                _branch_wire(app, app->menu_wire, branch);
            }
        }
        ui::menu_separator(frame);
        if (ui::menu_item(frame, "Delete", "Delete"))
        {
            _delete_selection(app);
        }
        ui::end_popup(frame);
    }
}

static void _statusbar(ui::builder_t frame, app_t *app)
{
    ui::begin_statusbar(frame);
    uint32_t nodes = 0;
    uint32_t wires = 0;
    diagram::node_list(app->graph, &nodes);
    diagram::wire_list(app->graph, &wires);
    uint32_t selected = 0;
    diagram::selection(app->graph, &selected);
    ui::statusbar_item(frame, ui::format(frame, "%u shapes, %u wires", nodes, wires), ui::statusbar_item_kind_t::accent);
    ui::statusbar_item(frame, ui::format(frame, "%u selected", selected));
    if (app->trace_target)
    {
        ui::statusbar_item(frame, ui::format(frame, "traced from a start: %u wire(s)", app->traced.length));
    }
    if (app->message[0])
    {
        ui::statusbar_separator(frame);
        ui::statusbar_item(frame, app->message);
    }
    ui::statusbar_right(frame);
    if (ui::statusbar_item(frame, PRESET_LABELS[(uint32_t)app->preset]))
    {
        ui::open_popup(frame, "theme");
    }
    ui::tooltip(frame, "The theme preset under the look");
    if (ui::begin_popup(frame, "theme"))
    {
        for (uint32_t index = 0; index < PYCO_COUNT_OF(PRESET_LABELS); index++)
        {
            if (ui::menu_item(frame, PRESET_LABELS[index], nullptr, index == (uint32_t)app->preset) && index != (uint32_t)app->preset)
            {
                app->preset = (ui::theme_preset_t)index;
                ui::set_theme(ui::context(frame), app->preset);
            }
        }
        ui::end_popup(frame);
    }
    ui::statusbar_separator(frame);
    ui::statusbar_item(frame, ui::backend(ui::context(frame)) == ui::backend_t::gpu ? "gpu" : "software");
    ui::end_statusbar(frame);
}

// Undo and redo are the app's, on an item round the whole window, so they reach it from wherever the
// keyboard is; the view's own chords - delete, copy, paste, duplicate - are the view's.
static const ui::chord_t UNDO = {application::key_t::z, COMMAND};
static const ui::chord_t REDO = {application::key_t::z, COMMAND | application::MODIFIER_SHIFT};
static const ui::chord_t APP_CHORDS[2] = {UNDO, REDO};

static void _declare(ui::builder_t frame, app_t *app)
{
    app->points_scale = ui::scale(frame);
    const ui::theme_t &tokens = ui::theme(frame);
    ui::item_t window = ui::begin_item(frame, {.id = "window", .width = ui::grow(), .height = ui::grow(), .style = {.fill = ui::solid(tokens.background)}}, {.keys = APP_CHORDS, .key_count = 2});
    if (ui::key(window, UNDO))
    {
        _step(app, false);
    }
    if (ui::key(window, REDO))
    {
        _step(app, true);
    }
    for (uint32_t row = 0; row < 8; row++)
    {
        app->menu_arrange[row] = 0;
    }
    _toolbar(frame, app);
    _diagram(frame, app);
    _statusbar(frame, app);
    ui::end_box(frame); // the window
}

// ---- the selftest ----------------------------------------------------------------------------------
// The gestures through the whole real chain: a pushed SDL event, application's translation, the ui's
// poll hook, the resolve. A press, each motion and the release go on frames of their own, and every
// motion carries its deltas. On the order as it opens: its routes checked against a router of the app's
// own, routed through the graph's door with the view's options - which the view routes the same, to the
// bit - and what the view drew read in the frame after it drew it (_selftest_read). **At one zoom, the
// order fitted**: a shaped node's height follows its words' measure at the zoom it is measured at, and a
// record written at one zoom stands within the size error of its footprint drawn at another - a port
// drawn from the one and placed from the other a device pixel or two apart, and a route a hair off - so
// every gesture is made where the order opened, which holds both to the bit.

struct point_t
{
    float64_t x, y;
    bool present;
};

constexpr uint32_t WIRE_POINTS = 5;                              // a watched wire's route read at its ends and between
constexpr uint32_t WATCH_WIRES = 32;                             // the order's wires and the one the gestures make
constexpr uint32_t WATCH_PORTS = 96;                             // the order's ports
constexpr uint32_t UNDO_BASE = 150;                              // the frame Command Z begins at
constexpr uint32_t UNDO_ROUNDS = 8;                              // ... and how many it has to empty the history in
constexpr uint32_t TRACE_BASE = UNDO_BASE + 4 * UNDO_ROUNDS + 7; // ... and "Trace from Start"
// the order's wires from its start, Order placed, to Delivered, as ORDER_WIRES lists them: down the column by its Yes
// branches into connector A, and from its pair down the next page
constexpr uint32_t TRACED_TO_DELIVERED[12] = {0, 1, 2, 6, 7, 8, 14, 15, 16, 17, 18, 19};
// Two lines in a process held to its width: a third would grow "Reserve the items" until its grown edge
// meets "Take the payment"'s, sealing that way in to the loop back from "Under three tries?" - the router's
// sealed port, left for the crossing minimiser.
static const char *const RENAMED = "Reserve and hold the items";

struct selftest_t
{
    uint32_t checks;
    uint32_t failures;
    uint32_t step;
    bool finished;
    vector2_t pointer; // where the pushed pointer is, window points
    diagram::router_t router;
    diagram::node_t shapes[ORDER_SHAPES];        // the order's, as ORDER lists them
    list_t<diagram::route_point_t> first_routes; // every wire's route as the order opened, one after another
    list_t<uint32_t> first_counts;               // ... each one's count of points, in id order
    // what the frame before drew, read in this one's declaration
    bool watching; // every watched wire's drawn route, and every watched port's mark
    uint32_t wire_count;
    uint64_t wires[WATCH_WIRES];
    float64_t lengths[WATCH_WIRES];
    point_t drawn[WATCH_WIRES][WIRE_POINTS];
    uint32_t port_count;
    uint64_t ports[WATCH_PORTS];
    point_t marks[WATCH_PORTS];
    uint32_t overlaps;
    bool ground_pressed; // a press of the left button told on nothing of the diagram's
    bool shape_pressed;  // ... or told on a shape
    uint64_t made_wire;  // the connection the gestures made
    point_t branch_corner, branch_on_wire;
    uint64_t menu_row_id; // the row of a menu the selftest aims at, and its middle, window points
    point_t menu_row;
    diagram::node_description_t before;      // a shape as it stood before a gesture
    diagram::node_description_t arranged[3]; // ... and three, before they are distributed
    point_t aim;                             // where a drag is aimed, a point of the diagram
    diagram::port_place_t out_before;
    uint32_t undo_presses;
    // "Trace from Start": the look the frame before drew each of the order's wires in
    bool looking;
    uint64_t order_wires[ORDER_WIRE_COUNT];
    ui::diagram_wire_look_t looks[ORDER_WIRE_COUNT];
    bool looks_drawn[ORDER_WIRE_COUNT];
};

static void _check(selftest_t *test, bool ok, const char *what)
{
    test->checks++;
    if (!ok)
    {
        test->failures++;
        log_error("flowchart selftest: %s", what);
    }
}

// A rectangle the frame recorded, window pixels, as a point of the diagram: its middle, or its lower left corner.
static point_t _units(const app_t &app, const ui::element_result_t &result, bool middle)
{
    point_t point = {};
    vector2_t at = {result.rectangle.x + (middle ? result.rectangle.width * 0.5f : 0.0f), result.rectangle.y + (middle ? result.rectangle.height * 0.5f : result.rectangle.height)};
    ui::diagram_from_screen(app.view, {at.x / app.points_scale, at.y / app.points_scale}, &point.x, &point.y);
    point.present = result.present;
    return point;
}

// The distance along a watched wire its point `index` is read at: its ends, a hair inside the far one, and between them.
static float64_t _watched_along(float64_t length, uint32_t index) { return (length - 1.0e-7) * (float64_t)index / (float64_t)(WIRE_POINTS - 1); }

static void _selftest_read(ui::builder_t frame, app_t *app)
{
    selftest_t *test = app->test;
    list_t<diagram::overlap_t> overlaps = {};
    list_init(&overlaps, allocator_temporary());
    ui::diagram_overlaps(frame, app->view, &overlaps);
    test->overlaps = overlaps.length;
    const ui::diagram_event_t &event = app->event;
    if (event.pressed_button == ui::POINTER_BUTTON_LEFT)
    {
        test->ground_pressed = test->ground_pressed || event.pressed.element == diagram::element_t::none;
        test->shape_pressed = test->shape_pressed || event.pressed.element == diagram::element_t::node;
    }
    // the view's names for what it declares in the canvas's content: a port's mark, a marker
    uint64_t content = ui::child_id(ui::child_id(app->view_box, "canvas"), "content");
    for (uint32_t wire = 0; wire < test->wire_count; wire++)
    {
        for (uint32_t index = 0; index < WIRE_POINTS; index++)
        {
            point_t *point = &test->drawn[wire][index];
            *point = {};
            if (test->watching)
            {
                point->present = ui::diagram_wire_point(frame, app->view, diagram::wire_t{test->wires[wire]}, _watched_along(test->lengths[wire], index), &point->x, &point->y);
            }
        }
    }
    for (uint32_t port = 0; port < test->port_count; port++)
    {
        test->marks[port] = test->watching ? _units(*app, ui::element_result(frame, ui::child_id(content, "port", test->ports[port])), true) : point_t{};
    }
    test->branch_corner = {};
    test->branch_on_wire = {};
    if (test->made_wire)
    {
        test->branch_corner = _units(*app, ui::element_result(frame, ui::child_id(content, "branch", test->made_wire)), false);
        test->branch_on_wire.present = ui::diagram_wire_point(frame, app->view, diagram::wire_t{test->made_wire}, BRANCH_ALONG, &test->branch_on_wire.x, &test->branch_on_wire.y);
    }
    for (uint32_t index = 0; index < ORDER_WIRE_COUNT; index++)
    {
        test->looks[index] = {};
        test->looks_drawn[index] = test->looking && ui::diagram_wire_drawn(frame, app->view, diagram::wire_t{test->order_wires[index]}, &test->looks[index]);
    }
    test->menu_row = {};
    if (test->menu_row_id)
    {
        ui::element_result_t row = ui::element_result(frame, test->menu_row_id);
        test->menu_row = {(row.rectangle.x + row.rectangle.width * 0.5f) / app->points_scale, (row.rectangle.y + row.rectangle.height * 0.5f) / app->points_scale, row.present};
    }
}

static SDL_WindowID _window_id(application::window_t window) { return SDL_GetWindowID(application::sdl_window(window)); }

static void _push_motion(application::window_t window, vector2_t *pointer, vector2_t to, bool held)
{
    SDL_Event event = {};
    event.type = SDL_EVENT_MOUSE_MOTION;
    event.motion.windowID = _window_id(window);
    event.motion.state = held ? SDL_BUTTON_LMASK : 0;
    event.motion.x = to.x;
    event.motion.y = to.y;
    event.motion.xrel = to.x - pointer->x;
    event.motion.yrel = to.y - pointer->y;
    SDL_PushEvent(&event);
    *pointer = to;
}

static void _push_button(application::window_t window, vector2_t pointer, bool down, uint8_t button = SDL_BUTTON_LEFT)
{
    SDL_Event event = {};
    event.type = down ? SDL_EVENT_MOUSE_BUTTON_DOWN : SDL_EVENT_MOUSE_BUTTON_UP;
    event.button.windowID = _window_id(window);
    event.button.button = button;
    event.button.down = down;
    event.button.clicks = 1;
    event.button.x = pointer.x;
    event.button.y = pointer.y;
    SDL_PushEvent(&event);
}

// A key with its modifiers. SDL_PushEvent queues the key event and nothing else, where SDL's keyboard
// layer also stamps the modifier on every later event - so both halves: the key events, and
// SDL_SetModState, that layer's public door.
static void _push_key(application::window_t window, SDL_Scancode scancode, SDL_Keycode key, SDL_Keymod modifiers, bool down)
{
    SDL_SetModState(down ? modifiers : SDL_KMOD_NONE);
    SDL_Event event = {};
    event.type = down ? SDL_EVENT_KEY_DOWN : SDL_EVENT_KEY_UP;
    event.key.windowID = _window_id(window);
    event.key.scancode = scancode;
    event.key.key = key;
    event.key.mod = modifiers;
    event.key.down = down;
    SDL_PushEvent(&event);
}

// Typed text, as the OS hands it over: a literal, alive until SDL has handed it on.
static void _push_text(application::window_t window, const char *text)
{
    SDL_Event event = {};
    event.type = SDL_EVENT_TEXT_INPUT;
    event.text.windowID = _window_id(window);
    event.text.text = text;
    SDL_PushEvent(&event);
}

#if defined(__APPLE__)
constexpr SDL_Keymod COMMAND_KEY = SDL_KMOD_LGUI;
#else
constexpr SDL_Keymod COMMAND_KEY = SDL_KMOD_LCTRL;
#endif

static vector2_t _at(const app_t &app, float64_t x, float64_t y) { return ui::diagram_to_screen(app.view, x, y); }

static diagram::node_description_t _record(const app_t &app, diagram::node_t node)
{
    diagram::node_description_t record = {};
    diagram::describe(app.graph, node, &record);
    return record;
}

static diagram::port_place_t _port_place(const app_t &app, diagram::node_t node, const char *name)
{
    diagram::port_place_t placed = {};
    diagram::place(app.graph, diagram::port(app.graph, node, name), diagram::flow_t::down, &placed);
    return placed;
}

static vector2_t _middle_of(const app_t &app, diagram::node_t node)
{
    diagram::node_description_t record = _record(app, node);
    return _at(app, record.x + record.width * 0.5, record.y + record.height * 0.5);
}

// The app's own router through the graph's door with the view's options: what the view routes, to the bit. On the
// default allocator a refused room is a failure of the run.
static void _route(app_t *app, selftest_t *test) { _check(test, diagram::route(&test->router, app->graph, {.flow = FLOW, .grid = GRID}), "the router was refused a room"); }

static float64_t _length(const diagram::route_point_t *points, uint32_t count)
{
    float64_t length = 0.0;
    for (uint32_t index = 0; index + 1 < count; index++)
    {
        length += fabs(points[index + 1].x - points[index].x) + fabs(points[index + 1].y - points[index].y); // right-angled: one of the two is 0
    }
    return length;
}

// The point a distance along a route.
static diagram::route_point_t _along(const diagram::route_point_t *points, uint32_t count, float64_t along)
{
    for (uint32_t index = 0; index + 1 < count; index++)
    {
        float64_t piece = fabs(points[index + 1].x - points[index].x) + fabs(points[index + 1].y - points[index].y);
        if (along <= piece && piece > 0.0)
        {
            float64_t share = along / piece;
            return {points[index].x + (points[index + 1].x - points[index].x) * share, points[index].y + (points[index + 1].y - points[index].y) * share};
        }
        along -= piece;
    }
    return count ? points[count - 1] : diagram::route_point_t{};
}

static bool _near(point_t point, float64_t x, float64_t y, float64_t bound) { return point.present && fabs(point.x - x) <= bound && fabs(point.y - y) <= bound; }

// A device pixel either side, in units: what a drawn point stands within of the value's.
static float64_t _pixel(const app_t &app) { return 1.0 / ((float64_t)app.view.zoom * (float64_t)app.points_scale) + 1.0e-3; }

// **A port on its shape's outline**: its place held a hair inside along its side's normal, and not a hair out.
static bool _on_outline(const app_t &app, diagram::port_t port)
{
    diagram::port_description_t description = {};
    diagram::port_place_t placed = {};
    if (!diagram::describe(app.graph, port, &description) || !diagram::place(app.graph, port, diagram::flow_t::down, &placed))
    {
        return false;
    }
    diagram::node_description_t record = _record(app, description.node);
    float64_t normal_x = placed.side == diagram::side_t::left ? -1.0 : (placed.side == diagram::side_t::right ? 1.0 : 0.0);
    float64_t normal_y = placed.side == diagram::side_t::top ? -1.0 : (placed.side == diagram::side_t::bottom ? 1.0 : 0.0);
    const float64_t hair = 1.0e-3;
    return diagram::outline_holds(record, placed.x - normal_x * hair, placed.y - normal_y * hair) && !diagram::outline_holds(record, placed.x + normal_x * hair, placed.y + normal_y * hair);
}

// Every wire and every port, watched from the next frame on: each wire by the app's router's route.
static void _watch(app_t *app, selftest_t *test)
{
    _route(app, test);
    uint32_t count = 0;
    const diagram::wire_description_t *wires = diagram::wire_list(app->graph, &count);
    test->wire_count = 0;
    for (uint32_t index = 0; index < count && test->wire_count < WATCH_WIRES; index++)
    {
        uint32_t route_count = 0;
        const diagram::route_point_t *route = diagram::routed(test->router, wires[index].id, &route_count);
        test->wires[test->wire_count] = wires[index].id;
        test->lengths[test->wire_count] = _length(route, route_count);
        test->wire_count++;
    }
    test->port_count = 0;
    uint32_t node_count = 0;
    const diagram::node_description_t *nodes = diagram::node_list(app->graph, &node_count);
    for (uint32_t node = 0; node < node_count; node++)
    {
        list_t<diagram::port_t> ports = {};
        list_init(&ports, allocator_temporary());
        diagram::ports_of(app->graph, diagram::node_t{nodes[node].id}, &ports);
        for (uint32_t index = 0; index < ports.length && test->port_count < WATCH_PORTS; index++)
        {
            test->ports[test->port_count++] = ports.data[index].id;
        }
    }
    test->watching = true;
}

// **What the view drew is the app's router's**: every watched wire's drawn route point for point along the
// route the app routed, each route ending exactly at its two ports' places; every port on its outline,
// its mark drawn where place() puts it.
static void _check_drawn(app_t *app, selftest_t *test, const char *when)
{
    _route(app, test);
    float64_t bound = _pixel(*app);
    uint32_t misdrawn = 0;
    uint32_t misended = 0;
    for (uint32_t wire = 0; wire < test->wire_count; wire++)
    {
        uint32_t count = 0;
        const diagram::route_point_t *route = diagram::routed(test->router, test->wires[wire], &count);
        diagram::wire_description_t description = {};
        diagram::port_place_t from = {};
        diagram::port_place_t to = {};
        bool ended = count >= 2 && diagram::describe(app->graph, diagram::wire_t{test->wires[wire]}, &description) &&
                     diagram::place(app->graph, diagram::port_t{description.from.id}, diagram::flow_t::down, &from) &&
                     diagram::place(app->graph, diagram::port_t{description.to.id}, diagram::flow_t::down, &to) && route[0].x == from.x && route[0].y == from.y &&
                     route[count - 1].x == to.x && route[count - 1].y == to.y;
        misended += ended ? 0u : 1u;
        for (uint32_t index = 0; index < WIRE_POINTS; index++)
        {
            diagram::route_point_t expected = _along(route, count, _watched_along(test->lengths[wire], index));
            misdrawn += count >= 2 && _near(test->drawn[wire][index], expected.x, expected.y, 1.0e-6) ? 0u : 1u;
        }
    }
    uint32_t off_outline = 0;
    uint32_t misplaced = 0;
    for (uint32_t port = 0; port < test->port_count; port++)
    {
        diagram::port_place_t placed = {};
        diagram::place(app->graph, diagram::port_t{test->ports[port]}, diagram::flow_t::down, &placed);
        off_outline += _on_outline(*app, diagram::port_t{test->ports[port]}) ? 0u : 1u;
        misplaced += _near(test->marks[port], placed.x, placed.y, bound) ? 0u : 1u;
    }
    char what[160];
    snprintf(what, sizeof(what), "%s: %u route(s) not ending at their ports' places", when, misended);
    _check(test, misended == 0, what);
    snprintf(what, sizeof(what), "%s: %u drawn point(s) of the wires off the app's own router's routes", when, misdrawn);
    _check(test, misdrawn == 0, what);
    snprintf(what, sizeof(what), "%s: %u port(s) off their shape's outline", when, off_outline);
    _check(test, off_outline == 0, what);
    snprintf(what, sizeof(what), "%s: %u port mark(s) not drawn where place() puts them", when, misplaced);
    _check(test, misplaced == 0, what);
}

// Every wire's route as the app's router routes it now, kept to the bit.
static void _keep_routes(app_t *app, selftest_t *test)
{
    _route(app, test);
    test->first_routes.length = 0;
    test->first_counts.length = 0;
    uint32_t count = 0;
    const diagram::wire_description_t *wires = diagram::wire_list(app->graph, &count);
    for (uint32_t index = 0; index < count; index++)
    {
        uint32_t route_count = 0;
        const diagram::route_point_t *route = diagram::routed(test->router, wires[index].id, &route_count);
        list_push(&test->first_counts, route_count);
        for (uint32_t point = 0; point < route_count; point++)
        {
            list_push(&test->first_routes, route[point]);
        }
    }
}

static bool _routes_as_kept(app_t *app, selftest_t *test)
{
    _route(app, test);
    uint32_t count = 0;
    const diagram::wire_description_t *wires = diagram::wire_list(app->graph, &count);
    if (count != test->first_counts.length)
    {
        return false;
    }
    uint32_t at = 0;
    for (uint32_t index = 0; index < count; index++)
    {
        uint32_t route_count = 0;
        const diagram::route_point_t *route = diagram::routed(test->router, wires[index].id, &route_count);
        if (route_count != test->first_counts.data[index] || memcmp(route, test->first_routes.data + at, sizeof(diagram::route_point_t) * route_count) != 0)
        {
            return false;
        }
        at += route_count;
    }
    return true;
}

static bool _same_color(color_t one, color_t two) { return fabsf(one.r - two.r) < 1.0e-4f && fabsf(one.g - two.g) < 1.0e-4f && fabsf(one.b - two.b) < 1.0e-4f && fabsf(one.a - two.a) < 1.0e-4f; }

// **The flowchart follows the theme**: the ground, the shapes, the wires and the branches' words stand at
// the look's tokens under the preset in force and under another, and the two differ. Then the preset in
// force again.
static void _check_look_follows(app_t *app, selftest_t *test)
{
    ui::theme_preset_t first = app->preset;
    ui::theme_preset_t other = first == ui::theme_preset_t::dark ? ui::theme_preset_t::light : ui::theme_preset_t::dark;
    const ui::theme_preset_t presets[3] = {first, other, first};
    color_t shapes[3] = {};
    for (uint32_t pass = 0; pass < 3; pass++)
    {
        ui::set_theme(app->panel, presets[pass]);
        ui::theme_t tokens = ui::theme_tokens(presets[pass]);
        ui::style_t ground = ui::theme_style(app->panel, "diagram.ground");
        ui::style_t shape = ui::theme_style(app->panel, "diagram.shape");
        ui::style_t wire = ui::theme_style(app->panel, "diagram.wire");
        ui::style_t branch = ui::theme_style(app->panel, "flowchart.branch");
        shapes[pass] = shape.fill.color;
        _check(test, _same_color(ground.fill.color, tokens.background), "the flowchart's ground is not its preset's tokens");
        _check(test, _same_color(shape.fill.color, tokens.background_raised) && _same_color(shape.border.color, tokens.border), "the shapes are not their preset's tokens");
        _check(test, _same_color(wire.border.color, tokens.text_muted) && _same_color(branch.text.color, tokens.text_muted), "the wires and the branches' words are not their preset's tokens");
    }
    _check(test, !_same_color(shapes[0], shapes[1]), "the shapes did not change with the preset");
}

// **The order as the program opens it**: every shape held to its kind's width, every wire routed round them,
// and nothing overlapping as it was drawn.
static void _check_opened(app_t *app, selftest_t *test)
{
    uint32_t unheld = 0;
    for (uint32_t index = 0; index < ORDER_SHAPES; index++)
    {
        diagram::node_description_t record = _record(*app, test->shapes[index]);
        unheld += record.outline == ORDER[index].outline && record.width == _outline_shape(ORDER[index].outline).width ? 0u : 1u;
    }
    _check(test, unheld == 0, "a shape of the order is not its outline at its kind's width");
    _route(app, test);
    diagram::router_statistics_t statistics = diagram::router_statistics(test->router);
    _check(test, statistics.connectors == ORDER_WIRE_COUNT && statistics.unrouted == 0, "the order's wires are not all routed");
    _check(test, test->overlaps == 0, "the order as drawn overlaps");
    uint32_t marks = 0;
    const diagram::route_mark_t *mark_list = diagram::route_marks(test->router, &marks);
    bool hopped = false;
    for (uint32_t index = 0; index < marks; index++)
    {
        hopped = hopped || mark_list[index].kind == diagram::route_mark_kind_t::hop;
    }
    _check(test, hopped, "the loop back to the payment crosses nothing: the order routes no hop");
}

static void _press_key(application::window_t window, SDL_Scancode scancode, SDL_Keycode key, bool down) { _push_key(window, scancode, key, SDL_KMOD_NONE, down); }

// The order's wire ORDER_WIRES lists at `index`, as it stands: from its shape's port into the other's way in.
static uint64_t _order_wire(const app_t &app, const selftest_t &test, uint32_t index)
{
    const link_t &link = ORDER_WIRES[index];
    diagram::port_t from = diagram::port(app.graph, test.shapes[link.from], link.from_port);
    diagram::port_t in = diagram::port(app.graph, test.shapes[link.to], "in");
    list_t<diagram::wire_t> wires = {};
    list_init(&wires, allocator_temporary());
    diagram::wires_of(app.graph, diagram::endpoint(from), &wires);
    for (uint32_t wire = 0; wire < wires.length; wire++)
    {
        diagram::wire_description_t record = {};
        if (diagram::describe(app.graph, wires.data[wire], &record) && record.to.id == in.id)
        {
            return record.id;
        }
    }
    return 0;
}

// 10. **"Trace from Start"**, through the shape's menu: offered on no start, traced to Delivered from
//     Order placed - a start by its role, whatever its words - across connector A, still at motion 0 and asking frames only
//     at motion 1, and cleared.
static void _selftest_trace(app_t *app, selftest_t *test)
{
    application::window_t window = app->window;
    switch (test->step - TRACE_BASE)
    {
    case 0:
    {
        // "Pick and pack" back where it stood, then the menu of the order's start
        diagram::node_description_t moved = _record(*app, test->shapes[16]);
        uint64_t id = test->shapes[16].id;
        diagram::move(&app->graph, &id, 1, test->before.x - moved.x, test->before.y - moved.y, FLOW);
        _push_motion(window, &test->pointer, _middle_of(*app, test->shapes[0]), false);
        break;
    }
    case 1:
    case 16:
    case 37:
        _push_button(window, test->pointer, true, SDL_BUTTON_RIGHT);
        break;
    case 2:
    case 17:
    case 38:
        _push_button(window, test->pointer, false, SDL_BUTTON_RIGHT);
        break;
    case 5:
        _check(test, app->menu_node == test->shapes[0].id && app->menu_trace[0], "the start's menu offers no \"Trace from Start\" row");
        test->menu_row_id = app->menu_trace[0];
        break;
    case 7:
    case 22:
    case 43:
        _check(test, test->menu_row.present, "the shape's menu has no trace row drawn");
        _push_motion(window, &test->pointer, {(float32_t)test->menu_row.x, (float32_t)test->menu_row.y}, false);
        break;
    case 8:
    case 23:
    case 44:
        _push_button(window, test->pointer, true);
        break;
    case 9:
    case 24:
    case 45:
        _push_button(window, test->pointer, false);
        break;
    case 12:
        // on a start there is no wire to color: the row is disabled, and a click on it traces nothing
        _check(test, app->trace_target == 0, "\"Trace from Start\" on the start itself was not disabled");
        _push_key(window, SDL_SCANCODE_ESCAPE, SDLK_ESCAPE, SDL_KMOD_NONE, true);
        break;
    case 13:
        _push_key(window, SDL_SCANCODE_ESCAPE, SDLK_ESCAPE, SDL_KMOD_NONE, false);
        break;
    case 15:
        _push_motion(window, &test->pointer, _middle_of(*app, test->shapes[19]), false);
        break;
    case 20:
        _check(test, app->menu_node == test->shapes[19].id, "the menu is not Delivered's");
        test->menu_row_id = app->menu_trace[0];
        break;
    case 27:
    {
        test->menu_row_id = 0;
        bool found = true;
        for (uint32_t index = 0; index < ORDER_WIRE_COUNT; index++)
        {
            test->order_wires[index] = _order_wire(*app, *test, index);
            found = found && test->order_wires[index];
        }
        _check(test, found, "the order's wires are not all where it opened them");
        test->looking = true;
        break;
    }
    case 30:
    {
        // the path in the accent, its arrows flowing forward; the next page's part of it reached across connector A; every
        // other wire as it was
        ui::theme_t tokens = ui::theme_tokens(app->preset);
        bool on_path[ORDER_WIRE_COUNT] = {};
        for (uint32_t index = 0; index < PYCO_COUNT_OF(TRACED_TO_DELIVERED); index++)
        {
            on_path[TRACED_TO_DELIVERED[index]] = true;
        }
        bool column = true;
        bool next_page = true;
        bool others = true;
        for (uint32_t index = 0; index < ORDER_WIRE_COUNT; index++)
        {
            const ui::diagram_wire_look_t &look = test->looks[index];
            bool traced = test->looks_drawn[index] && look.flow.speed > 0.0f && look.flow.pattern == ui::diagram_pattern_t::arrows && _same_color(look.paint.color, tokens.accent);
            if (on_path[index] && ORDER_WIRES[index].from >= 15)
            {
                next_page = next_page && traced;
            }
            else if (on_path[index])
            {
                column = column && traced;
            }
            else
            {
                others = others && test->looks_drawn[index] && look.flow.speed == 0.0f && !_same_color(look.paint.color, tokens.accent);
            }
        }
        _check(test, app->trace_target == test->shapes[19].id && column, "Trace from Start did not trace Delivered from Order placed, the order's start by its role");
        _check(test, next_page, "the trace did not cross connector A to the next page");
        _check(test, others, "a wire off the path is traced");
        // **the trace at motion 0** - the selftest's, as --rest's: still, its way shown, and no frame asked for it
        _check(test, ui::next_frame(app->panel) == INFINITY, "the trace asks for a frame with motion off");
        ui::set_motion_scale(app->panel, 1.0f);
        break;
    }
    case 33:
        _check(test, ui::next_frame(app->panel) < INFINITY, "the trace asks for no frame with motion on");
        ui::set_motion_scale(app->panel, 0.0f);
        break;
    case 36:
        _check(test, ui::next_frame(app->panel) == INFINITY, "the trace still asks for a frame with motion off again");
        // "Clear trace" from Delivered's menu
        _push_motion(window, &test->pointer, _middle_of(*app, test->shapes[19]), false);
        break;
    case 41:
        _check(test, app->menu_trace[1], "the shape's menu offers no \"Clear trace\" row");
        test->menu_row_id = app->menu_trace[1];
        break;
    case 48:
    {
        bool still = true;
        for (uint32_t index = 0; index < ORDER_WIRE_COUNT; index++)
        {
            still = still && test->looks_drawn[index] && test->looks[index].flow.speed == 0.0f;
        }
        _check(test, app->trace_target == 0 && still, "\"Clear trace\" did not put the look back");
        ui::set_motion_scale(app->panel, 1.0f);
        break;
    }
    case 51:
    {
        _check(test, ui::next_frame(app->panel) == INFINITY, "the order with nothing flowing asks for a frame with motion on");
        ui::set_motion_scale(app->panel, 0.0f);
        test->looking = false;
        test->menu_row_id = 0;
        uint32_t diagnostics = 0;
        ui::diagnostics(app->panel, &diagnostics);
        _check(test, diagnostics == 0, "the trace's frames have diagnostics");
        test->finished = true;
        application::request_quit();
        break;
    }
    default:
        break;
    }
}

static void _selftest_step(app_t *app, selftest_t *test)
{
    application::window_t window = app->window;
    diagram::node_t reserve = test->shapes[3];
    diagram::node_t stock = test->shapes[2];
    diagram::node_t paid = test->shapes[5];
    diagram::node_t cancelled = test->shapes[14];
    diagram::node_t ship = test->shapes[17];
    switch (test->step)
    {
    case 0:
        _check(test, app->look_loaded, "the look did not load whole");
        break;
    case 4:
        // the order fitted, its sizes written back: every wire and port watched from the next frame
        _watch(app, test);
        break;
    case 6:
        _check_opened(app, test);
        _check_drawn(app, test, "the order as opened");
        _keep_routes(app, test);
        test->watching = false;
        // 1. a rename: a double click on a process and its words typed over, Enter - the shape growing round them
        test->before = _record(*app, reserve);
        break;
    case 8:
        _push_motion(window, &test->pointer, _middle_of(*app, reserve), false);
        break;
    case 9:
        // the double click's two clicks in one frame's events: the core counts a double click at the
        // second press, by its clock, within DOUBLE_CLICK_INTERVAL of the first - and a frame of this
        // selftest, the software backend on a debug build, can take longer than that, so two presses a
        // frame apart may be no double click at all. A quick hand's double click reaches a slow frame
        // the same way, and the view's own cases drive one so.
        _push_button(window, test->pointer, true);
        _push_button(window, test->pointer, false);
        _push_button(window, test->pointer, true);
        _push_button(window, test->pointer, false);
        break;
    case 15:
        _push_text(window, RENAMED);
        break;
    case 17:
        _press_key(window, SDL_SCANCODE_RETURN, SDLK_RETURN, true);
        break;
    case 18:
        _press_key(window, SDL_SCANCODE_RETURN, SDLK_RETURN, false);
        break;
    case 22:
    {
        diagram::node_description_t after = _record(*app, reserve);
        float64_t line = (float64_t)test->before.height - 2.0 * (float64_t)diagram::OUTLINE_PADDING_Y;
        _check(test, strcmp(_title(*app, reserve.id), RENAMED) == 0, "a double click and typing did not rename the process: its words are not the app's");
        _check(test, after.width == test->before.width && fabs((float64_t)after.height - (float64_t)test->before.height - line) <= _pixel(*app) * 2.0, "the renamed process did not grow round its words to two lines, held to its width");
        _route(app, test);
        _check(test, diagram::router_statistics(test->router).unrouted == 0, "the renamed process's growth left a wire unrouted");
        _check(test, app->undo_stack.length == 1 && app->undo_stack.data[0].kind == history_kind_t::title, "the rename is not one step of the app's history");
        // 2. a press in a decision's empty corner: the ground's, not the decision's - which is selected first
        diagram::clear_selection(&app->graph);
        diagram::select(&app->graph, &stock.id, 1);
        test->before = _record(*app, stock);
        break;
    }
    case 24:
        _check(test, !diagram::outline_holds(test->before, test->before.x + 8.0, test->before.y + 8.0), "the corner the selftest presses is inside the decision");
        _push_motion(window, &test->pointer, _at(*app, test->before.x + 8.0, test->before.y + 8.0), false);
        test->ground_pressed = false;
        test->shape_pressed = false;
        break;
    case 25:
        _push_button(window, test->pointer, true);
        break;
    case 26:
        _push_button(window, test->pointer, false);
        break;
    case 29:
    {
        uint32_t count = 0;
        diagram::selection(app->graph, &count);
        _check(test, test->ground_pressed && !test->shape_pressed, "a press in the decision's empty corner was not told as the ground's");
        _check(test, count == 0, "a press in the decision's empty corner did not clear the selection: the decision took it");
        // 3. a connection from a decision's side: "Paid?"'s left way out dragged to "Cancelled"'s way in. Not
        //    "Cancel the order"'s, which stands right under "Under three tries?": the two shapes' grown edges
        //    meet on one line, and its way in is sealed to every wire but the decision's own - the router's
        //    sealed port, left for the crossing minimiser, the scene held
        //    in diagram_route_seam as "the flowchart's own"
        break;
    }
    case 31:
    {
        diagram::port_place_t from = _port_place(*app, paid, "left");
        _push_motion(window, &test->pointer, _at(*app, from.x, from.y), false);
        break;
    }
    case 32:
        _push_button(window, test->pointer, true);
        break;
    case 33:
    {
        diagram::port_place_t to = _port_place(*app, cancelled, "in");
        vector2_t end = _at(*app, to.x, to.y);
        _push_motion(window, &test->pointer, {(test->pointer.x + end.x) * 0.5f, (test->pointer.y + end.y) * 0.5f}, true);
        break;
    }
    case 34:
    {
        diagram::port_place_t to = _port_place(*app, cancelled, "in");
        _push_motion(window, &test->pointer, _at(*app, to.x, to.y), true);
        break;
    }
    case 35:
        _push_button(window, test->pointer, false);
        break;
    case 38:
    {
        diagram::port_t from = diagram::port(app->graph, paid, "left");
        diagram::port_t to = diagram::port(app->graph, cancelled, "in");
        list_t<diagram::wire_t> wires = {};
        list_init(&wires, allocator_temporary());
        diagram::wires_of(app->graph, diagram::endpoint(from), &wires);
        diagram::wire_description_t made = {};
        bool connected = wires.length == 1 && diagram::describe(app->graph, wires.data[0], &made) && made.to.id == to.id;
        _check(test, connected, "a drag from the decision's side to a way in made no wire");
        _check(test, connected && made.shape == diagram::shape_t::orthogonal, "the connection is not right-angled");
        _check(test, app->undo_stack.length == 2 && app->undo_stack.data[1].kind == history_kind_t::graph, "the connection is not one step of the history");
        test->made_wire = connected ? made.id : 0;
        _route(app, test);
        uint32_t count = 0;
        const diagram::route_point_t *route = diagram::routed(test->router, test->made_wire, &count);
        diagram::port_place_t start = _port_place(*app, paid, "left");
        diagram::port_place_t end = _port_place(*app, cancelled, "in");
        _check(test, count > 2 && route[0].x == start.x && route[0].y == start.y && route[count - 1].x == end.x && route[count - 1].y == end.y, "the connection is not routed from its port to its port");
        // 4. its branch from its menu: a right press on its middle, then the menu's "No"
        diagram::route_point_t middle = _along(route, count, _length(route, count) * 0.5);
        _push_motion(window, &test->pointer, _at(*app, middle.x, middle.y), false);
        break;
    }
    case 39:
        _push_button(window, test->pointer, true, SDL_BUTTON_RIGHT);
        break;
    case 40:
        _push_button(window, test->pointer, false, SDL_BUTTON_RIGHT);
        break;
    case 43:
    {
        uint32_t count = 0;
        const uint64_t *selected = diagram::selection(app->graph, &count);
        _check(test, count == 1 && selected[0] == test->made_wire, "a right press on the wire did not select it");
        _check(test, app->menu_wire == test->made_wire && app->menu_branches[(uint32_t)branch_t::no], "the wire's menu is not about the wire");
        test->menu_row_id = app->menu_branches[(uint32_t)branch_t::no];
        break;
    }
    case 45:
        _check(test, test->menu_row.present, "the wire's menu has no row \"No\" drawn");
        _push_motion(window, &test->pointer, {(float32_t)test->menu_row.x, (float32_t)test->menu_row.y}, false);
        break;
    case 46:
        _push_button(window, test->pointer, true);
        break;
    case 47:
        _push_button(window, test->pointer, false);
        break;
    case 50:
    {
        test->menu_row_id = 0;
        _check(test, _branch(*app, test->made_wire) == branch_t::no, "the wire's menu did not set its branch");
        _check(test, app->undo_stack.length == 3 && app->undo_stack.data[2].kind == history_kind_t::branch, "the branch is not one step of the app's history");
        _check(test, test->branch_corner.present && _near(test->branch_corner, test->branch_on_wire.x, test->branch_on_wire.y, _pixel(*app) * 2.0), "the branch's words do not ride their wire");
        // 5. a shape's outline from its menu: "Ship the parcel" made a document, its ways in and out onto the new outline
        test->before = _record(*app, ship);
        test->out_before = _port_place(*app, ship, "out");
        break;
    }
    case 52:
        _push_motion(window, &test->pointer, _middle_of(*app, ship), false);
        break;
    case 53:
        _push_button(window, test->pointer, true, SDL_BUTTON_RIGHT);
        break;
    case 54:
        _push_button(window, test->pointer, false, SDL_BUTTON_RIGHT);
        break;
    case 57:
        _check(test, app->menu_node == ship.id && app->menu_outlines[6], "the shape's menu is not about the shape");
        test->menu_row_id = app->menu_outlines[6]; // OUTLINES' document
        break;
    case 59:
        _check(test, test->menu_row.present, "the shape's menu has no row \"Document\" drawn");
        _push_motion(window, &test->pointer, {(float32_t)test->menu_row.x, (float32_t)test->menu_row.y}, false);
        break;
    case 60:
        _push_button(window, test->pointer, true);
        break;
    case 61:
        _push_button(window, test->pointer, false);
        break;
    case 64:
    {
        test->menu_row_id = 0;
        diagram::node_description_t after = _record(*app, ship);
        _check(test, after.outline == diagram::outline_t::document && after.width == test->before.width && after.x == test->before.x, "the shape's menu did not make it a document where it stood");
        _check(test, app->undo_stack.length == 4 && app->undo_stack.data[3].kind == history_kind_t::graph, "the outline is not one step of the history");
        diagram::port_place_t out = _port_place(*app, ship, "out");
        _check(test, out.y != test->out_before.y, "the document's way out did not move onto its foot");
        // 6. a duplicate carries what the shapes mean: "Paid?" clicked, "Count the tries" shift-clicked, Command D -
        //    the copies given their words and the wire between them its branch, by the app's bytes (_meaning)
        _push_motion(window, &test->pointer, _middle_of(*app, paid), false);
        break;
    }
    case 65:
    case 69:
        _push_button(window, test->pointer, true);
        break;
    case 66:
    case 70:
        _push_button(window, test->pointer, false);
        break;
    case 67:
        _push_motion(window, &test->pointer, _middle_of(*app, test->shapes[11]), false);
        break;
    case 68:
        _push_key(window, SDL_SCANCODE_LSHIFT, SDLK_LSHIFT, SDL_KMOD_LSHIFT, true);
        break;
    case 71:
        _push_key(window, SDL_SCANCODE_LSHIFT, SDLK_LSHIFT, SDL_KMOD_NONE, false);
        break;
    case 73:
    {
        uint32_t count = 0;
        diagram::selection(app->graph, &count);
        _check(test, count == 2, "a click and a shift-click did not select the two shapes");
        _push_key(window, SDL_SCANCODE_D, SDLK_D, COMMAND_KEY, true);
        break;
    }
    case 74:
        _push_key(window, SDL_SCANCODE_D, SDLK_D, SDL_KMOD_NONE, false);
        break;
    case 78:
    {
        // the copies are the selection: one "Paid?", one "Count the tries", and the wire from the first's right to
        // the second's way in "No", as the one it copies
        uint32_t count = 0;
        const uint64_t *selected = diagram::selection(app->graph, &count);
        uint64_t copied_paid = 0;
        uint64_t copied_count = 0;
        for (uint32_t index = 0; index < count; index++)
        {
            copied_paid = strcmp(_title(*app, selected[index]), "Paid?") == 0 && selected[index] != paid.id ? selected[index] : copied_paid;
            copied_count = strcmp(_title(*app, selected[index]), "Count the tries") == 0 && selected[index] != test->shapes[11].id ? selected[index] : copied_count;
        }
        _check(test, count == 2 && copied_paid && copied_count, "Command D did not duplicate the two shapes with their words");
        branch_t copied_branch = branch_t::none;
        if (copied_paid && copied_count)
        {
            diagram::port_t from = diagram::port(app->graph, diagram::node_t{copied_paid}, "right");
            diagram::port_t in = diagram::port(app->graph, diagram::node_t{copied_count}, "in");
            list_t<diagram::wire_t> wires = {};
            list_init(&wires, allocator_temporary());
            diagram::wires_of(app->graph, diagram::endpoint(from), &wires);
            for (uint32_t index = 0; index < wires.length; index++)
            {
                diagram::wire_description_t wire = {};
                if (diagram::describe(app->graph, wires.data[index], &wire) && wire.to.id == in.id)
                {
                    copied_branch = _branch(*app, wire.id);
                }
            }
        }
        _check(test, copied_branch == branch_t::no, "the duplicate's wire did not carry its branch");
        _check(test, app->undo_stack.length == 5 && app->undo_stack.data[4].kind == history_kind_t::graph, "the duplicate is not one step of the history");
        // every wire and port watched, the order as it opened still fitted: what the view draws after the gestures
        _watch(app, test);
        break;
    }
    case 82:
        _check_drawn(app, test, "after the gestures");
        test->watching = false;
        test->undo_presses = 0;
        break;
    case 84:
    {
        // 8. a guide: "Tell the customer" dragged down until its middle is 1 short of "Reserve the items"'s -
        //    nearer than any other line about it, well clear of the copies 6 made - lands on that middle exactly, the grid
        //    set aside on that axis: one step of the history, which Command Z takes back
        diagram::node_description_t told = _record(*app, test->shapes[10]);
        diagram::node_description_t reserve_record = _record(*app, test->shapes[3]);
        test->before = told;
        float64_t down = reserve_record.y + reserve_record.height * 0.5 - (told.y + told.height * 0.5) - 1.0;
        test->aim = {told.x + told.width * 0.5, told.y + told.height * 0.5 + down, true};
        _push_motion(window, &test->pointer, _middle_of(*app, test->shapes[10]), false);
        break;
    }
    case 85:
    case 99:
    case 103:
    case 114:
        _push_button(window, test->pointer, true);
        break;
    case 86:
    {
        vector2_t to = _at(*app, test->aim.x, test->aim.y);
        _push_motion(window, &test->pointer, {(test->pointer.x + to.x) * 0.5f, (test->pointer.y + to.y) * 0.5f}, true);
        break;
    }
    case 87:
        _push_motion(window, &test->pointer, _at(*app, test->aim.x, test->aim.y), true);
        break;
    case 88:
    case 100:
    case 104:
    case 115:
        _push_button(window, test->pointer, false);
        break;
    case 91:
    case 118:
    {
        if (test->step == 91)
        {
            diagram::node_description_t told = _record(*app, test->shapes[10]);
            diagram::node_description_t reserve_record = _record(*app, test->shapes[3]);
            _check(test, told.y + told.height * 0.5 == reserve_record.y + reserve_record.height * 0.5 && told.x == test->before.x, "the drag did not line its middle up with its neighbour's");
        }
        else
        {
            diagram::node_description_t first = _record(*app, test->shapes[15]);
            diagram::node_description_t middle = _record(*app, test->shapes[16]);
            diagram::node_description_t last = _record(*app, test->shapes[17]);
            float64_t above = middle.y - (first.y + first.height);
            float64_t below = last.y - (middle.y + middle.height);
            _check(test, fabs(above - below) <= 1.0e-9 && first.y == test->arranged[0].y && last.y == test->arranged[2].y && middle.y != test->arranged[1].y,
                   "Distribute down did not space the three evenly between the first and the last");
            test->menu_row_id = 0;
        }
        _check(test, app->undo_stack.length == 6 && app->undo_stack.data[5].kind == history_kind_t::graph, test->step == 91 ? "the drag is not one step of the history" : "the distribute is not one step of the history");
        _push_key(window, SDL_SCANCODE_Z, SDLK_Z, COMMAND_KEY, true);
        break;
    }
    case 92:
    case 119:
        _push_key(window, SDL_SCANCODE_Z, SDLK_Z, SDL_KMOD_NONE, false);
        break;
    case 95:
    {
        diagram::node_description_t told = _record(*app, test->shapes[10]);
        _check(test, told.x == test->before.x && told.y == test->before.y && app->undo_stack.length == 5, "Command Z did not put the dragged shape back");
        // 9. distribute: the next page's three shapes - its connector, "Pick and pack", "Ship the parcel" -
        //    clicked and shift-clicked, then "Distribute down" from the first one's menu - opened where the menu fits the
        //    window: the one between spaced evenly, one step of the history, which Command Z takes back
        _push_motion(window, &test->pointer, _middle_of(*app, test->shapes[15]), false);
        break;
    }
    case 96:
        _push_button(window, test->pointer, true);
        break;
    case 97:
        _push_button(window, test->pointer, false);
        break;
    case 98:
        _push_motion(window, &test->pointer, _middle_of(*app, test->shapes[16]), false);
        _push_key(window, SDL_SCANCODE_LSHIFT, SDLK_LSHIFT, SDL_KMOD_LSHIFT, true);
        break;
    case 102:
        _push_motion(window, &test->pointer, _middle_of(*app, test->shapes[17]), false);
        break;
    case 105:
        _push_key(window, SDL_SCANCODE_LSHIFT, SDLK_LSHIFT, SDL_KMOD_NONE, false);
        break;
    case 106:
        _push_motion(window, &test->pointer, _middle_of(*app, test->shapes[15]), false);
        break;
    case 107:
    {
        uint32_t count = 0;
        diagram::selection(app->graph, &count);
        _check(test, count == 3, "a click and two shift-clicks did not select the three shapes");
        for (uint32_t index = 0; index < 3; index++)
        {
            test->arranged[index] = _record(*app, test->shapes[15 + index]);
        }
        _push_button(window, test->pointer, true, SDL_BUTTON_RIGHT);
        break;
    }
    case 108:
        _push_button(window, test->pointer, false, SDL_BUTTON_RIGHT);
        break;
    case 111:
        _check(test, app->menu_node == test->shapes[15].id && app->menu_arrange[7], "the shape's menu offers no \"Distribute down\"");
        test->menu_row_id = app->menu_arrange[7];
        break;
    case 113:
        _check(test, test->menu_row.present, "the shape's menu has no row \"Distribute down\" drawn");
        _push_motion(window, &test->pointer, {(float32_t)test->menu_row.x, (float32_t)test->menu_row.y}, false);
        break;
    case 122:
    {
        diagram::node_description_t middle = _record(*app, test->shapes[16]);
        _check(test, middle.y == test->arranged[1].y && app->undo_stack.length == 5, "Command Z did not put the distributed shapes back");
        break;
    }
    default:
        if (test->step >= UNDO_BASE && test->step < UNDO_BASE + 4 * UNDO_ROUNDS)
        {
            // 7. Command Z until the history is empty, a press and a release on frames of their own
            uint32_t phase = (test->step - UNDO_BASE) % 4;
            if (phase == 0 && app->undo_stack.length)
            {
                _push_key(window, SDL_SCANCODE_Z, SDLK_Z, COMMAND_KEY, true);
                test->undo_presses++;
            }
            else if (phase == 1)
            {
                _push_key(window, SDL_SCANCODE_Z, SDLK_Z, SDL_KMOD_NONE, false);
            }
        }
        else if (test->step == UNDO_BASE + 4 * UNDO_ROUNDS)
        {
            // the order as it opened: the rename, the connection, its branch, the outline and the duplicate, each put back -
            // and every wire routed again to the bit it was routed to at the start
            _check(test, test->undo_presses == 5 && app->undo_stack.length == 0, "the history did not hold the five steps the gestures made");
            _check(test, strcmp(_title(*app, reserve.id), "Reserve the items") == 0, "Command Z did not put the process's words back");
            _check(test, diagram::element(app->graph, test->made_wire) == diagram::element_t::none && _branch(*app, test->made_wire) == branch_t::none, "Command Z did not take the connection and its branch away");
            diagram::node_description_t shipped = _record(*app, ship);
            _check(test, shipped.outline == diagram::outline_t::rectangle, "Command Z did not put the shape's outline back");
            _check(test, _routes_as_kept(app, test), "Command Z did not route every wire back to the bit");
            uint32_t diagnostics = 0;
            ui::diagnostics(app->panel, &diagnostics);
            _check(test, diagnostics == 0, "the frame has diagnostics");
            _check_look_follows(app, test);
        }
        else if (test->step == UNDO_BASE + 4 * UNDO_ROUNDS + 3)
        {
            _check(test, test->overlaps == 0, "the order put back overlaps as drawn");
            // the overlaps read is live: "Pick and pack" put over "Ship the parcel" - no step of the history - is seen
            diagram::node_description_t over = _record(*app, ship);
            diagram::node_description_t moved = _record(*app, test->shapes[16]);
            uint64_t id = test->shapes[16].id;
            test->before = moved;
            diagram::move(&app->graph, &id, 1, over.x - moved.x, over.y - moved.y, FLOW);
        }
        else if (test->step == UNDO_BASE + 4 * UNDO_ROUNDS + 6)
        {
            _check(test, test->overlaps > 0, "a shape put over another was not seen to overlap: the read finds nothing");
        }
        else if (test->step >= TRACE_BASE)
        {
            _selftest_trace(app, test);
        }
        break;
    }
    test->step++;
}

// ---- the benchmark ---------------------------------------------------------------------------------
// Columns of twenty shapes flowing down, every outline among them, each wired to the one below and every
// decision's side to the next column - its two ways out "Yes" and "No". Headless first, on a router of the
// app's own through the graph's door: a full routing from nothing, and a drag's step - one shape moved a
// grid and routed again, and back. Then the view on a hidden window, its routing too large for a frame and
// so on its worker: the frames at three views - a screenful at zoom 1, everything at its header's detail,
// and a move of fifty shapes held, which routes on the main thread every frame. A median, a p90, a p99
// and the worst of the wall clock around the ui's own calls, and the core's phase record under it:
// printed, never asked.

constexpr uint32_t BENCHMARK_MAXIMUM_FRAMES = 2048;
constexpr uint32_t BENCHMARK_PHASES = 3;
constexpr uint32_t BENCHMARK_ROWS = 20;
constexpr uint32_t BENCHMARK_ROUTINGS = 5; // full routings, each on a router of its own
constexpr uint32_t BENCHMARK_STEPS = 200;  // a drag's steps, half there and half back
static const char *const PHASE_NAMES[BENCHMARK_PHASES] = {"a screenful at zoom 1", "everything at its header's detail", "a move of 50 shapes held"};

struct benchmark_t
{
    bool active;
    uint32_t nodes;
    uint32_t warmup, frames;
    uint32_t phase;
    uint32_t frame;     // within the phase: the warm-up's first
    uint32_t collected; // ... and the measured
    float64_t samples[BENCHMARK_MAXIMUM_FRAMES];
    float64_t sorted[BENCHMARK_MAXIMUM_FRAMES];
    ui::frame_statistics_t last;
    float64_t phases[BENCHMARK_MAXIMUM_FRAMES][5]; // input, declaration, layout, emit, draw
    vector2_t pointer;                             // the pushed pointer, for the held move
};

static void _benchmark_field(app_t *app, uint32_t nodes)
{
    const uint32_t KINDS[BENCHMARK_ROWS] = {2, 4, 0, 3, 8, 1, 5, 6, 7, 3, 0, 4, 1, 3, 6, 8, 0, 7, 5, 9}; // OUTLINES, a column's way down
    list_t<diagram::node_t> made = {};
    list_init(&made, allocator_temporary());
    for (uint32_t index = 0; index < nodes; index++)
    {
        const outline_shape_t &kind = OUTLINES[KINDS[index % BENCHMARK_ROWS]];
        float64_t middle = (float64_t)(index / BENCHMARK_ROWS) * 340.0 + 120.0;
        float64_t y = (float64_t)(index % BENCHMARK_ROWS) * 140.0;
        uint32_t ports = PORTS_ALL | (kind.outline == diagram::outline_t::diamond ? PORT_SIDES : 0u);
        list_push(&made, _add_shape(app, kind.outline, kind.title, middle - (float64_t)kind.width * 0.5, y, ports, nullptr));
    }
    for (uint32_t index = 0; index < nodes; index++)
    {
        bool decision = OUTLINES[KINDS[index % BENCHMARK_ROWS]].outline == diagram::outline_t::diamond;
        if (index % BENCHMARK_ROWS + 1 < BENCHMARK_ROWS && index + 1 < nodes)
        {
            diagram::wire_t wire = _wire(app, made.data[index], "out", made.data[index + 1]);
            _set_branch(app, wire.id, decision ? branch_t::yes : branch_t::none);
        }
        if (decision && index + BENCHMARK_ROWS + 1 < nodes && index % BENCHMARK_ROWS + 1 < BENCHMARK_ROWS)
        {
            diagram::wire_t wire = _wire(app, made.data[index], "right", made.data[index + BENCHMARK_ROWS + 1]);
            _set_branch(app, wire.id, branch_t::no);
        }
    }
}

static int _compare_samples(const void *left, const void *right)
{
    float64_t first = *(const float64_t *)left;
    float64_t second = *(const float64_t *)right;
    return first < second ? -1 : (first > second ? 1 : 0);
}

static float64_t _percentile(const float64_t *sorted, uint32_t count, float64_t fraction)
{
    if (!count)
    {
        return 0.0;
    }
    uint32_t index = (uint32_t)(fraction * (float64_t)(count - 1) + 0.5);
    return sorted[index < count ? index : count - 1];
}

static void _sample_line(const char *label, const float64_t *samples, float64_t *sorted, uint32_t count)
{
    memcpy(sorted, samples, sizeof(float64_t) * count);
    qsort(sorted, count, sizeof(float64_t), _compare_samples);
    printf("    %-20s %10.1f %10.1f %10.1f %10.1f\n", label, _percentile(sorted, count, 0.5), _percentile(sorted, count, 0.9), _percentile(sorted, count, 0.99), _percentile(sorted, count, 1.0));
}

// The router's own costs, headless, before the window draws anything: what the view's frames pay for
// routing and what its worker routes.
static void _benchmark_router(app_t *app)
{
    const diagram::router_options_t options = {.flow = FLOW, .grid = GRID};
    float64_t samples[BENCHMARK_STEPS];
    float64_t sorted[BENCHMARK_STEPS];
    diagram::router_statistics_t statistics = {};
    uint32_t refused = 0; // a routing refused a room times no routing: counted and said
    for (uint32_t run = 0; run < BENCHMARK_ROUTINGS; run++)
    {
        diagram::router_t router = {app->allocator, nullptr};
        float64_t started = now();
        refused += diagram::route(&router, app->graph, options) ? 0 : 1;
        samples[run] = (now() - started) * 1000.0;
        statistics = diagram::router_statistics(router);
        diagram::router_free(&router);
    }
    printf("\n  a full routing from nothing, %u run(s), milliseconds\n", BENCHMARK_ROUTINGS);
    printf("    %-20s %10s %10s %10s %10s\n", "", "median", "p90", "p99", "worst");
    _sample_line("route", samples, sorted, BENCHMARK_ROUTINGS);
    printf("    %u connector(s), %u unrouted, %llu state(s) searched, the most for one %u, %u segment(s) nudged\n", statistics.connectors, statistics.unrouted, (unsigned long long)statistics.expansions,
           statistics.largest, statistics.nudged);
    printf("    on the lines: %u part(s) of their orders ordered exactly and %u by the rule, the largest of %u, %u order(s) taken by room; %u with movers, the most on one %u, %u "
           "past ROUTER_EXACT_MOVERS, %u assignment(s) dropped; the largest channel %u of ROUTER_MAXIMUM_CHANNEL_ELEMENTS %u\n",
           statistics.orders_exact, statistics.orders_heuristic, statistics.largest_order, statistics.room_repairs, statistics.mover_channels, statistics.largest_movers,
           statistics.movers_unpriced, statistics.corner_drops, statistics.largest_channel, diagram::ROUTER_MAXIMUM_CHANNEL_ELEMENTS);

    // a drag's step: one shape a grid across and routed again, then back and routed again - each shape of a
    // stride through the field, so the steps meet its corners, its edges and its middle
    diagram::router_t router = {app->allocator, nullptr};
    refused += diagram::route(&router, app->graph, options) ? 0 : 1;
    uint32_t count = 0;
    const diagram::node_description_t *records = diagram::node_list(app->graph, &count);
    list_t<uint64_t> ids = {};
    list_init(&ids, allocator_temporary());
    for (uint32_t index = 0; index < count; index++)
    {
        list_push(&ids, records[index].id);
    }
    uint64_t searched = 0;
    for (uint32_t step = 0; step < BENCHMARK_STEPS && ids.length; step++)
    {
        uint64_t id = ids.data[(step / 2 * 37) % ids.length];
        diagram::move(&app->graph, &id, 1, step % 2 == 0 ? (float64_t)GRID : -(float64_t)GRID, 0.0, FLOW);
        float64_t started = now();
        refused += diagram::route(&router, app->graph, options) ? 0 : 1;
        samples[step] = (now() - started) * 1000000.0;
        searched += diagram::router_statistics(router).searched;
    }
    diagram::router_free(&router);
    printf("\n  a drag's step: one shape a grid across and routed again, %u step(s), microseconds\n", BENCHMARK_STEPS);
    printf("    %-20s %10s %10s %10s %10s\n", "", "median", "p90", "p99", "worst");
    _sample_line("route again", samples, sorted, BENCHMARK_STEPS);
    printf("    %.1f connector(s) searched again a step\n", (float64_t)searched / (float64_t)BENCHMARK_STEPS);
    if (refused)
    {
        log_error("flowchart benchmark: %u routing(s) refused a room: their times are of no routing", refused);
    }
}

static void _benchmark_report(benchmark_t *benchmark)
{
    printf("\n  %s: %u frame(s) after %u warm-up, microseconds\n", PHASE_NAMES[benchmark->phase], benchmark->collected, benchmark->warmup);
    printf("    %-20s %10s %10s %10s %10s\n", "", "median", "p90", "p99", "worst");
    _sample_line("frame (ui calls)", benchmark->samples, benchmark->sorted, benchmark->collected);
    static const char *const LABELS[5] = {"  input", "  declaration", "  layout", "  emit", "  draw"};
    for (uint32_t series = 0; series < 5; series++)
    {
        float64_t column[BENCHMARK_MAXIMUM_FRAMES];
        for (uint32_t index = 0; index < benchmark->collected; index++)
        {
            column[index] = benchmark->phases[index][series];
        }
        _sample_line(LABELS[series], column, benchmark->sorted, benchmark->collected);
    }
    printf("    %u element(s), %u primitive(s), %u text leaf/leaves\n", benchmark->last.elements, benchmark->last.primitives, benchmark->last.texts);
}

// The phase's view, asked as it begins: the corner at zoom 1, everything fitted - below the header's zoom
// at a thousand shapes - or the corner again with fifty shapes selected and the first of them pressed.
static void _benchmark_begin(app_t *app, benchmark_t *benchmark)
{
    if (benchmark->phase == 0 || benchmark->phase == 2)
    {
        app->view.x = -40.0;
        app->view.y = -40.0;
        app->view.zoom = 1.0f;
    }
    else
    {
        ui::diagram_fit(&app->view, false);
    }
    if (benchmark->phase == 2)
    {
        uint32_t count = 0;
        const diagram::node_description_t *records = diagram::node_list(app->graph, &count);
        uint64_t *ids = allocate_array<uint64_t>(allocator_temporary(), 50);
        uint32_t chosen = 0;
        for (uint32_t index = 0; index < count && chosen < 50; index++)
        {
            ids[chosen++] = records[index].id;
        }
        diagram::clear_selection(&app->graph);
        diagram::select(&app->graph, ids, chosen);
    }
}

static void _benchmark_step(app_t *app, benchmark_t *benchmark, float64_t microseconds)
{
    application::window_t window = app->window;
    if (benchmark->phase == 2)
    {
        // the held move: pressed on the first shape's middle in the warm-up's second frame, then the pointer
        // walks back and forth a few points a frame, the view moving the fifty and routing what they meet
        if (benchmark->frame == 2)
        {
            uint32_t count = 0;
            const diagram::node_description_t *records = diagram::node_list(app->graph, &count);
            if (count)
            {
                _push_motion(window, &benchmark->pointer, _middle_of(*app, diagram::node_t{records[0].id}), false);
            }
        }
        else if (benchmark->frame == 3)
        {
            _push_button(window, benchmark->pointer, true);
        }
        else if (benchmark->frame > 3)
        {
            float32_t step = (benchmark->frame / 40) % 2 == 0 ? 3.0f : -3.0f;
            _push_motion(window, &benchmark->pointer, {benchmark->pointer.x + step, benchmark->pointer.y + step * 0.5f}, true);
        }
    }
    if (benchmark->frame >= benchmark->warmup && benchmark->collected < benchmark->frames)
    {
        ui::frame_statistics_t statistics = ui::statistics(app->panel);
        uint32_t slot = benchmark->collected++;
        benchmark->samples[slot] = microseconds;
        benchmark->phases[slot][0] = statistics.input;
        benchmark->phases[slot][1] = statistics.declaration;
        benchmark->phases[slot][2] = statistics.measure + statistics.layout;
        benchmark->phases[slot][3] = statistics.emit;
        benchmark->phases[slot][4] = statistics.upload + statistics.draw;
        benchmark->last = statistics;
    }
    benchmark->frame++;
    if (benchmark->collected >= benchmark->frames)
    {
        if (benchmark->phase == 2)
        {
            _push_button(window, benchmark->pointer, false);
        }
        _benchmark_report(benchmark);
        benchmark->phase++;
        benchmark->frame = 0;
        benchmark->collected = 0;
        if (benchmark->phase >= BENCHMARK_PHASES)
        {
            printf("\n  caveats\n");
            printf("    - CPU only: `draw` is the cost of recording the draw, never the GPU's own time.\n");
            printf("    - the view's first routing goes to its worker; the warm-up waits it out, so a frame's routing is the held move's alone.\n");
            printf("    - the move is held by pushed events, one motion a frame.\n\n");
            application::request_quit();
            return;
        }
        _benchmark_begin(app, benchmark);
    }
}

// ---- main ------------------------------------------------------------------------------------------

// --rest: the program left alone. Its window is hidden and every level held to sixty a
// second, so its frames come whatever it asks; `application::rest_judge` says when it is at rest -
// nothing asked within REST_WINDOW by its context or by the loop - and still asking after it, it says what
// asked and exits 1.

struct rest_walk_t
{
    bool active;
    bool failed;
    application::rest_t state; // the state judged: one, the program left alone
};

static void _rest_step(rest_walk_t *rest, ui::context_t panel)
{
    if (!rest->active)
    {
        return;
    }
    application::rest_verdict_t verdict = application::rest_judge(&rest->state, ui::next_frame(panel));
    if (verdict == application::rest_verdict_t::waiting)
    {
        return;
    }
    const char *said = application::rest_describe(rest->state, allocator_temporary());
    if (verdict == application::rest_verdict_t::at_rest)
    {
        printf("flowchart --rest: at rest, %.3f s - %s\n", rest->state.held, said);
    }
    else
    {
        printf("flowchart --rest: NOT AT REST - still asking after %.1f s: %s; --inspect says who asks\n", rest->state.held, said);
        rest->failed = true;
    }
    rest->active = false;
    application::request_quit();
}

struct loop_t
{
    app_t *app;
    bool software;
    bool selftest;
    selftest_t test;
    benchmark_t *benchmark;
    const char *screenshot_path;
    uint64_t screenshot_frame;
    uint32_t close_after;
    rest_walk_t rest;
};

static void _frame(void *user_data)
{
    loop_t *loop = (loop_t *)user_data;
    app_t &app = *loop->app;
    ui::context_t panel = app.panel;
    // The clock around the core's own calls and nothing else, as design_system's: the swapchain and the
    // present are the window's cost. `render` / `present` below.
    float64_t started = now();
    ui::builder_t frame = ui::begin(panel);
    _declare(frame, &app);
    ui::end(frame);
    float64_t elapsed = now() - started;

    uint32_t diagnostic_count = 0;
    const ui::diagnostic_t *diagnostics = ui::diagnostics(panel, &diagnostic_count);
    for (uint32_t index = 0; index < diagnostic_count; index++)
    {
        log_warn("flowchart: %s", diagnostics[index].message);
    }
    if (loop->selftest)
    {
        _selftest_step(&app, &loop->test);
    }

    bool take_screenshot = loop->screenshot_path && application::frame_index() == loop->screenshot_frame;
#if !defined(PYCO_NO_GRAPHICS)
    if (!loop->software)
    {
        graphics::commands_t commands = graphics::begin_frame(app.gpu);
        if (!handle_is_valid(commands.handle))
        {
            return;
        }
        if (graphics::begin_window(commands, app.window))
        {
            graphics::pass_description_t pass = {};
            pass.color_targets[0].load = graphics::load_action_t::clear;
            pass.color_targets[0].clear = ui::theme(panel).background;
            graphics::begin_pass(commands, pass);
            graphics::end_pass(commands);
            float64_t rendered = now();
            ui::render(panel, commands);
            elapsed += now() - rendered;
            if (take_screenshot)
            {
                graphics::screenshot(app.gpu, loop->screenshot_path);
            }
            graphics::end_window(commands);
        }
        graphics::end_frame(commands);
    }
    else
#endif
    {
        if (take_screenshot)
        {
            ui::screenshot(panel, loop->screenshot_path);
        }
        float64_t presented = now();
        ui::present(panel, ui::theme(panel).background);
        elapsed += now() - presented;
    }
    if (loop->benchmark && loop->benchmark->active)
    {
        _benchmark_step(&app, loop->benchmark, elapsed * 1000000.0);
    }
    if (loop->screenshot_path && application::frame_index() > loop->screenshot_frame)
    {
        application::request_quit();
    }
    if (loop->close_after && application::frame_index() >= loop->close_after)
    {
        application::request_quit();
    }
    _rest_step(&loop->rest, panel);
}

// Static on purpose: a run under --track-memory measures the tool and not the benchmark's samples.
static benchmark_t BENCHMARK;

int main(int argument_count, char **arguments)
{
    bool software = false;
    bool inspect = false;
    bool selftest = false;
    bool rest = false;
    bool track_memory = false;
    bool benchmark = false;
    const char *screenshot_path = nullptr;
    uint64_t screenshot_frame = 10;
    uint32_t close_after = 0;
    uint32_t benchmark_nodes = 1000;
    uint32_t benchmark_frames = 300;
    uint32_t benchmark_warmup = 30;
    int32_t window_width = 1440;
    int32_t window_height = 880;
    ui::theme_preset_t preset = ui::theme_preset_t::light;
    for (int index = 1; index < argument_count; index++)
    {
        const char *argument = arguments[index];
        bool has_value = index + 1 < argument_count;
        if (strcmp(argument, "--software") == 0)
        {
            software = true;
        }
        else if (strcmp(argument, "--inspect") == 0)
        {
            inspect = true;
        }
        else if (strcmp(argument, "--selftest") == 0)
        {
            selftest = true;
        }
        else if (strcmp(argument, "--rest") == 0)
        {
            rest = true;
        }
        else if (strcmp(argument, "--track-memory") == 0)
        {
            track_memory = true;
        }
        else if (strcmp(argument, "--benchmark") == 0)
        {
            benchmark = true;
        }
        else if (strcmp(argument, "--nodes") == 0 && has_value)
        {
            benchmark_nodes = maximum((uint32_t)strtoul(arguments[++index], nullptr, 10), 2u);
        }
        else if (strcmp(argument, "--frames") == 0 && has_value)
        {
            uint32_t frames = (uint32_t)strtoul(arguments[++index], nullptr, 10);
            screenshot_frame = frames;
            benchmark_frames = minimum(frames, BENCHMARK_MAXIMUM_FRAMES);
        }
        else if (strcmp(argument, "--warmup") == 0 && has_value)
        {
            benchmark_warmup = (uint32_t)strtoul(arguments[++index], nullptr, 10);
        }
        else if (strcmp(argument, "--screenshot") == 0 && has_value)
        {
            screenshot_path = arguments[++index];
        }
        else if (strcmp(argument, "--close-after") == 0 && has_value)
        {
            close_after = (uint32_t)strtoul(arguments[++index], nullptr, 10);
        }
        else if (strcmp(argument, "--theme") == 0 && has_value)
        {
            const char *name = arguments[++index];
            for (uint32_t theme = 0; theme < PYCO_COUNT_OF(THEME_NAMES); theme++)
            {
                if (strcmp(name, THEME_NAMES[theme]) == 0)
                {
                    preset = (ui::theme_preset_t)theme;
                }
            }
        }
        else if (strcmp(argument, "--width") == 0 && has_value)
        {
            window_width = atoi(arguments[++index]);
        }
        else if (strcmp(argument, "--height") == 0 && has_value)
        {
            window_height = atoi(arguments[++index]);
        }
    }

    allocator_t *allocator = nullptr;
    tracking_allocator_t tracking = {};
    allocator_t tracked = {};
    if (track_memory)
    {
        tracking_init(&tracking);
        tracking_set_scope(&tracking, "flowchart");
        tracked = tracking_allocator(&tracking);
        allocator = &tracked;
    }
    allocator_t *owner = allocator ? allocator : allocator_default();

    if (!application::init({.allocator = allocator, .no_gamepads = true})) // a tool takes no gamepad (decision 8)
    {
        log_error("%s", error());
        return 1;
    }
    bool hidden = selftest || rest || benchmark;
    application::window_t window =
        application::make_window({.title = "pyco base - flowchart", .width = window_width, .height = window_height, .hidden = hidden, .minimum_width = 720, .minimum_height = 480});
    if (!application::is_valid(window))
    {
        log_error("%s", error());
        return 1;
    }

    static app_t app = {};
    app.allocator = owner;
    app.window = window;
#if defined(PYCO_NO_GRAPHICS)
    PYCO_UNUSED(software); // there is no other backend to choose
    software = true;
    ui::context_t panel = ui::create({.allocator = allocator, .window = window, .theme = preset});
#else
    if (!software && !selftest)
    {
        // a benchmark measures the frame and not the validation layer, nor the wait for the display
        app.gpu = graphics::create({.debug = !benchmark, .allocator = allocator});
        if (!graphics::is_valid(app.gpu) || !graphics::claim(app.gpu, window, {.no_vertical_sync = benchmark}))
        {
            log_error("%s", error());
            return 1;
        }
    }
    else
    {
        software = true;
    }
    ui::context_t panel = ui::create({.allocator = allocator, .graphics = app.gpu, .window = window, .theme = preset});
#endif
    if (!ui::is_valid(panel))
    {
        log_error("%s", error());
        return 1;
    }
    app.panel = panel;
    app.jobs = jobs::create({.name = "flowchart", .allocator = allocator});
    if (!jobs::is_valid(app.jobs))
    {
        log_error("%s", error());
        return 1;
    }
    // the look: a style file and nothing else, in the theme's tokens, so it follows every preset
    app.look_loaded = ui::styles_load(panel, FLOWCHART_DIRECTORY "/assets/flowchart.pdoc");
    if (!app.look_loaded)
    {
        log_warn("flowchart: the look did not load whole: %s", error());
    }
    ui::show_inspector(panel, inspect);
    if (screenshot_path || benchmark || selftest)
    {
        ui::set_motion_scale(panel, 0.0f); // a picture, a measure and a check read no clock: a fit lands at once
    }

    app.graph.allocator = owner;
    list_init(&app.shapes, owner);
    map_init(&app.shape_index, owner);
    map_init(&app.branches, owner);
    map_init(&app.reached, owner);
    map_init(&app.traced, owner);
    list_init(&app.undo_stack, owner);
    list_init(&app.redo_stack, owner);
    app.preset = preset;
    app.snap = true;
    app.guides = true;
    if (benchmark)
    {
        _benchmark_field(&app, benchmark_nodes);
        uint32_t wires = 0;
        diagram::wire_list(app.graph, &wires);
        BENCHMARK.active = true;
        BENCHMARK.nodes = benchmark_nodes;
        BENCHMARK.warmup = benchmark_warmup;
        BENCHMARK.frames = benchmark_frames;
        printf("benchmark: flowchart (pyco base ui core, %s backend), %u shapes, %u wires\n", software ? "software" : "gpu", benchmark_nodes, wires);
        _benchmark_router(&app);
        _benchmark_begin(&app, &BENCHMARK);
    }
    else
    {
        _order(&app);
    }

    static loop_t loop = {};
    loop.app = &app;
    loop.software = software;
    loop.selftest = selftest;
    loop.benchmark = &BENCHMARK;
    loop.screenshot_path = screenshot_path;
    loop.screenshot_frame = screenshot_frame;
    loop.close_after = close_after;
    loop.rest.active = rest;
    loop.test.router.allocator = owner;
    list_init(&loop.test.first_routes, owner);
    list_init(&loop.test.first_counts, owner);
    if (selftest)
    {
        // the order's shapes in ORDER's order: _order made them first, one id each
        uint32_t count = 0;
        const diagram::node_description_t *records = diagram::node_list(app.graph, &count);
        for (uint32_t index = 0; index < ORDER_SHAPES && index < count; index++)
        {
            loop.test.shapes[index] = {records[index].id};
        }
    }
    app.test = selftest ? &loop.test : nullptr;
    app.benchmark = &BENCHMARK;
    // At rest until there is a reason to draw. A run that counts frames or drives a
    // hidden window states none of its own and runs continuously; --rest holds every level to sixty a
    // second, so its frames come whatever the program asks.
    if (rest)
    {
        application::set_pacing({.foreground = application::pacing_capped(60.0f), .background = application::pacing_capped(60.0f), .unseen = application::pacing_capped(60.0f)});
        application::rest_begin(&loop.rest.state);
    }
    else if (!screenshot_path && !close_after && !selftest && !benchmark)
    {
        application::set_pacing({.foreground = application::pacing_on_demand(), .background = application::pacing_on_demand(), .unseen = application::pacing_on_demand()});
    }
    application::run(_frame, &loop);

    int32_t result = loop.rest.failed ? 1 : 0;
    if (selftest)
    {
        printf("flowchart selftest: %u check(s), %u failure(s)\n", loop.test.checks, loop.test.failures);
        result = loop.test.failures || !loop.test.finished ? 1 : 0;
    }

    ui::destroy(panel);
    jobs::destroy(app.jobs);
    diagram::router_free(&loop.test.router);
    list_free(&loop.test.first_routes);
    list_free(&loop.test.first_counts);
    _stack_clear(&app.undo_stack);
    _stack_clear(&app.redo_stack);
    list_free(&app.undo_stack);
    list_free(&app.redo_stack);
    list_free(&app.shapes);
    map_free(&app.shape_index);
    map_free(&app.branches);
    map_free(&app.reached);
    map_free(&app.traced);
    diagram::graph_free(&app.graph);
#if !defined(PYCO_NO_GRAPHICS)
    if (graphics::is_valid(app.gpu))
    {
        graphics::destroy(app.gpu);
    }
#endif
    application::destroy(window);
    application::shutdown();
    if (track_memory)
    {
        tracking_stats_t stats = tracking_stats(&tracking);
        log_info("flowchart: %llu live block(s), %llu byte(s); peak %llu", (unsigned long long)stats.live_count, (unsigned long long)stats.live_bytes, (unsigned long long)stats.peak_bytes);
        result = (!tracking_check(&tracking) || stats.live_count != 0) ? 1 : result;
        tracking_free(&tracking);
    }
    return result;
}
