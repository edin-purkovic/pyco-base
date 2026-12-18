// schematic: an electronics schematic - a night-light - on the diagram view's router: the view's second
// consumer, and the pen's. The diagram view (ui::begin_diagram) over a
// diagram::graph_t the app owns: thirteen IEC symbols of its own (symbols/*.svg, drawn on a grid of 10 and
// baked at build time by pyco_add_icons), each part a symbol whose pins stand on the grid, its
// designator and its value beside it, upright at every turn. **The wires are the router's**: orthogonal,
// routed round the parts by the view - a hop where two nets cross, a dot where one net parts - and on a
// jobs worker where a routing is too large for a frame. R turns the selection and X mirrors it, through an
// item of the app's round the view, each one step of the history. A click on a wire selects its whole
// net, and **the probe** - a tool of the app's - puts a marker on a wire that rides it through a drag and
// names its net. **The pen** (W, or the toolbar; Escape puts it down) draws a wire point by point that
// stays where it is put: a run the router takes as fixed, kept square as a part moves; a wire's menu keeps
// the router's route of a wire as it is drawn, or routes a drawn one again. **Each wire's own look** (the
// view's `wire_look`): the supply nets in the theme's colors by net name, and **"Trace
// net"** (T, or the toolbar) - the probed net's wires flowing in dots away from the probe, as a continuity
// tester's signal: the example has no simulator, so it shows only where the probe stands and what the net
// holds. The look is a style file in the theme's tokens (assets/schematic.pdoc), so the schematic follows
// every preset.
//
//   schematic                                the circuit: a night-light - a light sensor against a reference on
//                                            an op-amp comparing them, which lights an LED in the dark
//   schematic --software                     the ui's software backend (always, in the nographics build)
//   schematic --theme <name>                 the chrome's preset under the look: default, dark, light (the
//                                            default), one_dark, tiniri_dark, tiniri_light
//   schematic --width <w> --height <h>       the window, in points
//   schematic --inspect                      the inspector over it
//   schematic --screenshot out.png --frames N  render N frames, save the backbuffer, quit
//   schematic --track-memory --close-after N every allocation through a tracking allocator; exit 1 on a leak
//   schematic --selftest                     the gestures through real SDL events on a hidden window, the
//                                            routes against a router of the app's own; exit 0 on pass
//   schematic --rest                         left alone on a hidden window until it asks for nothing; exit 1
//                                            if it does not
//   schematic --benchmark [--parts 1000] [--frames 300] [--warmup 30] [--flow]
//                                            a thousand parts: a full routing and a drag's step, headless,
//                                            then the frames at three views on a hidden window; printed.
//                                            --flow measures each view still, every wire flowing in arrows,
//                                            and flowing under the floor: the arrows' and the crossing
//                                            lookups' cost
//
// Everything a screenshot shows comes from constants and nothing reads the clock. A tool on
// `application::run`, at rest until there is a reason to draw.

#include "pyco_base.h"
#include "pyco_sdl.h"        // --selftest and --benchmark push real mouse and key events: SDL -> application -> the ui's hook -> the resolve
#include "schematic_icons.h" // the symbols, baked from symbols/ (pyco_add_icons)

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

using namespace pyco;

// ---- the parts -----------------------------------------------------------------------------------

constexpr float32_t GRID = 10.0f;                         // diagram units between the ground's dots: every pin stands on it
constexpr diagram::flow_t FLOW = diagram::flow_t::across; // signal left to right: an automatic port's side, the view's, the router's and every edit's that keeps a run square
constexpr float32_t LABEL_GAP = 3.0f;                     // units a label stands off its side
constexpr float32_t TRACE_SPEED = 40.0f;                  // units a second the traced net's dots move away from the probe

constexpr uint32_t COMMAND = application::MODIFIER_COMMAND; // the platform's own: Command on macOS, Control elsewhere

enum class part_kind_t : uint32_t
{
    resistor = 0,
    capacitor,
    inductor,
    diode,
    led,
    transistor,
    amplifier,
    ground,
    supply,
    battery,
    toggle_switch,
    fuse,
    ldr, // a light-dependent resistor: dark, its resistance high
    count,
};

struct pin_shape_t
{
    const char *name;
    diagram::side_t side; // of the symbol as its file draws it, unturned
    float32_t offset;     // units along that side from its start: on the grid
};
struct label_shape_t
{
    diagram::side_t side;
    float32_t offset;
};
// A kind of part: its symbol, its pins where the symbol's drawing ends its leads, and where its words stand.
struct part_shape_t
{
    const char *icon;   // the symbol's file under symbols/
    const char *title;  // the add menu's words
    const char *prefix; // a designator's letters; null for a power symbol, which its value names
    const char *value;  // a new part's
    uint32_t pin_count;
    pin_shape_t pins[3];
    label_shape_t designator;
    label_shape_t value_label;
};

using diagram::side_t;
static const part_shape_t PARTS[(uint32_t)part_kind_t::count] = {
    {"resistor", "Resistor", "R", "10k", 2, {{"1", side_t::left, 10.0f}, {"2", side_t::right, 10.0f}}, {side_t::top, 30.0f}, {side_t::bottom, 30.0f}},
    {"capacitor", "Capacitor", "C", "100n", 2, {{"1", side_t::left, 10.0f}, {"2", side_t::right, 10.0f}}, {side_t::top, 20.0f}, {side_t::bottom, 20.0f}},
    {"inductor", "Inductor", "L", "10\xC2\xB5H", 2, {{"1", side_t::left, 10.0f}, {"2", side_t::right, 10.0f}}, {side_t::top, 30.0f}, {side_t::bottom, 30.0f}},
    {"diode", "Diode", "D", "1N4148", 2, {{"a", side_t::left, 10.0f}, {"k", side_t::right, 10.0f}}, {side_t::top, 20.0f}, {side_t::bottom, 20.0f}},
    {"led", "LED", "D", "red", 2, {{"a", side_t::left, 20.0f}, {"k", side_t::right, 20.0f}}, {side_t::top, 20.0f}, {side_t::bottom, 20.0f}},
    {"npn", "Transistor (NPN)", "Q", "BC547", 3, {{"b", side_t::left, 30.0f}, {"c", side_t::top, 30.0f}, {"e", side_t::bottom, 30.0f}}, {side_t::right, 20.0f}, {side_t::right, 40.0f}},
    {"opamp", "Op-amp", "U", "LM358", 3, {{"-", side_t::left, 20.0f}, {"+", side_t::left, 60.0f}, {"out", side_t::right, 40.0f}}, {side_t::top, 60.0f}, {side_t::bottom, 60.0f}},
    {"ground", "Ground", nullptr, "GND", 1, {{"1", side_t::top, 10.0f}}, {}, {side_t::bottom, 10.0f}},
    {"supply", "Supply", nullptr, "+9V", 1, {{"1", side_t::bottom, 10.0f}}, {}, {side_t::top, 10.0f}},
    {"battery", "Battery", "B", "9V", 2, {{"+", side_t::top, 10.0f}, {"-", side_t::bottom, 10.0f}}, {side_t::right, 10.0f}, {side_t::right, 30.0f}},
    {"switch", "Switch", "S", "SPST", 2, {{"1", side_t::left, 10.0f}, {"2", side_t::right, 10.0f}}, {side_t::top, 30.0f}, {side_t::bottom, 30.0f}},
    {"fuse", "Fuse", "F", "500mA", 2, {{"1", side_t::left, 10.0f}, {"2", side_t::right, 10.0f}}, {side_t::top, 30.0f}, {side_t::bottom, 30.0f}},
    {"ldr", "Light sensor (LDR)", "R", "GL5528", 2, {{"1", side_t::left, 20.0f}, {"2", side_t::right, 20.0f}}, {side_t::top, 45.0f}, {side_t::bottom, 30.0f}},
};

// **The supply nets in the theme's colors**: a net named by its power symbol, colored as a
// breadboard marks its rails - the positive red, the ground blue.
constexpr uint32_t SUPPLY_COUNT = 2;
static const char *const SUPPLY_NETS[SUPPLY_COUNT] = {"+9V", "GND"};
static color_t _supply_color(const ui::theme_t &tokens, uint32_t supply) { return supply == 0 ? tokens.danger : tokens.link; }

static const char *const PRESET_LABELS[] = {"Default", "Dark", "Light", "One Dark", "Tiniri", "Tiniri Light"};
static const char *const THEME_NAMES[] = {"default", "dark", "light", "one_dark", "tiniri_dark", "tiniri_light"};

// What the app keeps of a part, by its node's id: kept when the part goes, so an undo that brings it back
// finds it as it was - and its number never handed out again.
struct part_t
{
    uint64_t id;
    part_kind_t kind;
    uint32_t number; // the designator's: R3 is the resistors' third
    char value[16];
};

// One step of the history: a group of the graph's events - the view's under `committed`, or the app's own.
struct step_t
{
    list_t<diagram::edit_t> edits;
};

// The probe: a marker on a wire, a distance along its route - the wire 0 where it stands nowhere.
struct probe_t
{
    uint64_t wire;
    float64_t along;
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
    shapes::figure_set_t symbols; // the generated set, kept: the view reads it inside the frame
    uint32_t icons[(uint32_t)part_kind_t::count];
    vector2_t sizes[(uint32_t)part_kind_t::count]; // each symbol's box, unturned: its viewBox
    diagram::graph_t graph;
    ui::diagram_view_t view;
    list_t<part_t> parts;
    map_t<uint64_t, uint32_t> part_index;
    list_t<step_t> undo_stack;
    list_t<step_t> redo_stack;
    bool snap, overview;
    bool guides;                // a drag and the pen line up with what they come near - a pin's line among it
    bool probing;               // the probe is the tool: a press on a wire puts it there
    bool pen;                   // the pen is the tool: a wire drawn point by point, owned
    uint64_t menu_wire;         // the wire the wire's menu is about
    uint64_t wire_menu_rows[2]; // its rows, "Keep this route" and "Route automatically", as this frame declared them
    probe_t probe;
    char probe_name[48]; // its net's, as this frame named it
    float32_t probe_way; // 1 where it stands nearer its wire's `from` end - its run's - and -1 nearer its `to` end
    // **each wire's own look**, read by the view's `wire_look` as it draws: walked again only where
    // what it stands on moved
    map_t<uint64_t, uint32_t> supplies;  // a supply net's wires, by id: their SUPPLY_NETS index
    uint64_t supplies_version;           // ... the graph's version they were walked at, plus one: 0 never
    color_t supply_colors[SUPPLY_COUNT]; // ... in this frame's theme
    bool tracing;                        // "Trace net": the probed net flowing away from the probe, in dots
    map_t<uint64_t, float32_t> traced;   // its wires by the id the view asks a wire's look by - a run's own: 1 flowing from `from`, -1 from `to`
    uint64_t traced_version;             // ... the graph's version it was walked at, plus one: 0 none
    uint64_t traced_wire;                // ... the probe's wire then
    float32_t traced_way;                // ... and its way
    ui::theme_preset_t preset;
    float32_t points_scale; // pixels per point, for the selftest's window points
    // the add menu: where it was asked, in units, and the pin a wire was let go from, if any
    float64_t add_x, add_y;
    uint64_t add_from;
    bool add_shown; // ... open, as this frame declared it
    char message[160];
    bool look_loaded;          // the look's file loaded whole
    ui::diagram_event_t event; // this frame's, for the selftest
    uint64_t view_box;         // the view's box id, as the frame declared it: what the selftest's reads are named under
    selftest_t *test;
    benchmark_t *benchmark;
};

static const part_t *_part(const app_t &app, uint64_t id)
{
    const uint32_t *index = map_get(&app.part_index, id);
    return index ? &app.parts.data[*index] : nullptr;
}

static float64_t _on_grid(float64_t value) { return floor(value / (float64_t)GRID + 0.5) * (float64_t)GRID; }

// "R3", or a power symbol's value - "GND", "+9V" - which is all it shows.
static const char *_designator(const part_t &part, char *buffer, size_t size)
{
    const char *prefix = PARTS[(uint32_t)part.kind].prefix;
    if (prefix)
    {
        snprintf(buffer, size, "%s%u", prefix, part.number);
    }
    else
    {
        snprintf(buffer, size, "%s", part.value);
    }
    return buffer;
}

// Two kinds numbered as one series: those that share their letters (a diode and an LED are both D), and
// each power symbol on its own.
static bool _same_series(part_kind_t one, part_kind_t two)
{
    const char *first = PARTS[(uint32_t)one].prefix;
    const char *second = PARTS[(uint32_t)two].prefix;
    return first && second ? strcmp(first, second) == 0 : one == two;
}

// The next number of a kind's series: past every part the app has recorded, gone ones included, so a
// number an undo could bring back is never handed out twice.
static uint32_t _next_number(const app_t &app, part_kind_t kind)
{
    uint32_t highest = 0;
    for (uint32_t index = 0; index < app.parts.length; index++)
    {
        if (_same_series(app.parts.data[index].kind, kind))
        {
            highest = maximum(highest, app.parts.data[index].number);
        }
    }
    return highest + 1;
}

static void _record_part(app_t *app, uint64_t id, part_kind_t kind, uint32_t number, const char *value)
{
    part_t part = {};
    part.id = id;
    part.kind = kind;
    part.number = number ? number : _next_number(*app, kind);
    snprintf(part.value, sizeof(part.value), "%s", value ? value : PARTS[(uint32_t)kind].value);
    map_set(&app->part_index, id, app->parts.length);
    list_push(&app->parts, part);
}

// A part of a kind with its corner at a point, turned and mirrored, its pins with it - every event into
// `edits`, the app's own group. A number of 0 is the series' next, a value of null the kind's own.
static diagram::node_t _add_part(app_t *app, part_kind_t kind, float64_t x, float64_t y, rotation_t turn, bool mirror, uint32_t number, const char *value, list_t<diagram::edit_t> *edits)
{
    const part_shape_t &shape = PARTS[(uint32_t)kind];
    vector2_t size = app->sizes[(uint32_t)kind];
    bool sideways = ((uint32_t)turn & 1u) != 0;
    diagram::node_description_t description = {};
    description.x = x;
    description.y = y;
    description.width = sideways ? size.y : size.x; // the footprint as drawn, turned: what the view writes back
    description.height = sideways ? size.x : size.y;
    description.turn = turn;
    description.mirror = mirror;
    diagram::node_t node = diagram::add_node(&app->graph, description, edits);
    for (uint32_t index = 0; index < shape.pin_count; index++)
    {
        diagram::port_description_t pin = {};
        pin.node = node;
        pin.name = shape.pins[index].name;
        pin.side = shape.pins[index].side;
        pin.placement = diagram::placement_t::at;
        pin.offset = shape.pins[index].offset;
        pin.direction = diagram::direction_t::both;
        pin.capacity = diagram::capacity_t::any;
        diagram::add_port(&app->graph, pin, edits);
    }
    _record_part(app, node.id, kind, number, value);
    return node;
}

static diagram::wire_t _wire(app_t *app, diagram::node_t from, const char *from_pin, diagram::node_t to, const char *to_pin, list_t<diagram::edit_t> *edits = nullptr)
{
    diagram::port_t one = diagram::port(app->graph, from, from_pin);
    diagram::port_t two = diagram::port(app->graph, to, to_pin);
    return diagram::connect(&app->graph, diagram::endpoint_t{one.id}, diagram::endpoint_t{two.id}, diagram::shape_t::orthogonal, edits);
}

// ---- nets ----------------------------------------------------------------------------------------

// Which of two pins comes first by designator: the letters, the number, then the pin's name.
static bool _before(const part_t &one, const char *one_pin, const part_t &two, const char *two_pin)
{
    int order = strcmp(PARTS[(uint32_t)one.kind].prefix, PARTS[(uint32_t)two.kind].prefix);
    if (order != 0)
    {
        return order < 0;
    }
    if (one.number != two.number)
    {
        return one.number < two.number;
    }
    return strcmp(one_pin, two_pin) < 0;
}

// **A net's name**: the power symbol's on it - "GND", "+9V" - else its first pin by designator, "C1.1" - of the net
// diagram::net walked.
static void _net_named(const app_t &app, const list_t<uint64_t> &net, char *out, size_t size)
{
    const part_t *first = nullptr;
    const char *first_pin = nullptr;
    for (uint32_t index = 0; index < net.length; index++)
    {
        diagram::port_description_t pin = {};
        if (diagram::element(app.graph, net.data[index]) != diagram::element_t::port || !diagram::describe(app.graph, diagram::port_t{net.data[index]}, &pin))
        {
            continue;
        }
        const part_t *part = _part(app, pin.node.id);
        if (!part)
        {
            continue;
        }
        if (!PARTS[(uint32_t)part->kind].prefix)
        {
            snprintf(out, size, "%s", part->value);
            return;
        }
        if (!first || _before(*part, pin.name, *first, first_pin))
        {
            first = part;
            first_pin = pin.name;
        }
    }
    if (first)
    {
        snprintf(out, size, "%s%u.%s", PARTS[(uint32_t)first->kind].prefix, first->number, first_pin);
    }
    else
    {
        snprintf(out, size, "no net");
    }
}

// ... asked of any id of the net, a wire's as a pin's.
static void _net_name(const app_t &app, uint64_t start, char *out, size_t size)
{
    list_t<uint64_t> net = {};
    list_init(&net, allocator_temporary());
    diagram::net(app.graph, start, &net);
    _net_named(app, net, out, size);
}

// **A wire clicked selects its net**: a selection that is one wire alone,
// widened to every wire and joint the wire's net holds - net(), then select, which passes over its pins.
// The view selects a pressed wire at the press, as it does a node; a second click on it narrows to it
// at its release, and widens again here.
static void _select_net(app_t *app)
{
    uint32_t count = 0;
    const uint64_t *selected = diagram::selection(app->graph, &count);
    if (count != 1 || diagram::element(app->graph, selected[0]) != diagram::element_t::wire)
    {
        return;
    }
    uint64_t wire = selected[0];
    list_t<uint64_t> net = {};
    list_init(&net, allocator_temporary());
    diagram::net(app->graph, wire, &net);
    diagram::select(&app->graph, net.data, net.length);
    diagram::set_active(&app->graph, wire);
}

// ---- each wire's own look ------------------------------------------------------

// **The supply nets' wires**: every net walked once and named - by its power symbol, where it has one - where the
// graph's version moved since, and never in a frame where nothing was edited.
static void _walk_supplies(app_t *app)
{
    uint64_t version = diagram::version(app->graph) + 1;
    if (app->supplies_version == version)
    {
        return;
    }
    app->supplies_version = version;
    map_clear(&app->supplies);
    map_t<uint64_t, bool> walked = {};
    map_init(&walked, allocator_temporary());
    list_t<uint64_t> net = {};
    list_init(&net, allocator_temporary());
    uint32_t count = 0;
    const diagram::wire_description_t *wires = diagram::wire_list(app->graph, &count);
    for (uint32_t index = 0; index < count; index++)
    {
        if (map_has(&walked, wires[index].id))
        {
            continue;
        }
        net.length = 0;
        diagram::net(app->graph, wires[index].id, &net);
        char name[48];
        _net_named(*app, net, name, sizeof(name));
        uint32_t supply = SUPPLY_COUNT;
        for (uint32_t named = 0; named < SUPPLY_COUNT; named++)
        {
            supply = strcmp(name, SUPPLY_NETS[named]) == 0 ? named : supply;
        }
        for (uint32_t member = 0; member < net.length; member++)
        {
            if (diagram::element(app->graph, net.data[member]) != diagram::element_t::wire)
            {
                continue;
            }
            map_set(&walked, net.data[member], true);
            if (supply < SUPPLY_COUNT)
            {
                map_set(&app->supplies, net.data[member], supply);
            }
        }
    }
}

// A wire as the person sees it: its run where it is a piece of one, else itself - by the id the view
// asks its look by, and its two ends; its pieces in `pieces`, in order from `from`.
struct edge_t
{
    uint64_t id;
    uint64_t from, to;
};

static bool _edge(const app_t &app, diagram::wire_t wire, list_t<diagram::wire_t> *pieces, edge_t *out)
{
    pieces->length = 0;
    diagram::run_t run = {};
    if (diagram::run_of(app.graph, wire, pieces, &run))
    {
        *out = {run.id, run.from.id, run.to.id};
        return true;
    }
    diagram::wire_description_t record = {};
    if (!diagram::describe(app.graph, wire, &record))
    {
        return false;
    }
    list_push(pieces, wire);
    *out = {record.id, record.from.id, record.to.id};
    return true;
}

static float64_t _drawn_length(const list_t<diagram::route_point_t> &route)
{
    float64_t length = 0.0;
    for (uint32_t index = 0; index + 1 < route.length; index++)
    {
        float64_t dx = route.data[index + 1].x - route.data[index].x;
        float64_t dy = route.data[index + 1].y - route.data[index].y;
        length += sqrt(dx * dx + dy * dy);
    }
    return length;
}

// **The probe's way**: 1 where it stands nearer its wire's `from` end - its run's, where the wire is a piece of one - and -1
// nearer its `to` end, measured along what the last frame drew.
static float32_t _probe_way(ui::builder_t frame, const app_t &app)
{
    list_t<diagram::wire_t> pieces = {};
    list_init(&pieces, allocator_temporary());
    edge_t edge = {};
    if (!_edge(app, diagram::wire_t{app.probe.wire}, &pieces, &edge))
    {
        return 1.0f;
    }
    list_t<diagram::route_point_t> route = {};
    list_init(&route, allocator_temporary());
    float64_t total = 0.0;
    float64_t at = 0.0;
    uint64_t stop = edge.from;
    for (uint32_t index = 0; index < pieces.length; index++)
    {
        diagram::wire_description_t piece = {};
        diagram::describe(app.graph, pieces.data[index], &piece);
        route.length = 0;
        ui::diagram_wire_route(frame, app.view, pieces.data[index], &route);
        float64_t length = _drawn_length(route);
        bool forward = piece.from.id == stop;
        if (piece.id == app.probe.wire)
        {
            at = total + (forward ? app.probe.along : length - app.probe.along);
        }
        stop = forward ? piece.to.id : piece.from.id;
        total += length;
    }
    return at * 2.0 <= total ? 1.0f : -1.0f;
}

// **The traced net**: breadth-first over the probed net from the probe's wire, each wire - each run, as the person sees
// one - flowing away from the end the walk reached it by, and the probe's own from its end nearer the probe. Walked again
// where the graph's version, the probe's wire or its way moved.
static void _walk_trace(app_t *app)
{
    uint64_t version = app->tracing && app->probe.wire ? diagram::version(app->graph) + 1 : 0;
    if (app->traced_version == version && app->traced_wire == app->probe.wire && app->traced_way == app->probe_way)
    {
        return;
    }
    app->traced_version = version;
    app->traced_wire = app->probe.wire;
    app->traced_way = app->probe_way;
    map_clear(&app->traced);
    list_t<diagram::wire_t> pieces = {};
    list_init(&pieces, allocator_temporary());
    edge_t edge = {};
    if (!version || !_edge(*app, diagram::wire_t{app->probe.wire}, &pieces, &edge))
    {
        return;
    }
    map_set(&app->traced, edge.id, app->probe_way);
    map_t<uint64_t, bool> reached = {}; // the ends the walk has queued
    map_init(&reached, allocator_temporary());
    list_t<uint64_t> queue = {};
    list_init(&queue, allocator_temporary());
    const uint64_t first[2] = {edge.from, edge.to};
    for (uint32_t end = 0; end < 2; end++)
    {
        if (!map_has(&reached, first[end]))
        {
            map_set(&reached, first[end], true);
            list_push(&queue, first[end]);
        }
    }
    list_t<diagram::wire_t> wires = {};
    list_init(&wires, allocator_temporary());
    for (uint32_t next = 0; next < queue.length; next++)
    {
        uint64_t end = queue.data[next];
        wires.length = 0;
        diagram::wires_of(app->graph, diagram::endpoint_t{end}, &wires);
        for (uint32_t index = 0; index < wires.length; index++)
        {
            if (!_edge(*app, wires.data[index], &pieces, &edge) || map_has(&app->traced, edge.id))
            {
                continue;
            }
            bool forward = edge.from == end;
            map_set(&app->traced, edge.id, forward ? 1.0f : -1.0f);
            uint64_t far = forward ? edge.to : edge.from;
            if (!map_has(&reached, far))
            {
                map_set(&reached, far, true);
                list_push(&queue, far);
            }
        }
    }
}

static bool _benchmark_wire_look(app_t *app, ui::diagram_wire_look_t *out);

// **Each drawn wire's own look**, asked by the view as it draws - a run by its id: a supply net in its rail's color, and
// the traced net flowing in dots away from the probe. What it reads is walked again here, in the frame an edit lands.
static bool _wire_look(void *user_data, diagram::wire_t wire, ui::diagram_wire_look_t *out)
{
    app_t *app = (app_t *)user_data;
    _walk_supplies(app);
    _walk_trace(app);
    const uint32_t *supply = map_get(&app->supplies, wire.id);
    const float32_t *way = map_get(&app->traced, wire.id);
    if (supply)
    {
        out->paint = ui::solid(app->supply_colors[*supply]);
    }
    if (way)
    {
        out->flow.speed = TRACE_SPEED * *way;
        out->flow.pattern = ui::diagram_pattern_t::dots;
    }
    bool measured = _benchmark_wire_look(app, out);
    return supply || way || measured;
}

// ---- the history ---------------------------------------------------------------------------------

static void _stack_clear(list_t<step_t> *stack)
{
    for (uint32_t index = 0; index < stack->length; index++)
    {
        list_free(&stack->data[index].edits);
    }
    stack->length = 0;
}

static void _record(app_t *app, const diagram::edit_t *edits, uint32_t count)
{
    if (!count)
    {
        return;
    }
    step_t step = {};
    list_init(&step.edits, app->allocator);
    for (uint32_t index = 0; index < count; index++)
    {
        list_push(&step.edits, edits[index]);
    }
    list_push(&app->undo_stack, step);
    _stack_clear(&app->redo_stack);
}

// One step back, or forward: the group through the value's own undo and redo.
static void _step(app_t *app, bool forward)
{
    list_t<step_t> *from = forward ? &app->redo_stack : &app->undo_stack;
    list_t<step_t> *to = forward ? &app->undo_stack : &app->redo_stack;
    if (!from->length)
    {
        return;
    }
    step_t step = from->data[from->length - 1];
    from->length--;
    bool done = forward ? diagram::redo(&app->graph, step.edits.data, step.edits.length) : diagram::undo(&app->graph, step.edits.data, step.edits.length);
    if (!done)
    {
        snprintf(app->message, sizeof(app->message), "%s refused: %s", forward ? "redo" : "undo", error());
    }
    list_push(to, step);
}

// ---- turning and mirroring -----------------------------------------------------------------------

// **R and X, one step each.** R turns each selected part a quarter clockwise about its middle, its corner
// put back on the grid - a turn about the middle leaves it half a grid off where the part's two sides
// differ by an odd number of grids, an LED's 40 by 30 - so its pins stand on the grid at every turn. X
// mirrors each left to right as it stands on the screen: a mirror is made before the turn
// (diagram::place), and a flip after a turn is the turn given back with the mirror flipped - the
// footprint the same, nothing moved.
static void _turn_selection(app_t *app, bool mirror)
{
    uint32_t count = 0;
    const uint64_t *selected = diagram::selection(app->graph, &count);
    list_t<uint64_t> ids = {};
    list_init(&ids, allocator_temporary());
    for (uint32_t index = 0; index < count; index++)
    {
        list_push(&ids, selected[index]);
    }
    list_t<diagram::edit_t> edits = {};
    list_init(&edits, allocator_temporary());
    uint32_t changed = 0;
    for (uint32_t index = 0; index < ids.length; index++)
    {
        diagram::node_t node = {ids.data[index]};
        const part_t *part = _part(*app, node.id);
        diagram::node_description_t record = {};
        if (!part || !diagram::describe(app->graph, node, &record))
        {
            continue; // a wire or a joint of the selection
        }
        if (mirror)
        {
            diagram::set_turn(&app->graph, node, (rotation_t)((4u - (uint32_t)record.turn) % 4u), !record.mirror, &edits);
        }
        else
        {
            vector2_t size = app->sizes[(uint32_t)part->kind];
            bool sideways = ((uint32_t)record.turn & 1u) != 0;
            float64_t width = sideways ? size.y : size.x; // as drawn now: after the turn the two swap
            float64_t height = sideways ? size.x : size.y;
            float64_t x = _on_grid(record.x + width * 0.5 - height * 0.5);
            float64_t y = _on_grid(record.y + height * 0.5 - width * 0.5);
            diagram::set_turn(&app->graph, node, (rotation_t)(((uint32_t)record.turn + 1u) % 4u), record.mirror, &edits);
            diagram::move(&app->graph, &node.id, 1, x - record.x, y - record.y, FLOW, &edits);
        }
        changed++;
    }
    _record(app, edits.data, edits.length);
    if (changed)
    {
        snprintf(app->message, sizeof(app->message), "%u part%s %s", changed, changed == 1 ? "" : "s", mirror ? "mirrored" : "turned");
    }
}

static void _delete_selection(app_t *app)
{
    uint32_t count = 0;
    const uint64_t *ids = diagram::selection(app->graph, &count);
    list_t<diagram::edit_t> edits = {};
    list_init(&edits, allocator_temporary());
    diagram::remove(&app->graph, ids, count, FLOW, &edits);
    _record(app, edits.data, edits.length);
}

// A duplicate: each new part made the app's record of what its old one was, with a number of its own.
static void _pasted(app_t *app, const ui::diagram_event_t &event)
{
    for (uint32_t pair = 0; pair < event.map_count; pair++)
    {
        const part_t *old = _part(*app, event.map[pair * 2]);
        if (!old)
        {
            continue;
        }
        part_kind_t kind = old->kind;
        char value[sizeof(old->value)];
        memcpy(value, old->value, sizeof(value));
        _record_part(app, event.map[pair * 2 + 1], kind, 0, value);
    }
}

// ---- the circuit ---------------------------------------------------------------------------------

struct placed_t
{
    part_kind_t kind;
    uint32_t number;
    const char *value;
    float64_t x, y;
    rotation_t turn;
    bool mirror;
};
struct link_t
{
    uint32_t from;
    const char *from_pin;
    uint32_t to;
    const char *to_pin;
};

// **A night-light**: a 9 V battery through a switch, a fuse, a reverse-polarity diode and an LC filter onto
// the rail. R3 over the light sensor R6, filtered by C1, into the op-amp's + - the op-amp drawn flipped top
// to bottom, its + above: dark, the sensor's resistance is high and + rises. R2 from a +9V of its own over
// R1, the two stacked below it, set a fixed reference on its -, about 2.8 V, with no feedback - so the
// op-amp is a comparator - and its output drives a transistor through R4, which sinks the LED's current
// through R5: in the dark the LED is on, in light it is off.
static const placed_t CIRCUIT[] = {
    {part_kind_t::battery, 1, "9V", 40.0, 210.0, rotation_t::none, false},                // 0
    {part_kind_t::ground, 1, nullptr, 40.0, 290.0, rotation_t::none, false},              // 1
    {part_kind_t::toggle_switch, 1, nullptr, 90.0, 150.0, rotation_t::none, false},       // 2
    {part_kind_t::fuse, 1, nullptr, 180.0, 150.0, rotation_t::none, false},               // 3
    {part_kind_t::diode, 2, "1N4001", 270.0, 150.0, rotation_t::none, false},             // 4
    {part_kind_t::inductor, 1, nullptr, 340.0, 150.0, rotation_t::none, false},           // 5
    {part_kind_t::supply, 1, nullptr, 420.0, 100.0, rotation_t::none, false},             // 6
    {part_kind_t::capacitor, 3, "100\xC2\xB5", 420.0, 200.0, rotation_t::quarter, false}, // 7
    {part_kind_t::ground, 2, nullptr, 420.0, 280.0, rotation_t::none, false},             // 8
    {part_kind_t::resistor, 3, "10k", 500.0, 180.0, rotation_t::quarter, false},          // 9
    {part_kind_t::ldr, 6, "GL5528", 500.0, 310.0, rotation_t::quarter, false},            // 10
    {part_kind_t::capacitor, 1, "1\xC2\xB5", 560.0, 310.0, rotation_t::quarter, false},   // 11
    {part_kind_t::ground, 3, nullptr, 500.0, 410.0, rotation_t::none, false},             // 12
    {part_kind_t::amplifier, 1, nullptr, 640.0, 200.0, rotation_t::half, true},           // 13
    {part_kind_t::resistor, 1, "10k", 760.0, 430.0, rotation_t::quarter, false},          // 14
    {part_kind_t::ground, 4, nullptr, 760.0, 510.0, rotation_t::none, false},             // 15
    {part_kind_t::resistor, 2, "22k", 760.0, 340.0, rotation_t::quarter, false},          // 16
    {part_kind_t::resistor, 4, "4k7", 800.0, 230.0, rotation_t::none, false},             // 17
    {part_kind_t::transistor, 1, nullptr, 890.0, 210.0, rotation_t::none, false},         // 18
    {part_kind_t::ground, 5, nullptr, 910.0, 310.0, rotation_t::none, false},             // 19
    {part_kind_t::led, 1, nullptr, 910.0, 130.0, rotation_t::quarter, false},             // 20
    {part_kind_t::resistor, 5, "470", 910.0, 50.0, rotation_t::quarter, false},           // 21
    {part_kind_t::supply, 2, nullptr, 910.0, 10.0, rotation_t::none, false},              // 22
    {part_kind_t::supply, 3, nullptr, 760.0, 300.0, rotation_t::none, false},             // 23
};
static const link_t CIRCUIT_WIRES[] = {
    {0, "+", 2, "1"},
    {0, "-", 1, "1"},
    {2, "2", 3, "1"},
    {3, "2", 4, "a"},
    {4, "k", 5, "1"},
    {5, "2", 6, "1"},
    {5, "2", 7, "1"},
    {7, "2", 8, "1"},
    {5, "2", 9, "1"},
    {9, "2", 13, "+"},
    {10, "1", 9, "2"},
    {11, "1", 10, "1"},
    {10, "2", 12, "1"},
    {11, "2", 12, "1"},
    {13, "-", 16, "2"},
    {16, "2", 14, "1"},
    {14, "2", 15, "1"},
    {16, "1", 23, "1"},
    {13, "out", 17, "1"},
    {17, "2", 18, "b"},
    {18, "e", 19, "1"},
    {18, "c", 20, "k"},
    {20, "a", 21, "2"},
    {21, "1", 22, "1"},
};

static void _circuit(app_t *app)
{
    diagram::node_t made[PYCO_COUNT_OF(CIRCUIT)] = {};
    for (uint32_t index = 0; index < PYCO_COUNT_OF(CIRCUIT); index++)
    {
        const placed_t &part = CIRCUIT[index];
        made[index] = _add_part(app, part.kind, part.x, part.y, part.turn, part.mirror, part.number, part.value, nullptr);
    }
    for (uint32_t index = 0; index < PYCO_COUNT_OF(CIRCUIT_WIRES); index++)
    {
        const link_t &link = CIRCUIT_WIRES[index];
        _wire(app, made[link.from], link.from_pin, made[link.to], link.to_pin);
    }
    app->view = {}; // fitted once the view knows its room
}

// ---- the window ----------------------------------------------------------------------------------

static uint32_t _builtin(const char *name)
{
    uint32_t index = 0;
    ui::icon_index(ui::builtin_icons(), name, &index);
    return index;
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
    ui::toolbar_separator(frame);
    if (ui::toolbar_button(frame, {.label = "Turn", .shortcut = "R", .show_label = true}))
    {
        _turn_selection(app, false);
    }
    if (ui::toolbar_button(frame, {.label = "Mirror", .shortcut = "X", .show_label = true}))
    {
        _turn_selection(app, true);
    }
    if (ui::toolbar_button(frame, {.label = "Delete", .shortcut = "Delete", .set = &ui::builtin_icons(), .icon = _builtin("trash")}))
    {
        _delete_selection(app);
    }
    ui::toolbar_separator(frame);
    bool pen = app->pen;
    bool probing = app->probing;
    ui::toolbar_toggle(frame, {.label = "Pen", .shortcut = "W", .show_label = true}, &app->pen);
    ui::toolbar_toggle(frame, {.label = "Probe", .shortcut = "P", .show_label = true}, &app->probing);
    // one tool at a time: the one just taken puts the other down
    app->probing = app->pen && !pen ? false : app->probing;
    app->pen = app->probing && !probing ? false : app->pen;
    ui::toolbar_toggle(frame, {.label = "Trace net", .shortcut = "T", .show_label = true}, &app->tracing);
    ui::toolbar_separator(frame);
    ui::toolbar_toggle(frame, {.label = "Snap", .show_label = true}, &app->snap);
    ui::toolbar_toggle(frame, {.label = "Guides", .show_label = true}, &app->guides);
    ui::toolbar_toggle(frame, {.label = "Overview", .show_label = true}, &app->overview);
    ui::end_toolbar(frame);
}

// The add menu, asked at a point of the schematic - from the ground's menu, a double click there, or a
// wire let go on the ground, whose pin the new part comes connected to.
static void _ask_add(ui::builder_t frame, app_t *app, float64_t x, float64_t y, uint64_t from)
{
    app->add_x = x;
    app->add_y = y;
    app->add_from = from;
    ui::open_popup_at(frame, "add part", ui::diagram_to_screen(app->view, x, y));
}

// Is a point the schematic's ground - nothing the last frame drew there but wires? The view tells a
// connection let go over anything that took nothing; the add menu is offered on the ground alone.
static bool _on_ground(ui::builder_t frame, const app_t &app, float64_t x, float64_t y)
{
    ui::diagram_hit_t hit = {};
    return !ui::diagram_hit_at(frame, app.view, x, y, 0.0f, &hit) || hit.element == diagram::element_t::wire;
}

// A part from the add menu: centred where it was asked, or, asked by a wire let go, its first pin where
// the wire was let go and the wire's pin connected to it - one step.
static void _add_from_menu(app_t *app, part_kind_t kind)
{
    list_t<diagram::edit_t> edits = {};
    list_init(&edits, allocator_temporary());
    const part_shape_t &shape = PARTS[(uint32_t)kind];
    vector2_t size = app->sizes[(uint32_t)kind];
    bool connects = app->add_from && diagram::element(app->graph, app->add_from) == diagram::element_t::port;
    float64_t x = _on_grid(app->add_x - (float64_t)size.x * 0.5);
    float64_t y = _on_grid(app->add_y - (float64_t)size.y * 0.5);
    if (connects)
    {
        diagram::node_description_t unturned = {};
        unturned.width = size.x;
        unturned.height = size.y;
        diagram::port_description_t first = {};
        first.side = shape.pins[0].side;
        first.placement = diagram::placement_t::at;
        diagram::port_place_t at = diagram::place(unturned, first, diagram::flow_t::across, (float64_t)shape.pins[0].offset);
        x = _on_grid(app->add_x - at.x);
        y = _on_grid(app->add_y - at.y);
    }
    diagram::node_t made = _add_part(app, kind, x, y, rotation_t::none, false, 0, nullptr, &edits);
    if (connects)
    {
        diagram::connect(&app->graph, diagram::endpoint_t{app->add_from}, diagram::endpoint_t{diagram::port(app->graph, made, shape.pins[0].name).id}, diagram::shape_t::orthogonal, &edits);
    }
    _record(app, edits.data, edits.length);
    diagram::clear_selection(&app->graph);
    diagram::select(&app->graph, &made.id, 1);
    diagram::set_active(&app->graph, made.id);
    char designator[16];
    snprintf(app->message, sizeof(app->message), "%s added", _designator(*_part(*app, made.id), designator, sizeof(designator)));
}

// **The probe's marker**, shown: on its wire at its distance along it,
// so it rides the wire in the frame a part is dragged, upright at the interface's size, naming its net.
// Declared after the parts, a marker on a wire's place: a routed wire's route is its records', which a
// held move has changed before anything is placed, but a wire drawn from its ports reads them as this
// frame placed them. Dragged, it slides along the wires: the point under the pointer asked of what the
// last frame drew.
static void _probe(ui::builder_t frame, app_t *app)
{
    if (!app->probe.wire || diagram::element(app->graph, app->probe.wire) != diagram::element_t::wire)
    {
        app->probe = {};
        app->probe_name[0] = 0;
        return;
    }
    _net_name(*app, app->probe.wire, app->probe_name, sizeof(app->probe_name));
    const ui::theme_t &tokens = ui::theme(frame);
    ui::diagram_marker_options_t marker = {};
    marker.box = {.id = "probe",
                  .direction = ui::direction_t::row,
                  .gap = ui::points(5.0f),
                  .padding = ui::edges(8.0f, 3.0f),
                  .align_y = ui::alignment_t::center,
                  .style = {.fill = ui::solid(tokens.background_raised), .border = ui::solid(tokens.accent), .border_width = ui::pixels(1.0f), .corner_radius = ui::pill()}};
    marker.wire = {app->probe.wire};
    marker.along = app->probe.along;
    marker.align_x = ui::alignment_t::center;
    marker.align_y = ui::alignment_t::center;
    marker.item.drag = true;
    marker.item.cursor = application::cursor_t::pointer;
    marker.upright = true;
    ui::item_t held = ui::begin_diagram_marker(frame, &app->view, marker);
    ui::box(frame, {.width = ui::fixed(7.0f), .height = ui::fixed(7.0f), .style = {.fill = ui::solid(tokens.accent), .corner_radius = ui::pill()}});
    ui::text(frame, app->probe_name);
    ui::end_diagram_marker(frame, &app->view);
    if (held.dragging)
    {
        float64_t x = 0.0;
        float64_t y = 0.0;
        ui::diagram_from_screen(app->view, ui::pointer(frame), &x, &y);
        ui::diagram_hit_t hit = {};
        if (ui::diagram_hit_at(frame, app->view, x, y, ui::DIAGRAM_WIRE_GRAB, &hit) && hit.element == diagram::element_t::wire)
        {
            app->probe = {hit.id, hit.along};
        }
    }
    app->probe_way = _probe_way(frame, *app); // where it stands as the view draws this frame: the traced net's way
}

static void _selftest_read(ui::builder_t frame, app_t *app);

static void _diagram(ui::builder_t frame, app_t *app)
{
    const ui::theme_t &tokens = ui::theme(frame);
    for (uint32_t supply = 0; supply < SUPPLY_COUNT; supply++)
    {
        app->supply_colors[supply] = _supply_color(tokens, supply);
    }
    ui::diagram_options_t options = {};
    options.interactions = ui::DIAGRAM_INTERACTIVE;
    options.ground = ui::diagram_ground_t::dots;
    options.grid = GRID;
    options.flow = FLOW;
    options.snap = app->snap;
    options.guides = app->guides;
    options.overview = app->overview;
    options.wire_shape = diagram::shape_t::orthogonal;
    options.tool = app->probing ? ui::diagram_tool_t::app : (app->pen ? ui::diagram_tool_t::wire : ui::diagram_tool_t::select);
    options.overlaps.wires = true;
    options.hops = true;
    options.dots = true;
    options.jobs = app->jobs;
    options.wire_look = _wire_look;
    options.user_data = app;
    options.box = {.id = "schematic", .width = ui::grow(), .height = ui::grow()};
    app->view_box = ui::id(frame, "schematic");
    ui::diagram_event_t event = ui::begin_diagram(frame, &app->view, &app->graph, options);
    uint32_t count = 0;
    const uint64_t *seen = ui::diagram_seen(app->view, &count);
    for (uint32_t index = 0; index < count; index++)
    {
        diagram::node_t node = {seen[index]};
        const part_t *part = _part(*app, node.id);
        if (!part)
        {
            continue;
        }
        const part_shape_t &shape = PARTS[(uint32_t)part->kind];
        ui::diagram_detail_t detail = ui::begin_diagram_node(frame, &app->view, node, {.figures = &app->symbols, .icon = app->icons[(uint32_t)part->kind]});
        if (detail == ui::diagram_detail_t::none)
        {
            continue;
        }
        if (shape.prefix)
        {
            char designator[16];
            ui::diagram_label(frame, &app->view, _designator(*part, designator, sizeof(designator)),
                              {.side = shape.designator.side, .offset = shape.designator.offset, .gap = LABEL_GAP, .id = "designator", .key = 1});
        }
        ui::diagram_label(frame, &app->view, part->value, {.side = shape.value_label.side, .offset = shape.value_label.offset, .gap = LABEL_GAP, .id = "value", .key = 2});
        ui::end_diagram_node(frame, &app->view);
    }
    _probe(frame, app);
    ui::end_diagram(frame, &app->view);
    app->event = event;
    if (app->test)
    {
        _selftest_read(frame, app);
    }

    // what the view did, and what the app does with it
    if (event.committed)
    {
        _record(app, event.edits, event.edit_count);
    }
    if (event.pasted)
    {
        _pasted(app, event);
    }
    if (event.selection_changed)
    {
        _select_net(app);
    }
    if (app->probing && event.pressed.element != diagram::element_t::none && event.pressed_button == ui::POINTER_BUTTON_LEFT)
    {
        // the app's tool: a press on a wire puts the probe there, on anything else of the diagram's nothing
        if (event.pressed.element == diagram::element_t::wire)
        {
            app->probe = {event.pressed.id, event.pressed.along};
        }
    }
    if (event.context_menu && event.wire.id)
    {
        app->menu_wire = event.wire.id;
        ui::open_popup_at(frame, "wire menu", ui::diagram_to_screen(app->view, event.x, event.y));
    }
    else if (event.context_menu && !event.node.id)
    {
        _ask_add(frame, app, event.x, event.y, 0);
    }
    else if (event.context_menu)
    {
        ui::open_popup_at(frame, "part menu", ui::diagram_to_screen(app->view, event.x, event.y));
    }
    if (event.double_clicked)
    {
        _ask_add(frame, app, event.x, event.y, 0);
    }
    if (event.wire_dropped && _on_ground(frame, *app, event.x, event.y))
    {
        _ask_add(frame, app, event.x, event.y, event.dropped_from.id);
    }
    app->add_shown = ui::is_popup_open(frame, "add part");
    if (ui::begin_popup(frame, "add part"))
    {
        ui::text_muted(frame, app->add_from ? "Add and connect" : "Add a part");
        for (uint32_t kind = 0; kind < (uint32_t)part_kind_t::count; kind++)
        {
            if (ui::menu_item(frame, PARTS[kind].title))
            {
                _add_from_menu(app, (part_kind_t)kind);
            }
        }
        ui::end_popup(frame);
    }
    // **a wire's menu**: an orthogonal wire's route kept - owned as the router drew it - and a run the
    // person drew routed again, each one step
    app->wire_menu_rows[0] = 0;
    app->wire_menu_rows[1] = 0;
    if (ui::begin_popup(frame, "wire menu"))
    {
        diagram::wire_description_t wire = {};
        bool known = diagram::describe(app->graph, diagram::wire_t{app->menu_wire}, &wire);
        if (known && wire.shape == diagram::shape_t::orthogonal)
        {
            bool keep = ui::menu_item(frame, "Keep this route");
            app->wire_menu_rows[0] = ui::element_id(frame, ui::last(frame));
            list_t<diagram::route_point_t> route = {};
            list_init(&route, allocator_temporary());
            if (keep && ui::diagram_wire_route(frame, app->view, diagram::wire_t{wire.id}, &route) && route.length >= 2)
            {
                list_t<diagram::edit_t> edits = {};
                list_init(&edits, allocator_temporary());
                diagram::own(&app->graph, diagram::wire_t{wire.id}, route.data + 1, route.length - 2, &edits);
                _record(app, edits.data, edits.length);
            }
        }
        if (known && wire.shape == diagram::shape_t::straight)
        {
            bool route = ui::menu_item(frame, "Route automatically");
            app->wire_menu_rows[1] = ui::element_id(frame, ui::last(frame));
            if (route)
            {
                list_t<diagram::edit_t> edits = {};
                list_init(&edits, allocator_temporary());
                diagram::release(&app->graph, diagram::wire_t{wire.id}, diagram::shape_t::orthogonal, &edits);
                _record(app, edits.data, edits.length);
            }
        }
        if (ui::menu_item(frame, "Delete"))
        {
            _delete_selection(app);
        }
        ui::end_popup(frame);
    }
    if (ui::begin_popup(frame, "part menu"))
    {
        if (ui::menu_item(frame, "Turn", "R"))
        {
            _turn_selection(app, false);
        }
        if (ui::menu_item(frame, "Mirror", "X"))
        {
            _turn_selection(app, true);
        }
        if (ui::menu_item(frame, "Delete"))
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
    ui::statusbar_item(frame, ui::format(frame, "%u parts, %u wires", nodes, wires), ui::statusbar_item_kind_t::accent);
    ui::statusbar_item(frame, ui::format(frame, "%u selected", selected));
    if (app->probing || app->probe.wire)
    {
        ui::statusbar_item(frame, app->probe.wire ? ui::format(frame, app->tracing ? "probe: %s, traced" : "probe: %s", app->probe_name) : "probe: press a wire");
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

// The chords that are the app's. Undo and redo on an item round the whole window, so they reach it from
// wherever the keyboard is; R, X and P on an item round the view, so they reach it from the canvas - the
// view's own chords routed first, innermost first, these after them.
static const ui::chord_t UNDO = {application::key_t::z, COMMAND};
static const ui::chord_t REDO = {application::key_t::z, COMMAND | application::MODIFIER_SHIFT};
static const ui::chord_t APP_CHORDS[2] = {UNDO, REDO};
static const ui::chord_t TURN = {application::key_t::r, 0};
static const ui::chord_t MIRROR = {application::key_t::x, 0};
static const ui::chord_t PROBE = {application::key_t::p, 0};
static const ui::chord_t PEN = {application::key_t::w, 0};
static const ui::chord_t TRACE = {application::key_t::t, 0};
static const ui::chord_t LEAVE = {application::key_t::escape, 0}; // the pen put down: the view's own Escape, a drawing's, routed first
static const ui::chord_t PART_CHORDS[6] = {TURN, MIRROR, PROBE, PEN, TRACE, LEAVE};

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
    _toolbar(frame, app);
    ui::item_t parts = ui::begin_item(frame, {.id = "parts", .width = ui::grow(), .height = ui::grow()}, {.keys = PART_CHORDS, .key_count = app->pen ? 6u : 5u});
    if (ui::key(parts, TURN))
    {
        _turn_selection(app, false);
    }
    if (ui::key(parts, MIRROR))
    {
        _turn_selection(app, true);
    }
    if (ui::key(parts, PROBE))
    {
        app->probing = !app->probing;
        app->pen = app->probing ? false : app->pen;
    }
    if (ui::key(parts, PEN))
    {
        app->pen = !app->pen;
        app->probing = app->pen ? false : app->probing;
    }
    if (ui::key(parts, TRACE))
    {
        app->tracing = !app->tracing;
    }
    if (ui::key(parts, LEAVE))
    {
        app->pen = false; // Escape with no drawing under way: back to select
    }
    _diagram(frame, app);
    ui::end_box(frame); // the parts' item
    _statusbar(frame, app);
    ui::end_box(frame); // the window
}

// ---- the selftest ----------------------------------------------------------------------------------
// The gestures through the whole real chain: a pushed SDL event, application's translation, the ui's
// poll hook, the resolve. A press, each motion and the release go on frames of their own, and every
// motion carries its deltas. On a scene of its own at a zoom of 1: R1 and R2 wired across with R3
// standing between them, and C1 unwired below R2. The routes are checked against a router of the app's
// own, routed through the graph's door with the view's options - which the view routes the same, to the
// bit - and what the view drew is read in the frame after it drew it (_selftest_read).

struct point_t
{
    float64_t x, y;
    bool present;
};

constexpr uint32_t WIRE_POINTS = 5;                  // a watched wire's route read at its ends and between
constexpr uint32_t UNDO_BASE = 61;                   // the frame Command Z begins at
constexpr uint32_t PEN_BASE = UNDO_BASE + 4 * 6 + 4; // ... and the pen's gestures
constexpr uint32_t GUIDES_BASE = PEN_BASE + 66;      // ... and the guides'
constexpr uint32_t LOOKS_BASE = GUIDES_BASE + 26;    // ... and each wire's own look
constexpr uint32_t LOOKED_WIRES = 5;                 // the wires whose drawn look is read
constexpr uint32_t KEPT_POINTS = 16;                 // a route kept by the wire's menu, at most

struct selftest_t
{
    uint32_t checks;
    uint32_t failures;
    uint32_t step;
    bool finished;
    vector2_t pointer; // where the pushed pointer is, window points
    diagram::router_t router;
    uint64_t r1, r2, r3, c1, d1;
    uint64_t first_wire, second_wire;
    list_t<diagram::route_point_t> first_route; // the scene's route of the first wire, kept to the bit
    diagram::node_description_t r2_before, d1_before;
    diagram::port_place_t pins_before[2][3]; // R2's and D1's pins before X
    uint64_t active_before;                  // the selection's active before the probe's press
    uint32_t undo_presses;
    // what the frame before drew, read in this one's declaration
    uint64_t watched;      // a part: its pins' marks and its labels' points
    uint64_t watched_wire; // a wire: the points of its drawn route at fifths of `watched_length` along it
    float64_t watched_length;
    uint32_t overlaps;
    point_t pins[3];
    point_t designator, value;
    point_t wire_points[WIRE_POINTS];
    point_t marker, marker_on_wire; // the probe's middle, and its wire's point at its distance
    point_t menu_rows[2];           // the wire's menu's rows' middles - "Keep this route", "Route automatically" - window points
    // the pen's
    diagram::route_point_t kept[KEPT_POINTS]; // the route the router drew of the wire its menu keeps, from R2.2
    diagram::route_point_t part_at;           // a part's corner before a gesture
    diagram::route_point_t aim_from, aim_to;  // ... and a drag of it, points of the diagram
    uint32_t kept_count;
    uint32_t wires_before, elements_before, steps_before; // the graph and its history as a drawing began
    // each wire's own look: the look the frame before drew each watched wire in
    uint32_t look_count;
    uint64_t looked[LOOKED_WIRES];
    ui::diagram_wire_look_t looks[LOOKED_WIRES];
    bool looks_drawn[LOOKED_WIRES];
};

static void _check(selftest_t *test, bool ok, const char *what)
{
    test->checks++;
    if (!ok)
    {
        test->failures++;
        log_error("schematic selftest: %s", what);
    }
}

// A rectangle the frame recorded, window pixels, as a point of the diagram: its corner or its middle.
static point_t _units(const app_t &app, const ui::element_result_t &result, bool middle)
{
    point_t point = {};
    vector2_t at = {result.rectangle.x + (middle ? result.rectangle.width * 0.5f : 0.0f), result.rectangle.y + (middle ? result.rectangle.height * 0.5f : 0.0f)};
    ui::diagram_from_screen(app.view, {at.x / app.points_scale, at.y / app.points_scale}, &point.x, &point.y);
    point.present = result.present;
    return point;
}

// The distance along the watched wire its point `index` is read at: its ends, a hair inside the far one,
// and between them.
static float64_t _watched_along(const selftest_t &test, uint32_t index) { return (test.watched_length - 1.0e-7) * (float64_t)index / (float64_t)(WIRE_POINTS - 1); }

static void _selftest_read(ui::builder_t frame, app_t *app)
{
    selftest_t *test = app->test;
    list_t<diagram::overlap_t> overlaps = {};
    list_init(&overlaps, allocator_temporary());
    ui::diagram_overlaps(frame, app->view, &overlaps);
    test->overlaps = overlaps.length;
    // the view's names for what it declares in the canvas's content: a pin's mark, a label's point, a marker
    uint64_t content = ui::child_id(ui::child_id(app->view_box, "canvas"), "content");
    for (uint32_t index = 0; index < 3; index++)
    {
        test->pins[index] = {};
    }
    test->designator = {};
    test->value = {};
    if (test->watched)
    {
        list_t<diagram::port_t> pins = {};
        list_init(&pins, allocator_temporary());
        diagram::ports_of(app->graph, diagram::node_t{test->watched}, &pins);
        for (uint32_t index = 0; index < pins.length && index < 3; index++)
        {
            test->pins[index] = _units(*app, ui::element_result(frame, ui::child_id(content, "port", pins.data[index].id)), true);
        }
        test->designator = _units(*app, ui::element_result(frame, ui::child_id(content, "designator", hash_combine(test->watched, 1))), false);
        test->value = _units(*app, ui::element_result(frame, ui::child_id(content, "value", hash_combine(test->watched, 2))), false);
    }
    for (uint32_t index = 0; index < WIRE_POINTS; index++)
    {
        point_t *point = &test->wire_points[index];
        *point = {};
        if (test->watched_wire)
        {
            point->present = ui::diagram_wire_point(frame, app->view, diagram::wire_t{test->watched_wire}, _watched_along(*test, index), &point->x, &point->y);
        }
    }
    // the wire's menu's rows as the frame before declared them - the ids still that frame's here - in window points
    for (uint32_t row = 0; row < 2; row++)
    {
        ui::element_result_t result = app->wire_menu_rows[row] ? ui::element_result(frame, app->wire_menu_rows[row]) : ui::element_result_t{};
        test->menu_rows[row] = {(result.rectangle.x + result.rectangle.width * 0.5f) / app->points_scale, (result.rectangle.y + result.rectangle.height * 0.5f) / app->points_scale, result.present};
    }
    for (uint32_t index = 0; index < test->look_count; index++)
    {
        test->looks[index] = {};
        test->looks_drawn[index] = ui::diagram_wire_drawn(frame, app->view, diagram::wire_t{test->looked[index]}, &test->looks[index]);
    }
    test->marker = _units(*app, ui::element_result(frame, ui::child_id(content, "probe")), true);
    test->marker_on_wire = {};
    if (app->probe.wire)
    {
        test->marker_on_wire.present = ui::diagram_wire_point(frame, app->view, diagram::wire_t{app->probe.wire}, app->probe.along, &test->marker_on_wire.x, &test->marker_on_wire.y);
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

#if defined(__APPLE__)
constexpr SDL_Keymod COMMAND_KEY = SDL_KMOD_LGUI;
#else
constexpr SDL_Keymod COMMAND_KEY = SDL_KMOD_LCTRL;
#endif

static vector2_t _at(const app_t &app, float64_t x, float64_t y) { return ui::diagram_to_screen(app.view, x, y); }

static diagram::port_place_t _pin_place(const app_t &app, uint64_t node, const char *name)
{
    diagram::port_place_t placed = {};
    diagram::place(app.graph, diagram::port(app.graph, diagram::node_t{node}, name), diagram::flow_t::across, &placed);
    return placed;
}

static vector2_t _pin_at(const app_t &app, uint64_t node, const char *name)
{
    diagram::port_place_t placed = _pin_place(app, node, name);
    return _at(app, placed.x, placed.y);
}

static diagram::node_description_t _part_record(const app_t &app, uint64_t node)
{
    diagram::node_description_t record = {};
    diagram::describe(app.graph, diagram::node_t{node}, &record);
    return record;
}

static vector2_t _middle_of(const app_t &app, uint64_t node)
{
    diagram::node_description_t record = {};
    diagram::describe(app.graph, diagram::node_t{node}, &record);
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
        length += fabs(points[index + 1].x - points[index].x) + fabs(points[index + 1].y - points[index].y); // orthogonal: one of the two is 0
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

// Does a point stand on a route - on one of its segments, within a hair?
static bool _on_route(const diagram::route_point_t *points, uint32_t count, float64_t x, float64_t y)
{
    for (uint32_t index = 0; index + 1 < count; index++)
    {
        diagram::route_point_t a = points[index];
        diagram::route_point_t b = points[index + 1];
        bool across = fabs(a.y - b.y) < 1.0e-9 && fabs(y - a.y) < 1.0e-6 && x >= minimum(a.x, b.x) - 1.0e-6 && x <= maximum(a.x, b.x) + 1.0e-6;
        bool down = fabs(a.x - b.x) < 1.0e-9 && fabs(x - a.x) < 1.0e-6 && y >= minimum(a.y, b.y) - 1.0e-6 && y <= maximum(a.y, b.y) + 1.0e-6;
        if (across || down)
        {
            return true;
        }
    }
    return false;
}

static bool _on_the_grid(const diagram::port_place_t &placed) { return fmod(placed.x, (float64_t)GRID) == 0.0 && fmod(placed.y, (float64_t)GRID) == 0.0; }

static bool _near(point_t point, float64_t x, float64_t y, float64_t bound) { return point.present && fabs(point.x - x) <= bound && fabs(point.y - y) <= bound; }

// A device pixel either side, in units: what a drawn point stands within of the value's.
static float64_t _pixel(const app_t &app) { return 1.0 / ((float64_t)app.view.zoom * (float64_t)app.points_scale) + 1.0e-3; }

static bool _same_color(color_t one, color_t two) { return fabsf(one.r - two.r) < 1.0e-4f && fabsf(one.g - two.g) < 1.0e-4f && fabsf(one.b - two.b) < 1.0e-4f && fabsf(one.a - two.a) < 1.0e-4f; }

// **The schematic follows the theme**: the ground, the symbols and the wires stand at the look's tokens
// under the preset in force and under another, and the two differ. Then the preset in force again.
static void _check_look_follows(app_t *app, selftest_t *test)
{
    ui::theme_preset_t first = app->preset;
    ui::theme_preset_t other = first == ui::theme_preset_t::dark ? ui::theme_preset_t::light : ui::theme_preset_t::dark;
    const ui::theme_preset_t presets[3] = {first, other, first};
    color_t grounds[3] = {};
    for (uint32_t pass = 0; pass < 3; pass++)
    {
        ui::set_theme(app->panel, presets[pass]);
        ui::theme_t tokens = ui::theme_tokens(presets[pass]);
        ui::style_t ground = ui::theme_style(app->panel, "diagram.ground");
        ui::style_t symbol = ui::theme_style(app->panel, "diagram.symbol");
        ui::style_t wire = ui::theme_style(app->panel, "diagram.wire");
        grounds[pass] = ground.fill.color;
        _check(test, _same_color(ground.fill.color, tokens.background) && _same_color(ground.border.color, tokens.border), "the schematic's ground is not its preset's tokens");
        _check(test, _same_color(symbol.text.color, tokens.text) && _same_color(wire.border.color, tokens.success), "the symbols and the wires are not their preset's tokens");
    }
    _check(test, !_same_color(grounds[0], grounds[1]), "the schematic's ground did not change with the preset");
}

static void _selftest_scene(app_t *app, selftest_t *test)
{
    diagram::graph_clear(&app->graph);
    _stack_clear(&app->undo_stack);
    _stack_clear(&app->redo_stack);
    diagram::node_t r1 = _add_part(app, part_kind_t::resistor, 100.0, 100.0, rotation_t::none, false, 1, "10k", nullptr);
    diagram::node_t r3 = _add_part(app, part_kind_t::resistor, 250.0, 70.0, rotation_t::quarter, false, 3, "1k", nullptr);
    diagram::node_t r2 = _add_part(app, part_kind_t::resistor, 360.0, 100.0, rotation_t::none, false, 2, "4k7", nullptr);
    diagram::node_t c1 = _add_part(app, part_kind_t::capacitor, 360.0, 200.0, rotation_t::quarter, false, 1, "100n", nullptr);
    diagram::node_t d1 = _add_part(app, part_kind_t::led, 480.0, 180.0, rotation_t::none, false, 1, "red", nullptr);
    test->first_wire = _wire(app, r1, "2", r2, "1").id;
    test->r1 = r1.id;
    test->r2 = r2.id;
    test->r3 = r3.id;
    test->c1 = c1.id;
    test->d1 = d1.id;
    diagram::clear_selection(&app->graph);
    app->snap = true; // a move lands on the grid, and a drag of whole grids lands where the pointer puts it
    app->probe = {};
    app->probing = false;
    app->view = {};
    app->view.x = -20.0;
    app->view.y = -20.0;
    app->view.zoom = 1.0f;
}

// The wire on a part's pin in the circuit as _circuit made it, its parts in id order as CIRCUIT lists them.
static uint64_t _circuit_wire(const app_t &app, uint32_t part, const char *pin)
{
    uint32_t count = 0;
    const diagram::node_description_t *records = diagram::node_list(app.graph, &count);
    list_t<diagram::wire_t> wires = {};
    list_init(&wires, allocator_temporary());
    if (part < count)
    {
        diagram::wires_of(app.graph, diagram::endpoint_t{diagram::port(app.graph, diagram::node_t{records[part].id}, pin).id}, &wires);
    }
    return wires.length ? wires.data[0].id : 0;
}

// **The circuit as the program opens it**: every wire routed round the parts, nothing overlapping as it was
// drawn, and its nets named - by a power symbol, else by their first pin.
static void _check_circuit(app_t *app, selftest_t *test)
{
    _route(app, test);
    diagram::router_statistics_t statistics = diagram::router_statistics(test->router);
    _check(test, statistics.connectors == PYCO_COUNT_OF(CIRCUIT_WIRES) && statistics.unrouted == 0, "the circuit's wires are not all routed");
    _check(test, test->overlaps == 0, "the circuit as drawn overlaps");
    struct named_net_t
    {
        uint32_t part; // in CIRCUIT
        const char *pin;
        const char *name;
    };
    // the sensor's divider into +, the reference's into - with R2 on a +9V of its own, and the output into R4 alone: a
    // comparator, no feedback
    const named_net_t nets[9] = {{13, "+", "C1.1"}, {10, "2", "GND"}, {13, "-", "R1.1"}, {16, "1", "+9V"}, {13, "out", "R4.1"}, {6, "1", "+9V"}, {1, "1", "GND"}, {15, "1", "GND"}, {20, "k", "D1.k"}};
    for (uint32_t index = 0; index < PYCO_COUNT_OF(nets); index++)
    {
        char name[48] = {};
        uint64_t wire = _circuit_wire(*app, nets[index].part, nets[index].pin);
        _net_name(*app, wire, name, sizeof(name));
        _check(test, wire && strcmp(name, nets[index].name) == 0, "a net of the circuit is not named by its power symbol or its first pin");
    }
    // the light sensor: a part of its own kind, numbered among the resistors
    uint32_t count = 0;
    const diagram::node_description_t *records = diagram::node_list(app->graph, &count);
    const part_t *sensor = count > 10 ? _part(*app, records[10].id) : nullptr;
    char designator[16] = {};
    _check(test, sensor && sensor->kind == part_kind_t::ldr && strcmp(_designator(*sensor, designator, sizeof(designator)), "R6") == 0 && strcmp(sensor->value, "GL5528") == 0,
           "the circuit's light sensor is not R6, a GL5528");
}

// R2's and D1's pins where they stand, before X.
static void _keep_pins(const app_t &app, selftest_t *test)
{
    const uint64_t parts[2] = {test->r2, test->d1};
    for (uint32_t part = 0; part < 2; part++)
    {
        list_t<diagram::port_t> pins = {};
        list_init(&pins, allocator_temporary());
        diagram::ports_of(app.graph, diagram::node_t{parts[part]}, &pins);
        for (uint32_t index = 0; index < pins.length && index < 3; index++)
        {
            diagram::place(app.graph, pins.data[index], diagram::flow_t::across, &test->pins_before[part][index]);
        }
    }
}

// **Is the one wire on a part's pin a piece of a run standing at `expected`** - its stops from that pin, its bends' places
// and the far end's?
static bool _run_is(const app_t &app, uint64_t node, const char *pin, const diagram::route_point_t *expected, uint32_t count)
{
    diagram::port_t start = diagram::port(app.graph, diagram::node_t{node}, pin);
    list_t<diagram::wire_t> wires = {};
    list_init(&wires, allocator_temporary());
    diagram::wires_of(app.graph, diagram::endpoint_t{start.id}, &wires);
    list_t<diagram::wire_t> pieces = {};
    list_init(&pieces, allocator_temporary());
    diagram::run_t run = {};
    if (wires.length != 1 || !diagram::run_of(app.graph, wires.data[0], &pieces, &run) || pieces.length + 1 != count)
    {
        return false;
    }
    // its stops in its own order, from the end whose wire has the lower id - then read from the pin's end
    list_t<uint64_t> stops = {};
    list_init(&stops, allocator_temporary());
    list_push(&stops, run.from.id);
    for (uint32_t index = 0; index < pieces.length; index++)
    {
        diagram::wire_description_t piece = {};
        diagram::describe(app.graph, pieces.data[index], &piece);
        uint64_t last = stops.data[stops.length - 1];
        list_push(&stops, piece.from.id == last ? piece.to.id : piece.from.id);
    }
    bool reversed = stops.data[0] != start.id;
    bool same = true;
    for (uint32_t index = 0; same && index < count; index++)
    {
        uint64_t stop = stops.data[reversed ? count - 1 - index : index];
        diagram::route_point_t at = {};
        if (diagram::element(app.graph, stop) == diagram::element_t::port)
        {
            diagram::port_place_t placed = {};
            same = diagram::place(app.graph, diagram::port_t{stop}, diagram::flow_t::across, &placed);
            at = {placed.x, placed.y};
        }
        else
        {
            diagram::joint_description_t joint = {};
            same = diagram::describe(app.graph, diagram::joint_t{stop}, &joint);
            at = {joint.x, joint.y};
        }
        same = same && at.x == expected[index].x && at.y == expected[index].y;
    }
    return same;
}

// The graph's parts and joints, whatever they hold.
static uint32_t _elements(const app_t &app)
{
    list_t<uint64_t> held = {};
    list_init(&held, allocator_temporary());
    diagram::within(app.graph, -1.0e9, -1.0e9, 2.0e9, 2.0e9, false, &held);
    return held.length;
}

static uint32_t _wire_count(const app_t &app)
{
    uint32_t count = 0;
    diagram::wire_list(app.graph, &count);
    return count;
}

static void _press_key(application::window_t window, SDL_Scancode scancode, SDL_Keycode key, bool down) { _push_key(window, scancode, key, SDL_KMOD_NONE, down); }

static void _selftest_step(app_t *app, selftest_t *test)
{
    application::window_t window = app->window;
    switch (test->step)
    {
    case 0:
        _check(test, app->look_loaded, "the look did not load whole");
        break;
    case 4:
        _check_circuit(app, test);
        _selftest_scene(app, test);
        break;
    case 8:
    {
        // the scene as routed: the wire round R3, ending at its two pins, nothing overlapping, no mark
        _route(app, test);
        uint32_t count = 0;
        const diagram::route_point_t *route = diagram::routed(test->router, test->first_wire, &count);
        diagram::port_place_t from = _pin_place(*app, test->r1, "2");
        diagram::port_place_t to = _pin_place(*app, test->r2, "1");
        _check(test, count >= 2 && route[0].x == from.x && route[0].y == from.y && route[count - 1].x == to.x && route[count - 1].y == to.y, "the first wire's route does not end at R1.2 and R2.1");
        _check(test, count > 2, "the first wire ran straight through R3");
        list_init(&test->first_route, app->allocator);
        for (uint32_t index = 0; index < count; index++)
        {
            list_push(&test->first_route, route[index]);
        }
        uint32_t marks = 0;
        diagram::route_marks(test->router, &marks);
        _check(test, marks == 0, "the scene has a mark before any net parts or crosses");
        _check(test, test->overlaps == 0, "the scene as drawn overlaps");
        // 1. a drag: R2 pressed at its middle and moved 40 x 20 points at a zoom of 1 - its wire routed again
        diagram::describe(app->graph, diagram::node_t{test->r2}, &test->r2_before);
        _push_motion(window, &test->pointer, _middle_of(*app, test->r2), false);
        break;
    }
    case 9:
        _push_button(window, test->pointer, true);
        break;
    case 10:
        _push_motion(window, &test->pointer, {test->pointer.x + 20.0f, test->pointer.y + 10.0f}, true);
        break;
    case 11:
        _push_motion(window, &test->pointer, {test->pointer.x + 20.0f, test->pointer.y + 10.0f}, true);
        break;
    case 12:
        _push_button(window, test->pointer, false);
        break;
    case 14:
    {
        diagram::node_description_t after = {};
        diagram::describe(app->graph, diagram::node_t{test->r2}, &after);
        _check(test, after.x == test->r2_before.x + 40.0 && after.y == test->r2_before.y + 20.0, "R2 dragged 40 x 20 points at a zoom of 1 did not move 40 x 20 units");
        _route(app, test);
        uint32_t count = 0;
        const diagram::route_point_t *route = diagram::routed(test->router, test->first_wire, &count);
        diagram::port_place_t to = _pin_place(*app, test->r2, "1");
        _check(test, count >= 2 && route[count - 1].x == to.x && route[count - 1].y == to.y, "the dragged part's wire was not routed to its pin where it stands");
        _check(test, count != test->first_route.length || memcmp(route, test->first_route.data, sizeof(diagram::route_point_t) * count) != 0, "the drag left the wire's route as it was");
        test->watched_wire = test->first_wire;
        test->watched_length = _length(route, count);
        break;
    }
    case 16:
    {
        // what the view drew is the route the app's router made, point for point along it - to R2.1 where it stands
        _route(app, test);
        uint32_t route_count = 0;
        const diagram::route_point_t *route = diagram::routed(test->router, test->first_wire, &route_count);
        bool drawn = route_count >= 2;
        for (uint32_t index = 0; index < WIRE_POINTS; index++)
        {
            diagram::route_point_t expected = _along(route, route_count, _watched_along(*test, index));
            drawn = drawn && _near(test->wire_points[index], expected.x, expected.y, 1.0e-6);
        }
        _check(test, drawn, "the wire the view drew after the drag is not the router's route");
        _check(test, test->overlaps == 0, "after the drag the schematic as drawn overlaps");
        uint32_t count = 0;
        const uint64_t *selected = diagram::selection(app->graph, &count);
        _check(test, count == 1 && selected[0] == test->r2, "the dragged part is not the selection");
        // 2. R: the selection - R2 and D1, shift-clicked into it - each turned a quarter about its middle
        _push_motion(window, &test->pointer, _middle_of(*app, test->d1), false);
        break;
    }
    case 17:
        _push_key(window, SDL_SCANCODE_LSHIFT, SDLK_LSHIFT, SDL_KMOD_LSHIFT, true);
        break;
    case 18:
        _push_button(window, test->pointer, true);
        break;
    case 19:
        _push_button(window, test->pointer, false);
        break;
    case 20:
        _push_key(window, SDL_SCANCODE_LSHIFT, SDLK_LSHIFT, SDL_KMOD_NONE, false);
        break;
    case 22:
    {
        uint32_t count = 0;
        const uint64_t *selected = diagram::selection(app->graph, &count);
        _check(test, count == 2 && selected[0] == test->r2 && selected[1] == test->d1, "a shift-click did not add D1 to the selection");
        test->watched = test->r2;
        diagram::describe(app->graph, diagram::node_t{test->r2}, &test->r2_before);
        diagram::describe(app->graph, diagram::node_t{test->d1}, &test->d1_before);
        _press_key(window, SDL_SCANCODE_R, SDLK_R, true);
        break;
    }
    case 23:
        _press_key(window, SDL_SCANCODE_R, SDLK_R, false);
        break;
    case 26:
    {
        diagram::node_description_t after = {};
        diagram::describe(app->graph, diagram::node_t{test->r2}, &after);
        // a 60 x 20 resistor about its middle: 20 x 60, its corner 20 right and 20 up, on the grid
        _check(test, after.turn == rotation_t::quarter && !after.mirror, "R did not turn the selected part a quarter");
        _check(test, after.x == test->r2_before.x + 20.0 && after.y == test->r2_before.y - 20.0, "R did not turn the part about its middle");
        _check(test, after.width == 20.0f && after.height == 60.0f, "the turned part's footprint was not written back turned");
        // each pin's mark where place() puts it, and each label at its side's point and its gap out of it
        list_t<diagram::port_t> pins = {};
        list_init(&pins, allocator_temporary());
        diagram::ports_of(app->graph, diagram::node_t{test->r2}, &pins);
        float64_t bound = _pixel(*app);
        bool pins_placed = pins.length == 2;
        for (uint32_t index = 0; index < pins.length && index < 3; index++)
        {
            diagram::port_place_t placed = {};
            diagram::place(app->graph, pins.data[index], diagram::flow_t::across, &placed);
            pins_placed = pins_placed && _near(test->pins[index], placed.x, placed.y, bound) && _on_the_grid(placed);
        }
        _check(test, pins_placed, "the turned part's pins are not drawn where place() puts them, on the grid");
        diagram::port_description_t label = {};
        label.placement = diagram::placement_t::at;
        label.side = diagram::side_t::top; // the designator's side unturned: the right as drawn, a quarter on
        diagram::port_place_t top = diagram::place(after, label, diagram::flow_t::across, 30.0);
        label.side = diagram::side_t::bottom;
        diagram::port_place_t bottom = diagram::place(after, label, diagram::flow_t::across, 30.0);
        _check(test, top.side == diagram::side_t::right && bottom.side == diagram::side_t::left, "a quarter turn did not take the labels' sides round");
        _check(test, _near(test->designator, top.x + LABEL_GAP, top.y, bound) && _near(test->value, bottom.x - LABEL_GAP, bottom.y, bound), "the turned part's labels do not stand where place() puts them");
        _route(app, test);
        uint32_t count = 0;
        const diagram::route_point_t *route = diagram::routed(test->router, test->first_wire, &count);
        diagram::port_place_t to = _pin_place(*app, test->r2, "1");
        _check(test, count >= 2 && route[count - 1].x == to.x && route[count - 1].y == to.y, "the turned part's wire was not routed to its pin");
        // a 40 x 30 LED about its middle lands half a grid off it: its corner put back on the grid, and its pins
        diagram::node_description_t led = {};
        diagram::describe(app->graph, diagram::node_t{test->d1}, &led);
        _check(test, led.turn == rotation_t::quarter && led.x == test->d1_before.x + 10.0 && led.y == test->d1_before.y, "R did not turn the LED about its middle, on the grid");
        _check(test, _on_the_grid(_pin_place(*app, test->d1, "a")) && _on_the_grid(_pin_place(*app, test->d1, "k")), "the turned LED's pins are off the grid");
        // 3. X: the two mirrored left to right as they stand - every pin across its part's middle, nothing moved
        _keep_pins(*app, test);
        _press_key(window, SDL_SCANCODE_X, SDLK_X, true);
        break;
    }
    case 27:
        _press_key(window, SDL_SCANCODE_X, SDLK_X, false);
        break;
    case 30:
    {
        const uint64_t parts[2] = {test->r2, test->d1};
        bool mirrored = true;
        for (uint32_t part = 0; part < 2; part++)
        {
            diagram::node_description_t record = {};
            diagram::describe(app->graph, diagram::node_t{parts[part]}, &record);
            mirrored = mirrored && record.turn == rotation_t::three_quarters && record.mirror;
            list_t<diagram::port_t> pins = {};
            list_init(&pins, allocator_temporary());
            diagram::ports_of(app->graph, diagram::node_t{parts[part]}, &pins);
            for (uint32_t index = 0; index < pins.length && index < 3; index++)
            {
                diagram::port_place_t placed = {};
                diagram::place(app->graph, pins.data[index], diagram::flow_t::across, &placed);
                const diagram::port_place_t &before = test->pins_before[part][index];
                mirrored = mirrored && placed.x == 2.0 * (record.x + record.width * 0.5) - before.x && placed.y == before.y;
            }
        }
        _check(test, mirrored, "X did not mirror the parts left to right as they stand");
        diagram::node_description_t after = {};
        diagram::describe(app->graph, diagram::node_t{test->r2}, &after);
        float64_t bound = _pixel(*app);
        diagram::port_description_t label = {};
        label.placement = diagram::placement_t::at;
        label.side = diagram::side_t::top;
        diagram::port_place_t top = diagram::place(after, label, diagram::flow_t::across, 30.0);
        _check(test, top.side == diagram::side_t::left && _near(test->designator, top.x - LABEL_GAP, top.y, bound), "the mirrored part's designator did not cross to its other side");
        list_t<diagram::port_t> pins = {};
        list_init(&pins, allocator_temporary());
        diagram::ports_of(app->graph, diagram::node_t{test->r2}, &pins);
        bool drawn = pins.length == 2;
        for (uint32_t index = 0; index < pins.length; index++)
        {
            diagram::port_place_t placed = {};
            diagram::place(app->graph, pins.data[index], diagram::flow_t::across, &placed);
            drawn = drawn && _near(test->pins[index], placed.x, placed.y, bound);
        }
        _check(test, drawn, "the mirrored part's pins are not drawn where place() puts them");
        test->watched = 0;
        test->watched_wire = 0;
        // 4. a connection: R1.2 dragged to C1.1 - a second wire on R1.2, one net parting at a dot
        _push_motion(window, &test->pointer, _pin_at(*app, test->r1, "2"), false);
        break;
    }
    case 31:
        _push_button(window, test->pointer, true);
        break;
    case 32:
    {
        vector2_t to = _pin_at(*app, test->c1, "1");
        _push_motion(window, &test->pointer, {(test->pointer.x + to.x) * 0.5f, (test->pointer.y + to.y) * 0.5f}, true);
        break;
    }
    case 33:
        _push_motion(window, &test->pointer, _pin_at(*app, test->c1, "1"), true);
        break;
    case 34:
        _push_button(window, test->pointer, false);
        break;
    case 37:
    {
        diagram::port_t c1_pin = diagram::port(app->graph, diagram::node_t{test->c1}, "1");
        list_t<diagram::wire_t> wires = {};
        list_init(&wires, allocator_temporary());
        diagram::wires_of(app->graph, diagram::endpoint_t{c1_pin.id}, &wires);
        _check(test, wires.length == 1, "a drag from R1.2 to C1.1 made no wire");
        test->second_wire = wires.length ? wires.data[0].id : 0;
        _route(app, test);
        uint32_t first_count = 0;
        uint32_t second_count = 0;
        const diagram::route_point_t *first = diagram::routed(test->router, test->first_wire, &first_count);
        list_t<diagram::route_point_t> first_kept = {};
        list_init(&first_kept, allocator_temporary());
        for (uint32_t index = 0; index < first_count; index++)
        {
            list_push(&first_kept, first[index]);
        }
        const diagram::route_point_t *second = diagram::routed(test->router, test->second_wire, &second_count);
        uint32_t mark_count = 0;
        const diagram::route_mark_t *marks = diagram::route_marks(test->router, &mark_count);
        bool parted = false;
        for (uint32_t index = 0; index < mark_count; index++)
        {
            const diagram::route_mark_t &mark = marks[index];
            parted = parted || (mark.kind == diagram::route_mark_kind_t::dot && _on_route(first_kept.data, first_kept.length, mark.x, mark.y) && _on_route(second, second_count, mark.x, mark.y));
        }
        _check(test, parted, "the second wire on R1.2 made no dot where the net parts");
        // 4. a click on the second wire: halfway along its route, its whole net selected
        diagram::route_point_t middle = _along(second, second_count, _length(second, second_count) * 0.5);
        _push_motion(window, &test->pointer, _at(*app, middle.x, middle.y), false);
        break;
    }
    case 38:
        _push_button(window, test->pointer, true);
        break;
    case 39:
        _push_button(window, test->pointer, false);
        break;
    case 41:
    {
        uint64_t expected[2] = {minimum(test->first_wire, test->second_wire), maximum(test->first_wire, test->second_wire)};
        uint32_t count = 0;
        const uint64_t *selected = diagram::selection(app->graph, &count);
        _check(test, count == 2 && selected[0] == expected[0] && selected[1] == expected[1], "a click on a wire did not select its whole net");
        test->active_before = diagram::active(app->graph);
        // 5. the probe: P, then a press on the first wire halfway along it
        _press_key(window, SDL_SCANCODE_P, SDLK_P, true);
        break;
    }
    case 42:
        _press_key(window, SDL_SCANCODE_P, SDLK_P, false);
        break;
    case 44:
    {
        _check(test, app->probing, "P did not take up the probe");
        _route(app, test);
        uint32_t count = 0;
        const diagram::route_point_t *route = diagram::routed(test->router, test->first_wire, &count);
        diagram::route_point_t middle = _along(route, count, _length(route, count) * 0.5);
        _push_motion(window, &test->pointer, _at(*app, middle.x, middle.y), false);
        break;
    }
    case 45:
        _push_button(window, test->pointer, true);
        break;
    case 46:
        _push_button(window, test->pointer, false);
        break;
    case 49:
    {
        // the probe on the net, named by its first pin - C1.1 before R1 and R2 - standing on its wire; the
        // press under the app's tool selected nothing
        list_t<uint64_t> net = {};
        list_init(&net, allocator_temporary());
        diagram::net(app->graph, test->first_wire, &net);
        bool on_net = false;
        for (uint32_t index = 0; index < net.length; index++)
        {
            on_net = on_net || (app->probe.wire && net.data[index] == app->probe.wire);
        }
        _check(test, on_net, "a press on a wire under the probe did not put it on that wire's net");
        _check(test, strcmp(app->probe_name, "C1.1") == 0, "the probe does not name its net by its first pin");
        uint32_t count = 0;
        diagram::selection(app->graph, &count);
        _check(test, count == 2 && diagram::active(app->graph) == test->active_before, "a press under the probe changed the selection");
        _check(test, test->marker.present && _near(test->marker, test->marker_on_wire.x, test->marker_on_wire.y, _pixel(*app) * 2.0), "the probe's marker does not stand on its wire");
        _press_key(window, SDL_SCANCODE_P, SDLK_P, true);
        break;
    }
    case 50:
        _press_key(window, SDL_SCANCODE_P, SDLK_P, false);
        break;
    case 52:
        // 6. the probe rides its wire: R1 dragged down while it stands on the net
        _check(test, !app->probing && app->probe.wire, "P again did not put the probe down where it stands");
        _push_motion(window, &test->pointer, _middle_of(*app, test->r1), false);
        break;
    case 53:
        _push_button(window, test->pointer, true);
        break;
    case 54:
        _push_motion(window, &test->pointer, {test->pointer.x, test->pointer.y + 20.0f}, true);
        break;
    case 55:
        _push_motion(window, &test->pointer, {test->pointer.x, test->pointer.y + 20.0f}, true);
        break;
    case 57:
        // held, two frames on: the marker on its wire as that frame drew it
        _check(test, test->marker.present && _near(test->marker, test->marker_on_wire.x, test->marker_on_wire.y, _pixel(*app) * 2.0), "the probe's marker did not ride its wire through the drag");
        _push_button(window, test->pointer, false);
        break;
    case 59:
    {
        diagram::node_description_t r1 = {};
        diagram::describe(app->graph, diagram::node_t{test->r1}, &r1);
        _check(test, r1.x == 100.0 && r1.y == 140.0, "R1 dragged 40 points down did not move 40 units");
        _check(test, test->overlaps == 0, "after the second drag the schematic as drawn overlaps");
        test->undo_presses = 0;
        break;
    }
    case UNDO_BASE + 4 * 6:
    {
        // the scene as it was made: the drag, the turn, the mirror, the connection and the second drag, each
        // put back - and the first wire routed again to the bit it was routed to at the start
        _check(test, test->undo_presses == 5 && app->undo_stack.length == 0, "the history did not hold the five steps the gestures made");
        diagram::node_description_t r1 = {};
        diagram::node_description_t r2 = {};
        diagram::describe(app->graph, diagram::node_t{test->r1}, &r1);
        diagram::describe(app->graph, diagram::node_t{test->r2}, &r2);
        diagram::node_description_t d1 = {};
        diagram::describe(app->graph, diagram::node_t{test->d1}, &d1);
        _check(test, r1.x == 100.0 && r1.y == 100.0 && r2.x == 360.0 && r2.y == 100.0 && r2.turn == rotation_t::none && !r2.mirror, "Command Z did not put the parts back where they stood");
        _check(test, d1.x == 480.0 && d1.y == 180.0 && d1.turn == rotation_t::none && !d1.mirror, "Command Z did not put the LED back as it stood");
        uint32_t wires = 0;
        diagram::wire_list(app->graph, &wires);
        _check(test, wires == 1 && diagram::element(app->graph, test->second_wire) == diagram::element_t::none, "Command Z did not take the connection away");
        _route(app, test);
        uint32_t count = 0;
        const diagram::route_point_t *route = diagram::routed(test->router, test->first_wire, &count);
        _check(test, count == test->first_route.length && memcmp(route, test->first_route.data, sizeof(diagram::route_point_t) * count) == 0, "Command Z did not route the first wire back to the bit");
        _check(test, test->overlaps == 0, "the scene put back overlaps as drawn");
        uint32_t diagnostics = 0;
        ui::diagnostics(app->panel, &diagnostics);
        _check(test, diagnostics == 0, "the frame has diagnostics");
        _check_look_follows(app, test);
        // the overlaps read is live: R3 put over R2 - no step of the history - is seen as drawn
        diagram::move(&app->graph, &test->r3, 1, 110.0, 30.0, FLOW);
        break;
    }
    case UNDO_BASE + 4 * 6 + 3:
        _check(test, test->overlaps > 0, "R3 put over R2 was not seen to overlap: the read finds nothing");
        // 8. the pen, on the scene made again: W takes it up
        _selftest_scene(app, test);
        _press_key(window, SDL_SCANCODE_W, SDLK_W, true);
        break;
    case PEN_BASE:
        _press_key(window, SDL_SCANCODE_W, SDLK_W, false);
        break;
    case PEN_BASE + 2:
        // a run drawn pin to pin: a click on R2.2, one where it bends, and one on D1.a - the elbow there leading down,
        // the axis the pointer moved along first
        _check(test, app->pen && !app->probing, "W did not take up the pen");
        _push_motion(window, &test->pointer, _pin_at(*app, test->r2, "2"), false);
        break;
    case PEN_BASE + 3:
        _push_button(window, test->pointer, true);
        break;
    case PEN_BASE + 4:
        _push_button(window, test->pointer, false);
        break;
    case PEN_BASE + 6:
        _push_motion(window, &test->pointer, _at(*app, 450.0, 110.0), false);
        break;
    case PEN_BASE + 7:
        _push_button(window, test->pointer, true);
        break;
    case PEN_BASE + 8:
        _push_button(window, test->pointer, false);
        break;
    case PEN_BASE + 10:
        _push_motion(window, &test->pointer, _pin_at(*app, test->d1, "a"), false);
        break;
    case PEN_BASE + 11:
        _push_button(window, test->pointer, true);
        break;
    case PEN_BASE + 12:
        _push_button(window, test->pointer, false);
        break;
    case PEN_BASE + 14:
    {
        // three straight wires, bent at the click and at the elbow's corner: one step of the history
        const diagram::route_point_t drawn[4] = {{420.0, 110.0}, {450.0, 110.0}, {450.0, 200.0}, {480.0, 200.0}};
        _check(test, _run_is(*app, test->r2, "2", drawn, 4), "the pen did not draw a run from R2.2 through two bends to D1.a");
        _check(test, _wire_count(*app) == 4 && app->undo_stack.length == 1, "the run drawn is not three wires and one step of the history");
        // Escape with no drawing under way: back to select
        _press_key(window, SDL_SCANCODE_ESCAPE, SDLK_ESCAPE, true);
        break;
    }
    case PEN_BASE + 15:
        _press_key(window, SDL_SCANCODE_ESCAPE, SDLK_ESCAPE, false);
        break;
    case PEN_BASE + 17:
        // a segment dragged: the run's middle one pressed halfway along and moved 20 points right, its bends with it
        _check(test, !app->pen, "Escape with no drawing under way did not put the pen down");
        _push_motion(window, &test->pointer, _at(*app, 450.0, 155.0), false);
        break;
    case PEN_BASE + 18:
        _push_button(window, test->pointer, true);
        break;
    case PEN_BASE + 19:
        _push_motion(window, &test->pointer, {test->pointer.x + 10.0f, test->pointer.y}, true);
        break;
    case PEN_BASE + 20:
        _push_motion(window, &test->pointer, {test->pointer.x + 10.0f, test->pointer.y}, true);
        break;
    case PEN_BASE + 21:
        _push_button(window, test->pointer, false);
        break;
    case PEN_BASE + 23:
    {
        const diagram::route_point_t dragged[4] = {{420.0, 110.0}, {470.0, 110.0}, {470.0, 200.0}, {480.0, 200.0}};
        _check(test, _run_is(*app, test->r2, "2", dragged, 4), "the dragged segment did not take its two bends across, the run's ends standing");
        _check(test, app->undo_stack.length == 2, "the segment's drag is not one step of the history");
        // a part moved: D1 dragged 20 points down, the bend beside its pin pulled with it - the run square
        _push_motion(window, &test->pointer, _middle_of(*app, test->d1), false);
        break;
    }
    case PEN_BASE + 24:
        _push_button(window, test->pointer, true);
        break;
    case PEN_BASE + 25:
        _push_motion(window, &test->pointer, {test->pointer.x, test->pointer.y + 10.0f}, true);
        break;
    case PEN_BASE + 26:
        _push_motion(window, &test->pointer, {test->pointer.x, test->pointer.y + 10.0f}, true);
        break;
    case PEN_BASE + 27:
        _push_button(window, test->pointer, false);
        break;
    case PEN_BASE + 29:
    {
        diagram::node_description_t led = {};
        diagram::describe(app->graph, diagram::node_t{test->d1}, &led);
        _check(test, led.x == 480.0 && led.y == 200.0, "D1 dragged 20 points down did not move 20 units");
        const diagram::route_point_t square[4] = {{420.0, 110.0}, {470.0, 110.0}, {470.0, 220.0}, {480.0, 220.0}};
        _check(test, _run_is(*app, test->r2, "2", square, 4), "the run did not stay square as its part moved");
        _check(test, app->undo_stack.length == 3, "the part's move is not one step of the history");
        // released: a right click on the run, and its menu's "Route automatically"
        _push_motion(window, &test->pointer, _at(*app, 470.0, 165.0), false);
        break;
    }
    case PEN_BASE + 30:
        _push_button(window, test->pointer, true, SDL_BUTTON_RIGHT);
        break;
    case PEN_BASE + 31:
        _push_button(window, test->pointer, false, SDL_BUTTON_RIGHT);
        break;
    case PEN_BASE + 34:
        _check(test, test->menu_rows[1].present && !test->menu_rows[0].present, "a run's menu does not offer to route it automatically, and that alone");
        _push_motion(window, &test->pointer, {(float32_t)test->menu_rows[1].x, (float32_t)test->menu_rows[1].y}, false);
        break;
    case PEN_BASE + 35:
        _push_button(window, test->pointer, true);
        break;
    case PEN_BASE + 36:
        _push_button(window, test->pointer, false);
        break;
    case PEN_BASE + 38:
    {
        // one wire the router routes from R2.2 to D1.a, the bends gone: one step
        list_t<diagram::wire_t> wires = {};
        list_init(&wires, allocator_temporary());
        diagram::wires_of(app->graph, diagram::endpoint_t{diagram::port(app->graph, diagram::node_t{test->r2}, "2").id}, &wires);
        diagram::wire_description_t routed = {};
        uint64_t to = diagram::port(app->graph, diagram::node_t{test->d1}, "a").id;
        bool released = wires.length == 1 && diagram::describe(app->graph, wires.data[0], &routed) && routed.shape == diagram::shape_t::orthogonal && (routed.from.id == to || routed.to.id == to);
        _check(test, released && _wire_count(*app) == 2, "Route automatically did not make the run one wire the router routes");
        _check(test, app->undo_stack.length == 4, "Route automatically is not one step of the history");
        // owned again: a right click on the wire where the router drew it, and "Keep this route" - the route kept from R2.2
        _route(app, test);
        uint32_t count = 0;
        const diagram::route_point_t *route = diagram::routed(test->router, routed.id, &count);
        diagram::port_place_t start = _pin_place(*app, test->r2, "2");
        bool reversed = count && (route[0].x != start.x || route[0].y != start.y);
        test->kept_count = minimum(count, KEPT_POINTS);
        for (uint32_t index = 0; index < test->kept_count; index++)
        {
            test->kept[index] = route[reversed ? count - 1 - index : index];
        }
        diagram::route_point_t middle = _along(route, count, _length(route, count) * 0.5);
        _push_motion(window, &test->pointer, _at(*app, middle.x, middle.y), false);
        break;
    }
    case PEN_BASE + 39:
        _push_button(window, test->pointer, true, SDL_BUTTON_RIGHT);
        break;
    case PEN_BASE + 40:
        _push_button(window, test->pointer, false, SDL_BUTTON_RIGHT);
        break;
    case PEN_BASE + 43:
        _check(test, test->menu_rows[0].present && !test->menu_rows[1].present, "a routed wire's menu does not offer to keep its route, and that alone");
        _push_motion(window, &test->pointer, {(float32_t)test->menu_rows[0].x, (float32_t)test->menu_rows[0].y}, false);
        break;
    case PEN_BASE + 44:
        _push_button(window, test->pointer, true);
        break;
    case PEN_BASE + 45:
        _push_button(window, test->pointer, false);
        break;
    case PEN_BASE + 47:
        // a run standing where the router drew the wire, every corner a bend: one step
        _check(test, test->kept_count > 2 && test->kept_count < KEPT_POINTS && _run_is(*app, test->r2, "2", test->kept, test->kept_count), "Keep this route did not own the wire as the router drew it");
        _check(test, app->undo_stack.length == 5, "Keep this route is not one step of the history");
        // Escape mid-drawing: the pen again, a drawing begun at R1.1 and a point put down, then Escape - nothing made
        _press_key(window, SDL_SCANCODE_W, SDLK_W, true);
        break;
    case PEN_BASE + 48:
        _press_key(window, SDL_SCANCODE_W, SDLK_W, false);
        break;
    case PEN_BASE + 50:
        _check(test, app->pen, "W did not take up the pen again");
        test->wires_before = _wire_count(*app);
        test->elements_before = _elements(*app);
        test->steps_before = app->undo_stack.length;
        _push_motion(window, &test->pointer, _pin_at(*app, test->r1, "1"), false);
        break;
    case PEN_BASE + 51:
        _push_button(window, test->pointer, true);
        break;
    case PEN_BASE + 52:
        _push_button(window, test->pointer, false);
        break;
    case PEN_BASE + 54:
        _push_motion(window, &test->pointer, _at(*app, 60.0, 110.0), false);
        break;
    case PEN_BASE + 55:
        _push_button(window, test->pointer, true);
        break;
    case PEN_BASE + 56:
        _push_button(window, test->pointer, false);
        break;
    case PEN_BASE + 58:
        _push_motion(window, &test->pointer, _at(*app, 60.0, 160.0), false);
        break;
    case PEN_BASE + 59:
        _press_key(window, SDL_SCANCODE_ESCAPE, SDLK_ESCAPE, true);
        break;
    case PEN_BASE + 60:
        _press_key(window, SDL_SCANCODE_ESCAPE, SDLK_ESCAPE, false);
        break;
    case PEN_BASE + 62:
        // the drawing's Escape, and not the app's: the pen still up
        _check(test, _wire_count(*app) == test->wires_before && _elements(*app) == test->elements_before && app->undo_stack.length == test->steps_before,
               "Escape mid-drawing changed the graph or its history");
        _check(test, app->pen, "Escape mid-drawing put the pen down, not the drawing");
        _press_key(window, SDL_SCANCODE_ESCAPE, SDLK_ESCAPE, true);
        break;
    case PEN_BASE + 63:
        _press_key(window, SDL_SCANCODE_ESCAPE, SDLK_ESCAPE, false);
        break;
    case PEN_BASE + 65:
    {
        _check(test, !app->pen, "Escape after the drawing's did not put the pen down");
        uint32_t diagnostics = 0;
        ui::diagnostics(app->panel, &diagnostics);
        _check(test, diagnostics == 0, "the pen's frames have diagnostics");
        // 9. guides, the grid set aside so what lines up is a guide's alone: R3, stood on end, dragged
        //    up until its lower pin is 3 below the pins' line of R1 and R2 lands on it - one step, Command Z takes it back
        app->snap = false;
        test->steps_before = app->undo_stack.length;
        diagram::node_description_t r3 = _part_record(*app, test->r3);
        float64_t lower = maximum(_pin_place(*app, test->r3, "1").y, _pin_place(*app, test->r3, "2").y);
        float64_t lift = lower - (_pin_place(*app, test->r1, "2").y + 3.0);
        test->part_at = {r3.x, r3.y};
        test->aim_from = {r3.x + (float64_t)r3.width * 0.5, r3.y + (float64_t)r3.height * 0.5};
        test->aim_to = {test->aim_from.x, test->aim_from.y - lift};
        _push_motion(window, &test->pointer, _at(*app, test->aim_from.x, test->aim_from.y), false);
        break;
    }
    case GUIDES_BASE:
        _push_button(window, test->pointer, true);
        break;
    case GUIDES_BASE + 1:
    case GUIDES_BASE + 2:
    {
        float64_t share = test->step == GUIDES_BASE + 1 ? 0.5 : 1.0;
        _push_motion(window, &test->pointer, _at(*app, test->aim_from.x, test->aim_from.y + (test->aim_to.y - test->aim_from.y) * share), true);
        break;
    }
    case GUIDES_BASE + 3:
        _push_button(window, test->pointer, false);
        break;
    case GUIDES_BASE + 6:
    {
        float64_t lower = maximum(_pin_place(*app, test->r3, "1").y, _pin_place(*app, test->r3, "2").y);
        _check(test, lower == _pin_place(*app, test->r1, "2").y && _part_record(*app, test->r3).x == test->part_at.x, "the part dragged did not line its pin up with another's");
        _check(test, app->undo_stack.length == test->steps_before + 1, "the drag is not one step of the history");
        _push_key(window, SDL_SCANCODE_Z, SDLK_Z, COMMAND_KEY, true);
        break;
    }
    case GUIDES_BASE + 7:
    case GUIDES_BASE + 20:
        _push_key(window, SDL_SCANCODE_Z, SDLK_Z, SDL_KMOD_NONE, false);
        break;
    case GUIDES_BASE + 9:
        _check(test, _part_record(*app, test->r3).y == test->part_at.y && app->undo_stack.length == test->steps_before, "Command Z did not put the part back");
        // the pen from R1's pin to a double click 3 below its line: the loose end made on the line, the wire into the pin
        // straight
        _press_key(window, SDL_SCANCODE_W, SDLK_W, true);
        break;
    case GUIDES_BASE + 10:
        _press_key(window, SDL_SCANCODE_W, SDLK_W, false);
        break;
    case GUIDES_BASE + 12:
        _push_motion(window, &test->pointer, _pin_at(*app, test->r1, "2"), false);
        break;
    case GUIDES_BASE + 13:
        _push_button(window, test->pointer, true);
        break;
    case GUIDES_BASE + 14:
        _push_button(window, test->pointer, false);
        break;
    case GUIDES_BASE + 16:
        _push_motion(window, &test->pointer, _at(*app, 300.0, _pin_place(*app, test->r1, "2").y + 3.0), false);
        break;
    case GUIDES_BASE + 17:
        _push_button(window, test->pointer, true);
        _push_button(window, test->pointer, false);
        _push_button(window, test->pointer, true);
        _push_button(window, test->pointer, false);
        break;
    case GUIDES_BASE + 19:
    {
        float64_t line = _pin_place(*app, test->r1, "2").y;
        uint32_t count = 0;
        const diagram::joint_description_t *joints = diagram::joint_list(app->graph, &count);
        uint32_t on_line = 0;
        for (uint32_t index = 0; index < count; index++)
        {
            on_line += joints[index].id && joints[index].x == 300.0 && joints[index].y == line && diagram::wire_count(app->graph, diagram::endpoint_t{joints[index].id}) == 1 ? 1u : 0u;
        }
        _check(test, on_line == 1 && app->undo_stack.length == test->steps_before + 1, "the pen's point did not line up with the pin's line");
        _push_key(window, SDL_SCANCODE_Z, SDLK_Z, COMMAND_KEY, true);
        break;
    }
    case GUIDES_BASE + 22:
        _check(test, app->undo_stack.length == test->steps_before, "Command Z did not take the pen's wire back");
        _press_key(window, SDL_SCANCODE_ESCAPE, SDLK_ESCAPE, true);
        break;
    case GUIDES_BASE + 23:
        _press_key(window, SDL_SCANCODE_ESCAPE, SDLK_ESCAPE, false);
        break;
    case GUIDES_BASE + 25:
    {
        _check(test, !app->pen, "Escape did not put the pen down");
        app->snap = true;
        uint32_t diagnostics = 0;
        ui::diagnostics(app->panel, &diagnostics);
        _check(test, diagnostics == 0, "the guides' frames have diagnostics");
        break;
    }
    case LOOKS_BASE:
    {
        // 8. each wire's own look: the scene again, R1.2's net grown by a wire into R1.2 from R3.1 and
        //    one on from R2.1 to C1.1, and D1 between a +9V and a ground of their own
        _selftest_scene(app, test);
        diagram::node_t supply = _add_part(app, part_kind_t::supply, 430.0, 110.0, rotation_t::none, false, 1, nullptr, nullptr);
        diagram::node_t ground = _add_part(app, part_kind_t::ground, 560.0, 250.0, rotation_t::none, false, 1, nullptr, nullptr);
        test->looked[0] = test->first_wire;                                                              // R1.2 to R2.1: the probe's
        test->looked[1] = _wire(app, diagram::node_t{test->r2}, "1", diagram::node_t{test->c1}, "1").id; // on from its `to` end
        test->looked[2] = _wire(app, diagram::node_t{test->r3}, "1", diagram::node_t{test->r1}, "2").id; // into its `from` end
        test->looked[3] = _wire(app, supply, "1", diagram::node_t{test->d1}, "a").id;
        test->looked[4] = _wire(app, ground, "1", diagram::node_t{test->d1}, "k").id;
        test->look_count = LOOKED_WIRES;
        break;
    }
    case LOOKS_BASE + 3:
    {
        // the supply nets in their rails' colors by net name, every other wire in the look's, and nothing flowing
        ui::theme_t tokens = ui::theme_tokens(app->preset);
        ui::style_t look = ui::theme_style(app->panel, "diagram.wire");
        bool drawn = true;
        bool still = true;
        for (uint32_t index = 0; index < LOOKED_WIRES; index++)
        {
            drawn = drawn && test->looks_drawn[index];
            still = still && test->looks[index].flow.speed == 0.0f;
        }
        _check(test, drawn, "the scene's wires were not all drawn");
        _check(test, _same_color(test->looks[3].paint.color, tokens.danger) && _same_color(test->looks[4].paint.color, tokens.link), "the supply nets are not drawn in their rails' colors");
        _check(test, _same_color(test->looks[0].paint.color, look.border.color) && _same_color(test->looks[2].paint.color, look.border.color), "a wire the app gives no paint is not drawn in the look's");
        _check(test, still, "a wire flows before any net is traced");
        // the probe: P, then a press on the first wire a third along it, nearer its `from` end
        _press_key(window, SDL_SCANCODE_P, SDLK_P, true);
        break;
    }
    case LOOKS_BASE + 4:
        _press_key(window, SDL_SCANCODE_P, SDLK_P, false);
        break;
    case LOOKS_BASE + 6:
    {
        _route(app, test);
        uint32_t count = 0;
        const diagram::route_point_t *route = diagram::routed(test->router, test->first_wire, &count);
        diagram::route_point_t third = _along(route, count, _length(route, count) / 3.0);
        _push_motion(window, &test->pointer, _at(*app, third.x, third.y), false);
        break;
    }
    case LOOKS_BASE + 7:
        _push_button(window, test->pointer, true);
        break;
    case LOOKS_BASE + 8:
        _push_button(window, test->pointer, false);
        break;
    case LOOKS_BASE + 10:
        _check(test, app->probe.wire == test->first_wire, "the probe did not go on the first wire");
        _press_key(window, SDL_SCANCODE_P, SDLK_P, true); // the probe put down where it stands
        break;
    case LOOKS_BASE + 11:
        _press_key(window, SDL_SCANCODE_P, SDLK_P, false);
        break;
    case LOOKS_BASE + 13:
        _press_key(window, SDL_SCANCODE_T, SDLK_T, true); // "Trace net"
        break;
    case LOOKS_BASE + 14:
        _press_key(window, SDL_SCANCODE_T, SDLK_T, false);
        break;
    case LOOKS_BASE + 17:
    {
        // the probed net flowing in dots away from the probe: its own wire from its `from` end, nearer the probe; the wire on
        // from its `to` end from its `from`; the wire into its `from` end from its `to`; the supplies still
        const ui::diagram_wire_look_t *looks = test->looks;
        _check(test, app->tracing, "T did not trace the probed net");
        _check(test, looks[0].flow.speed > 0.0f && looks[0].flow.pattern == ui::diagram_pattern_t::dots, "the probe's own wire does not flow in dots from its end nearer the probe");
        _check(test, looks[1].flow.speed > 0.0f && looks[2].flow.speed < 0.0f, "the probed net's wires do not flow away from the probe");
        _check(test, looks[3].flow.speed == 0.0f && looks[4].flow.speed == 0.0f, "a wire off the probed net flows");
        // **the trace at motion 0** - the selftest's, as --rest's: still, its way shown, and no frame asked for it
        _check(test, ui::next_frame(app->panel) == INFINITY, "the traced net asks for a frame with motion off");
        ui::set_motion_scale(app->panel, 1.0f);
        break;
    }
    case LOOKS_BASE + 20:
        _check(test, ui::next_frame(app->panel) < INFINITY, "the traced net asks for no frame with motion on");
        ui::set_motion_scale(app->panel, 0.0f);
        break;
    case LOOKS_BASE + 23:
        _check(test, ui::next_frame(app->panel) == INFINITY, "the traced net still asks for a frame with motion off again");
        _press_key(window, SDL_SCANCODE_T, SDLK_T, true);
        break;
    case LOOKS_BASE + 24:
        _press_key(window, SDL_SCANCODE_T, SDLK_T, false);
        break;
    case LOOKS_BASE + 27:
    {
        bool still = true;
        for (uint32_t index = 0; index < LOOKED_WIRES; index++)
        {
            still = still && test->looks_drawn[index] && test->looks[index].flow.speed == 0.0f;
        }
        _check(test, !app->tracing && still, "T again did not put the net's look back");
        ui::set_motion_scale(app->panel, 1.0f);
        break;
    }
    case LOOKS_BASE + 30:
    {
        _check(test, ui::next_frame(app->panel) == INFINITY, "the schematic with nothing flowing asks for a frame with motion on");
        ui::set_motion_scale(app->panel, 0.0f);
        uint32_t diagnostics = 0;
        ui::diagnostics(app->panel, &diagnostics);
        _check(test, diagnostics == 0, "the looks' frames have diagnostics");
        test->finished = true;
        application::request_quit();
        break;
    }
    default:
        if (test->step >= UNDO_BASE && test->step < UNDO_BASE + 4 * 6)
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
        break;
    }
    test->step++;
}

// ---- the benchmark ---------------------------------------------------------------------------------
// A field of parts in rows of 25 - resistors, capacitors, diodes and inductors, every fourth turned a
// quarter - each wired to the next in its row and every third to the one below, the first hundred of those
// owned: runs drawn round the part below, which the router takes as fixed. Headless first, on a
// router of the app's own through the graph's door: a full routing from nothing, and a drag's step - one
// part moved a grid and routed again, and back - over many parts. Then the view on a hidden window, its
// routing too large for a frame and so on its worker: the frames at three views - a screenful at zoom 1,
// everything fitted, and a part held moving, which routes on the main thread every frame. A median, a
// p90, a p99 and the worst of the wall clock around the ui's own calls, and the core's phase record
// under it: printed, never asked. **With --flow** each view is measured three ways: still,
// every wire flowing in arrows, and every wire flowing under DIAGRAM_FLOW_FLOOR - its look resolved and the crossings
// on its route looked up, but no mark laid - so the arrows' cost, and the crossing lookups' at most, are each a
// difference of medians on the same scene. Motion is off, as in every measure: the arrows stand at their phase at
// time 0, laid every frame.

constexpr uint32_t BENCHMARK_MAXIMUM_FRAMES = 2048;
constexpr uint32_t BENCHMARK_VIEWS = 3;
constexpr uint32_t BENCHMARK_VARIANTS = 3; // with --flow: still, flowing, flowing under the floor
constexpr uint32_t BENCHMARK_COLUMNS = 25;
constexpr uint32_t BENCHMARK_ROUTINGS = 5;            // full routings, each on a router of its own
constexpr uint32_t BENCHMARK_STEPS = 200;             // a drag's steps, half there and half back
constexpr uint32_t BENCHMARK_OWNED = 100;             // the wires down owned: runs the router takes as fixed
constexpr float32_t BENCHMARK_FLOW_SPEED = 40.0f;     // units a second: still at motion 0, but a flow and so drawn
constexpr float32_t BENCHMARK_UNDER_THE_FLOOR = 0.5f; // units: a period under DIAGRAM_FLOW_FLOOR device pixels at every zoom the views draw at
static const char *const VIEW_NAMES[BENCHMARK_VIEWS] = {"a screenful at zoom 1", "everything fitted", "a part held moving"};
static const char *const VARIANT_NAMES[BENCHMARK_VARIANTS] = {"still", "every wire flowing in arrows", "every wire flowing under the floor: its flow resolved and its crossings looked up, no mark laid"};

struct benchmark_t
{
    bool active;
    uint32_t parts;
    uint32_t warmup, frames;
    uint32_t variants;  // a view's measures: 1, or BENCHMARK_VARIANTS with --flow
    uint32_t phase;     // a view's variant: the view phase / variants, the variant phase % variants
    uint32_t frame;     // within the phase: the warm-up's first
    uint32_t collected; // ... and the measured
    float64_t samples[BENCHMARK_MAXIMUM_FRAMES];
    float64_t sorted[BENCHMARK_MAXIMUM_FRAMES];
    ui::frame_statistics_t last;
    float64_t phases[BENCHMARK_MAXIMUM_FRAMES][5]; // input, declaration, layout, emit, draw
    vector2_t pointer;                             // the pushed pointer, for the held move
    uint64_t held;                                 // the part the held move presses
    uint32_t asked;                                // the wires the view asked the look of in this frame: those it drew
    uint32_t asked_last;                           // ... in the last measured frame
    uint32_t crossings;                            // the crossing sites the router knows: its hop marks
    float64_t medians[BENCHMARK_VIEWS * BENCHMARK_VARIANTS];
};

// The benchmark's word on a wire's look, with --flow: every wire flowing, above the floor or under it.
static bool _benchmark_wire_look(app_t *app, ui::diagram_wire_look_t *out)
{
    benchmark_t *benchmark = app->benchmark;
    if (!benchmark || !benchmark->active)
    {
        return false;
    }
    benchmark->asked++;
    uint32_t variant = benchmark->phase % benchmark->variants;
    if (variant == 0)
    {
        return false;
    }
    out->flow.speed = BENCHMARK_FLOW_SPEED;
    out->flow.pattern = ui::diagram_pattern_t::arrows;
    out->flow.period = variant == 2 ? BENCHMARK_UNDER_THE_FLOOR : 0.0f;
    return true;
}

static void _benchmark_field(app_t *app, uint32_t parts)
{
    const part_kind_t KINDS[4] = {part_kind_t::resistor, part_kind_t::capacitor, part_kind_t::diode, part_kind_t::inductor};
    list_t<diagram::node_t> made = {};
    list_init(&made, allocator_temporary());
    list_t<diagram::wire_t> downs = {};
    list_init(&downs, allocator_temporary());
    for (uint32_t index = 0; index < parts; index++)
    {
        part_kind_t kind = KINDS[index % 4];
        bool turned = index % 4 == 3;
        uint32_t column = index % BENCHMARK_COLUMNS;
        uint32_t row = index / BENCHMARK_COLUMNS;
        float64_t x = (float64_t)column * 120.0; // a cell of 120 x 100 units each
        float64_t y = (float64_t)row * 100.0;
        list_push(&made, _add_part(app, kind, turned ? x + 20.0 : x, turned ? y + 20.0 : y + 40.0, turned ? rotation_t::quarter : rotation_t::none, false, 0, nullptr, nullptr));
    }
    for (uint32_t index = 0; index < parts; index++)
    {
        const char *last = PARTS[(uint32_t)KINDS[index % 4]].pins[1].name;
        if (index % BENCHMARK_COLUMNS + 1 < BENCHMARK_COLUMNS && index + 1 < parts)
        {
            _wire(app, made.data[index], last, made.data[index + 1], PARTS[(uint32_t)KINDS[(index + 1) % 4]].pins[0].name);
        }
        if (index % 3 == 0 && index + BENCHMARK_COLUMNS < parts)
        {
            diagram::wire_t down = _wire(app, made.data[index], PARTS[(uint32_t)KINDS[index % 4]].pins[0].name, made.data[index + BENCHMARK_COLUMNS],
                                         PARTS[(uint32_t)KINDS[(index + BENCHMARK_COLUMNS) % 4]].pins[1].name);
            list_push(&downs, down);
        }
    }
    // **a hundred of the wires down owned**: runs the router takes as fixed, each drawn round the
    // part below - out beside the upper part's pin, down into the gap above the lower part, across it, and down beside
    // the lower part's far side into its pin
    for (uint32_t index = 0; index < downs.length && index < BENCHMARK_OWNED; index++)
    {
        diagram::wire_description_t wire = {};
        diagram::port_place_t from = {};
        diagram::port_place_t to = {};
        if (!diagram::describe(app->graph, downs.data[index], &wire) || !diagram::place(app->graph, diagram::port_t{wire.from.id}, diagram::flow_t::across, &from) ||
            !diagram::place(app->graph, diagram::port_t{wire.to.id}, diagram::flow_t::across, &to))
        {
            continue;
        }
        float64_t between = to.y - 30.0; // the gap between the two rows
        const diagram::route_point_t corners[4] = {{from.x - (float64_t)GRID, from.y}, {from.x - (float64_t)GRID, between}, {to.x + (float64_t)GRID, between}, {to.x + (float64_t)GRID, to.y}};
        diagram::own(&app->graph, downs.data[index], corners, 4);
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
static void _benchmark_router(app_t *app, benchmark_t *benchmark)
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
        uint32_t mark_count = 0;
        const diagram::route_mark_t *marks = diagram::route_marks(router, &mark_count);
        benchmark->crossings = 0;
        for (uint32_t index = 0; index < mark_count; index++)
        {
            benchmark->crossings += marks[index].kind == diagram::route_mark_kind_t::hop ? 1u : 0u;
        }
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

    // a drag's step: one part a grid across and routed again, then back and routed again - each part of a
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
    printf("\n  a drag's step: one part a grid across and routed again, %u step(s), microseconds\n", BENCHMARK_STEPS);
    printf("    %-20s %10s %10s %10s %10s\n", "", "median", "p90", "p99", "worst");
    _sample_line("route again", samples, sorted, BENCHMARK_STEPS);
    printf("    %.1f connector(s) searched again a step\n", (float64_t)searched / (float64_t)BENCHMARK_STEPS);
    if (refused)
    {
        log_error("schematic benchmark: %u routing(s) refused a room: their times are of no routing", refused);
    }
}

static void _benchmark_report(benchmark_t *benchmark)
{
    uint32_t view = benchmark->phase / benchmark->variants;
    uint32_t variant = benchmark->phase % benchmark->variants;
    if (benchmark->variants > 1)
    {
        printf("\n  %s, %s: %u frame(s) after %u warm-up, microseconds\n", VIEW_NAMES[view], VARIANT_NAMES[variant], benchmark->collected, benchmark->warmup);
    }
    else
    {
        printf("\n  %s: %u frame(s) after %u warm-up, microseconds\n", VIEW_NAMES[view], benchmark->collected, benchmark->warmup);
    }
    printf("    %-20s %10s %10s %10s %10s\n", "", "median", "p90", "p99", "worst");
    _sample_line("frame (ui calls)", benchmark->samples, benchmark->sorted, benchmark->collected);
    benchmark->medians[benchmark->phase] = _percentile(benchmark->sorted, benchmark->collected, 0.5);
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
    printf("    %u element(s), %u primitive(s), %u text leaf/leaves; %u wire(s) drawn\n", benchmark->last.elements, benchmark->last.primitives, benchmark->last.texts, benchmark->asked_last);
}

// With --flow: each view's three medians side by side, and what the arrows cost over the scene still and what a flow
// costs without its marks - its look resolved and its crossings looked up: the lookups' cost, at most.
static void _benchmark_flow_report(const benchmark_t *benchmark)
{
    printf("\n  the flow's cost, the frame's median (ui calls), microseconds; %u crossing site(s) the router knows\n", benchmark->crossings);
    printf("    %-24s %10s %10s %10s %16s %10s\n", "", "still", "arrows", "+ arrows", "under the floor", "+ unmarked");
    for (uint32_t view = 0; view < BENCHMARK_VIEWS; view++)
    {
        const float64_t *medians = benchmark->medians + view * BENCHMARK_VARIANTS;
        printf("    %-24s %10.1f %10.1f %10.1f %16.1f %10.1f\n", VIEW_NAMES[view], medians[0], medians[1], medians[1] - medians[0], medians[2], medians[2] - medians[0]);
    }
}

// The phase's view, asked as it begins: the corner at zoom 1, everything fitted, or the corner again with
// a part in its middle pressed and walked.
static void _benchmark_begin(app_t *app, benchmark_t *benchmark)
{
    uint32_t view = benchmark->phase / benchmark->variants;
    if (view == 0 || view == 2)
    {
        app->view.x = -20.0;
        app->view.y = -20.0;
        app->view.zoom = 1.0f;
    }
    else
    {
        ui::diagram_fit(&app->view, false);
    }
    if (view == 2)
    {
        uint32_t count = 0;
        const diagram::node_description_t *records = diagram::node_list(app->graph, &count);
        uint32_t chosen = minimum(count - 1, BENCHMARK_COLUMNS * 3 + 4); // the fourth row's fifth: wired on every side
        benchmark->held = count ? records[chosen].id : 0;
        diagram::clear_selection(&app->graph);
    }
}

static void _benchmark_step(app_t *app, benchmark_t *benchmark, float64_t microseconds)
{
    application::window_t window = app->window;
    bool held_view = benchmark->phase / benchmark->variants == 2;
    if (held_view && benchmark->held)
    {
        // the held move: pressed on the part in the warm-up's second frame, then the pointer walks back and
        // forth a few points a frame, the view moving it and routing what it meets every frame
        if (benchmark->frame == 2)
        {
            _push_motion(window, &benchmark->pointer, _middle_of(*app, benchmark->held), false);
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
        benchmark->asked_last = benchmark->asked;
    }
    benchmark->asked = 0;
    benchmark->frame++;
    if (benchmark->collected >= benchmark->frames)
    {
        if (held_view)
        {
            _push_button(window, benchmark->pointer, false);
        }
        _benchmark_report(benchmark);
        benchmark->phase++;
        benchmark->frame = 0;
        benchmark->collected = 0;
        if (benchmark->phase >= BENCHMARK_VIEWS * benchmark->variants)
        {
            if (benchmark->variants > 1)
            {
                _benchmark_flow_report(benchmark);
            }
            printf("\n  caveats\n");
            printf("    - CPU only: `draw` is the cost of recording the draw, never the GPU's own time.\n");
            printf("    - the view's first routing goes to its worker; the warm-up waits it out, so a frame's routing is the held move's alone.\n");
            printf("    - the move is held by pushed events, one motion a frame.\n");
            if (benchmark->variants > 1)
            {
                printf("    - motion is off: the arrows stand at their phase at time 0, laid every frame, and ask no frame of their own.\n");
                printf("    - each held move leaves its part where it let go, so the next variant's starts from there.\n");
            }
            printf("\n");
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
        printf("schematic --rest: at rest, %.3f s - %s\n", rest->state.held, said);
    }
    else
    {
        printf("schematic --rest: NOT AT REST - still asking after %.1f s: %s; --inspect says who asks\n", rest->state.held, said);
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
        log_warn("schematic: %s", diagnostics[index].message);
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
    bool benchmark_flow = false;
    const char *screenshot_path = nullptr;
    uint64_t screenshot_frame = 10;
    uint32_t close_after = 0;
    uint32_t benchmark_parts = 1000;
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
        else if (strcmp(argument, "--flow") == 0)
        {
            benchmark_flow = true;
        }
        else if (strcmp(argument, "--parts") == 0 && has_value)
        {
            benchmark_parts = maximum((uint32_t)strtoul(arguments[++index], nullptr, 10), 2u);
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
        tracking_set_scope(&tracking, "schematic");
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
        application::make_window({.title = "pyco base - schematic", .width = window_width, .height = window_height, .hidden = hidden, .minimum_width = 720, .minimum_height = 480});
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
    app.jobs = jobs::create({.name = "schematic", .allocator = allocator});
    if (!jobs::is_valid(app.jobs))
    {
        log_error("%s", error());
        return 1;
    }
    // the symbols: each its index in the set and its box, which is its viewBox - the footprint unturned
    app.symbols = schematic_icons::set();
    for (uint32_t kind = 0; kind < (uint32_t)part_kind_t::count; kind++)
    {
        if (!ui::icon_index(app.symbols, PARTS[kind].icon, &app.icons[kind]) || !shapes::figure_size(app.symbols, app.icons[kind], &app.sizes[kind]))
        {
            log_error("schematic: no symbol '%s' in the set baked from symbols/", PARTS[kind].icon);
            return 1;
        }
    }
    // the look: a style file and nothing else, in the theme's tokens, so it follows every preset
    app.look_loaded = ui::styles_load(panel, SCHEMATIC_DIRECTORY "/assets/schematic.pdoc");
    if (!app.look_loaded)
    {
        log_warn("schematic: the look did not load whole: %s", error());
    }
    ui::show_inspector(panel, inspect);
    if (screenshot_path || benchmark || selftest)
    {
        ui::set_motion_scale(panel, 0.0f); // a picture, a measure and a check read no clock: a fit lands at once
    }

    app.graph.allocator = owner;
    list_init(&app.parts, owner);
    map_init(&app.part_index, owner);
    map_init(&app.supplies, owner);
    map_init(&app.traced, owner);
    list_init(&app.undo_stack, owner);
    list_init(&app.redo_stack, owner);
    app.preset = preset;
    app.snap = true;
    app.guides = true;
    if (benchmark)
    {
        _benchmark_field(&app, benchmark_parts);
        uint32_t wire_count = 0;
        const diagram::wire_description_t *wires = diagram::wire_list(app.graph, &wire_count);
        uint32_t routed = 0;
        uint32_t runs = 0; // each owned run's first piece leaves its port
        for (uint32_t index = 0; index < wire_count; index++)
        {
            routed += wires[index].shape == diagram::shape_t::orthogonal ? 1 : 0;
            runs += wires[index].shape == diagram::shape_t::straight && diagram::element(app.graph, wires[index].from.id) == diagram::element_t::port ? 1 : 0;
        }
        BENCHMARK.active = true;
        BENCHMARK.parts = benchmark_parts;
        BENCHMARK.warmup = benchmark_warmup;
        BENCHMARK.frames = benchmark_frames;
        BENCHMARK.variants = benchmark_flow ? BENCHMARK_VARIANTS : 1;
        printf("benchmark: schematic (pyco base ui core, %s backend), %u parts, %u wires routed and %u owned runs\n", software ? "software" : "gpu", benchmark_parts, routed, runs);
        _benchmark_router(&app, &BENCHMARK);
        _benchmark_begin(&app, &BENCHMARK);
    }
    else
    {
        _circuit(&app);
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
        printf("schematic selftest: %u check(s), %u failure(s)\n", loop.test.checks, loop.test.failures);
        result = loop.test.failures || !loop.test.finished ? 1 : 0;
    }

    ui::destroy(panel);
    jobs::destroy(app.jobs);
    diagram::router_free(&loop.test.router);
    list_free(&loop.test.first_route);
    _stack_clear(&app.undo_stack);
    _stack_clear(&app.redo_stack);
    list_free(&app.undo_stack);
    list_free(&app.redo_stack);
    list_free(&app.parts);
    map_free(&app.part_index);
    map_free(&app.supplies);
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
        log_info("schematic: %llu live block(s), %llu byte(s); peak %llu", (unsigned long long)stats.live_count, (unsigned long long)stats.live_bytes, (unsigned long long)stats.peak_bytes);
        result = (!tracking_check(&tracking) || stats.live_count != 0) ? 1 : result;
        tracking_free(&tracking);
    }
    return result;
}
