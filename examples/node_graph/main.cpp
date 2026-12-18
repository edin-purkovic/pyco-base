// node_graph: a material graph in Substance Designer's manner - the diagram view's first consumer.
// The diagram view (ui::begin_diagram) over a diagram::graph_t the
// app owns: generators, adjustments and a blend into an output, each node showing the picture it makes
// and holding the authoring family's own controls - Levels over its input's histogram, a curve editor, a
// gradient map - inside the node, at the view's zoom. **A picture is worked out in the frame something
// changed and never per frame**: the nodes whose input changed, downstream in topological order, each
// its rows on the jobs workers (`parallel_for`), so what a frame shows is fixed by what it was given. The
// look is a style file and nothing else (assets/substance.pdoc); a node kind's color is the app's word,
// over it. The history is the app's: the view's groups and the app's own edits - a parameter's at its
// commit - in one list.
//
//   node_graph                                the material
//   node_graph --software                     the ui's software backend (always, in the nographics build)
//   node_graph --theme <name>                 the chrome's preset under the look: default, dark (the default),
//                                             light, one_dark, tiniri_dark, tiniri_light
//   node_graph --width <w> --height <h>       the window, in points
//   node_graph --inspect                      the inspector over it
//   node_graph --screenshot out.png --frames N  render N frames, save the backbuffer, quit
//   node_graph --track-memory --close-after N every allocation through a tracking allocator; exit 1 on a leak
//   node_graph --selftest                     the gestures through real SDL events on a hidden window and the
//                                             pictures against their closed forms; exit 0 on pass
//   node_graph --rest                         left alone on a hidden window until it asks for nothing; exit 1
//                                             if it does not
//   node_graph --benchmark [--nodes 1000] [--frames 300] [--warmup 30]
//                                             a thousand nodes on a hidden window: the evaluation once, then the
//                                             frames at three views, printed and asked nothing
//
// Everything a screenshot shows comes from constants: the material's seeds and settings are fixed, and
// nothing reads the clock. A tool on `application::run`, at rest until there is a reason to draw.

#include "pyco_base.h"
#include "pyco_sdl.h" // --selftest and --benchmark push real mouse and key events: SDL -> application -> the ui's hook -> the resolve

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

using namespace pyco;

// ---- the model -----------------------------------------------------------------------------------

constexpr uint32_t PICTURE_SIZE = 256;          // a node's picture, pixels square
constexpr uint32_t BENCHMARK_PICTURE_SIZE = 64; // ... under --benchmark: a thousand of them
constexpr uint32_t PICTURE_ROWS = 16;           // rows a worker takes at a time
constexpr float32_t THUMBNAIL = 128.0f;         // a node's picture, points at the view's zoom
constexpr float32_t PREVIEW_PANE = 320.0f;      // the right pane, points
static constexpr application::format_name_t CLIPBOARD_FORMAT = application::own_format("node-graph");

constexpr uint32_t COMMAND = application::MODIFIER_COMMAND; // the platform's own: Command on macOS, Control elsewhere

enum class node_kind_t : uint32_t
{
    noise = 0,
    gradient,
    shape,
    levels,
    curve,
    gradient_map,
    blend,
    output,
    count,
};
static const char *const NODE_TITLES[(uint32_t)node_kind_t::count] = {"Noise", "Gradient", "Shape", "Levels", "Curve", "Gradient Map", "Blend", "Output"};
static const float32_t NODE_WIDTHS[(uint32_t)node_kind_t::count] = {164.0f, 164.0f, 164.0f, 236.0f, 212.0f, 176.0f, 176.0f, 164.0f};

// The two kinds a port carries - the app's word, colored by its table - and what goes into what:
// grayscale into either, color into color.
constexpr const char *GRAYSCALE = "grayscale";
constexpr const char *COLOR = "color";

struct port_shape_t
{
    const char *name;
    const char *kind;
    bool output;
};
// Each kind's ports, inputs on the left and outputs on the right, spaced along their side.
static const port_shape_t PORTS[(uint32_t)node_kind_t::count][4] = {
    {{"out", GRAYSCALE, true}},
    {{"out", GRAYSCALE, true}},
    {{"out", GRAYSCALE, true}},
    {{"in", COLOR, false}, {"out", COLOR, true}},
    {{"in", COLOR, false}, {"out", COLOR, true}},
    {{"in", GRAYSCALE, false}, {"out", COLOR, true}},
    {{"foreground", COLOR, false}, {"background", COLOR, false}, {"mask", GRAYSCALE, false}, {"out", COLOR, true}},
    {{"base color", COLOR, false}, {"height", GRAYSCALE, false}},
};
static const uint32_t PORT_COUNTS[(uint32_t)node_kind_t::count] = {1, 1, 1, 2, 2, 2, 4, 2};

static const char *const DIRECTION_NAMES[] = {"Horizontal", "Vertical", "Radial"};
static const char *const SHAPE_NAMES[] = {"Disc", "Square", "Star"};
static const char *const BLEND_NAMES[] = {"Normal", "Multiply", "Add", "Screen", "Overlay"};
static const char *const PRESET_LABELS[] = {"Default", "Dark", "Light", "One Dark", "Tiniri", "Tiniri Light"};
static const char *const THEME_NAMES[] = {"default", "dark", "light", "one_dark", "tiniri_dark", "tiniri_light"};

// A node's settings, every kind's in one record: what the history and the clipboard copy whole. The
// Curve node's points are not here - they are a list, kept beside it.
struct parameters_t
{
    float64_t seed, scale, octaves; // Noise: its seed, the cells across at the first octave, the octaves
    uint32_t direction;             // Gradient
    uint32_t shape;                 // Shape
    float64_t size;                 // ... 0..1 of the picture
    ui::levels_value_t levels;      // Levels
    gradient_t map;                 // Gradient Map
    uint32_t mode;                  // Blend
    float64_t opacity;              // ... percent
};

// What the app keeps of a node, by its id: kept when the node goes, so an undo that brings it back
// finds it as it was.
struct node_data_t
{
    uint64_t id;
    node_kind_t kind;
    parameters_t parameters;
    ui::curve_t curve;                         // the Curve node's, edited in place by its editor
    parameters_t committed;                    // the parameters as the history last recorded them
    list_t<ui::curve_point_t> committed_curve; // ... and the curve's points
    uint32_t parameter_serial;                 // moves with every change of the parameters: what the evaluation is keyed on
    shapes::surface_t picture;                 // what it makes
#if !defined(PYCO_NO_GRAPHICS)
    graphics::texture_t texture; // the picture uploaded whole after every computation
#endif
    ui::histogram_t histogram; // a Levels node's input, binned on the workers
    uint64_t signature;        // what the picture was last computed from: its kind, its parameters' serial and its inputs'
    uint32_t serial;           // moves with every computation: what a node downstream is keyed on
    // where the selftest aims, read during the declaration: last frame's rectangles, pixels
    rectangle_t levels_white;
    rectangle_t curve_point;
    rectangle_t chevron;
};

enum class history_kind_t : uint32_t
{
    graph = 0,  // a group of the graph's events: diagram::undo and diagram::redo
    parameters, // a node's settings, before and after
};
struct history_entry_t
{
    history_kind_t kind;
    list_t<diagram::edit_t> edits;
    uint64_t node;
    parameters_t before, after;
    list_t<ui::curve_point_t> curve_before, curve_after;
};

// The selftest's state (below), declared here because the frame reads it.
struct selftest_t
{
    uint32_t checks;
    uint32_t failures;
    uint32_t step;
    bool finished;
    vector2_t pointer; // where the pushed pointer is, window points
    uint64_t noise, levels, curve, map, blend;
    diagram::node_description_t moved_before;
    vector2_t port_before; // the noise's output where it stood open, window points
    float64_t under_x, under_y;
    float64_t ground_x, ground_y; // where a connection is let go on nothing, units
    float32_t zoom_before;
    float32_t white_before, point_before;
    uint32_t noise_serial; // the noise's computations before the levels' drag
    uint32_t undo_presses;
};

struct benchmark_t;

struct app_t
{
    allocator_t *allocator; // everything the example owns, so --track-memory sees it
    application::window_t window;
    ui::context_t panel;
    jobs::context_t jobs;
#if !defined(PYCO_NO_GRAPHICS)
    graphics::context_t gpu;
#endif
    diagram::graph_t graph;
    ui::diagram_view_t view;
    list_t<node_data_t *> nodes; // each its own allocation, by id through `node_index`
    map_t<uint64_t, uint32_t> node_index;
    uint32_t picture_size;
    bool dirty;              // a parameter moved: the evaluation runs after this frame's declaration
    uint64_t evaluated;      // the graph's version the evaluation last ran at
    uint32_t computed;       // nodes the last evaluation worked out
    float64_t evaluate_time; // ... and its wall clock, seconds
    list_t<history_entry_t> undo_stack;
    list_t<history_entry_t> redo_stack;
    bool snap, overview;
    float32_t pane;
    ui::theme_preset_t preset;
    float32_t points_scale; // pixels per point, for the selftest's window points
    // the add menu: where it was asked, in units, and the port a wire was let go from, if any
    float64_t add_x, add_y;
    uint64_t add_from;
    bool add_shown; // ... open, as this frame declared it
    char message[160];
    bool look_loaded;          // the look's file loaded whole
    ui::diagram_event_t event; // this frame's, for the selftest
    uint64_t graph_box;        // the view's box id, as the frame declared it: what the selftest's aim is read under
    selftest_t *test;
    benchmark_t *benchmark;
};

// ---- the nodes' records ---------------------------------------------------------------------------

static node_data_t *_node(const app_t &app, uint64_t id)
{
    const uint32_t *index = map_get(&app.node_index, id);
    return index ? app.nodes.data[*index] : nullptr;
}

// A tone curve's identity: the two ends, automatic tangents, in the unit square.
static void _curve_identity(ui::curve_t *curve)
{
    ui::curve_clear(curve);
    ui::curve_add(curve, {.position = {0.0f, 0.0f}});
    ui::curve_add(curve, {.position = {1.0f, 1.0f}});
}

static void _copy_points(list_t<ui::curve_point_t> *out, const list_t<ui::curve_point_t> &points)
{
    out->length = 0;
    for (uint32_t index = 0; index < points.length; index++)
    {
        list_push(out, points.data[index]);
    }
}

static void _set_curve(ui::curve_t *curve, const list_t<ui::curve_point_t> &points)
{
    ui::curve_clear(curve);
    for (uint32_t index = 0; index < points.length; index++)
    {
        ui::curve_add(curve, points.data[index]);
    }
}

// A kind's first settings: what a node added from the menu opens with.
static parameters_t _defaults(node_kind_t kind)
{
    parameters_t parameters = {};
    parameters.seed = 7.0;
    parameters.scale = 6.0;
    parameters.octaves = 4.0;
    parameters.size = 0.6;
    parameters.opacity = 100.0;
    parameters.map = gradient_two({0.08f, 0.06f, 0.16f, 1.0f}, {0.98f, 0.82f, 0.42f, 1.0f}, color_space_t::oklab);
    PYCO_UNUSED(kind);
    return parameters;
}

static node_data_t *_make_data(app_t *app, uint64_t id, node_kind_t kind, const parameters_t &parameters)
{
    node_data_t *data = _node(*app, id);
    if (data)
    {
        return data;
    }
    data = allocate_struct<node_data_t>(app->allocator);
    *data = {};
    data->id = id;
    data->kind = kind;
    data->parameters = parameters;
    data->committed = parameters;
    data->curve.allocator = app->allocator;
    _curve_identity(&data->curve);
    list_init(&data->committed_curve, app->allocator);
    _copy_points(&data->committed_curve, data->curve.points);
    shapes::surface_init(&data->picture, app->allocator, app->picture_size, app->picture_size);
#if !defined(PYCO_NO_GRAPHICS)
    if (graphics::is_valid(app->gpu))
    {
        data->texture = graphics::make_texture(app->gpu, {.width = app->picture_size,
                                                          .height = app->picture_size,
                                                          .data = data->picture.pixels,
                                                          .data_size = app->picture_size * app->picture_size * 4,
                                                          .label = "node_graph picture"});
    }
#endif
    if (kind == node_kind_t::levels)
    {
        ui::histogram_init(&data->histogram, app->allocator, 256, ui::HISTOGRAM_IMAGE_CHANNELS);
    }
    data->signature = ~0ull; // never computed
    map_set(&app->node_index, id, app->nodes.length);
    list_push(&app->nodes, data);
    return data;
}

static void _free_data(app_t *app, node_data_t *data)
{
    ui::curve_free(&data->curve);
    list_free(&data->committed_curve);
    shapes::surface_free(&data->picture);
    ui::histogram_free(&data->histogram);
#if !defined(PYCO_NO_GRAPHICS)
    if (graphics::is_valid(app->gpu) && handle_is_valid(data->texture.handle))
    {
        graphics::destroy(app->gpu, data->texture);
    }
#endif
    free(app->allocator, data, sizeof(node_data_t));
}

// A node of a kind at a point, its ports with it - every event into `edits`, the app's own group.
static diagram::node_t _add_node(app_t *app, node_kind_t kind, float64_t x, float64_t y, const parameters_t &parameters, list_t<diagram::edit_t> *edits)
{
    diagram::node_description_t description = {};
    description.x = x;
    description.y = y;
    description.width = NODE_WIDTHS[(uint32_t)kind];
    description.height = 220.0f; // until the view writes back what it drew
    diagram::node_t node = diagram::add_node(&app->graph, description, edits);
    for (uint32_t index = 0; index < PORT_COUNTS[(uint32_t)kind]; index++)
    {
        const port_shape_t &shape = PORTS[(uint32_t)kind][index];
        diagram::port_description_t port = {};
        port.node = node;
        port.name = shape.name;
        port.kind = shape.kind;
        port.side = shape.output ? diagram::side_t::right : diagram::side_t::left;
        port.placement = diagram::placement_t::spaced;
        port.direction = shape.output ? diagram::direction_t::out : diagram::direction_t::in;
        port.capacity = shape.output ? diagram::capacity_t::any : diagram::capacity_t::one;
        diagram::add_port(&app->graph, port, edits);
    }
    _make_data(app, node.id, kind, parameters);
    return node;
}

static diagram::wire_t _wire(app_t *app, diagram::node_t from, const char *output, diagram::node_t to, const char *input, list_t<diagram::edit_t> *edits = nullptr)
{
    diagram::port_t out = diagram::port(app->graph, from, output);
    diagram::port_t in = diagram::port(app->graph, to, input);
    return diagram::connect(&app->graph, diagram::endpoint_t{out.id}, diagram::endpoint_t{in.id}, diagram::shape_t::curve, edits);
}

// ---- the pictures --------------------------------------------------------------------------------

static uint8_t _byte(float32_t value)
{
    float32_t settled = clamp(value, 0.0f, 1.0f) * 255.0f + 0.5f; // levels_bake's rounding, so a table and its closed form agree
    return (uint8_t)(settled > 255.0f ? 255.0f : settled);
}

// The luminance a gradient map reads: Rec. 709 over the encoded values, in 16-bit fixed point - the
// histogram's own weights, so the map's axis is the histogram's.
static uint32_t _luma(uint32_t red, uint32_t green, uint32_t blue)
{
    uint32_t luma = (13933u * red + 46871u * green + 4732u * blue + 32768u) >> 16;
    return luma > 255u ? 255u : luma;
}

// Value noise: a lattice of hashed values, smoothly interpolated - the same for a seed on every run
// and every worker.
static float32_t _lattice(uint32_t seed, int32_t x, int32_t y)
{
    uint32_t hash = seed * 0x9e3779b1u ^ (uint32_t)x * 0x85ebca77u ^ (uint32_t)y * 0xc2b2ae3du;
    hash ^= hash >> 15;
    hash *= 0x2c1b3c6du;
    hash ^= hash >> 12;
    hash *= 0x297a2d39u;
    hash ^= hash >> 15;
    return (float32_t)(hash & 0xffffffu) / 16777216.0f;
}

static float32_t _value_noise(uint32_t seed, float32_t x, float32_t y)
{
    float32_t cell_x = floorf(x);
    float32_t cell_y = floorf(y);
    float32_t u = x - cell_x;
    float32_t v = y - cell_y;
    u = u * u * (3.0f - 2.0f * u);
    v = v * v * (3.0f - 2.0f * v);
    int32_t ix = (int32_t)cell_x;
    int32_t iy = (int32_t)cell_y;
    float32_t top = _lattice(seed, ix, iy) + (_lattice(seed, ix + 1, iy) - _lattice(seed, ix, iy)) * u;
    float32_t bottom = _lattice(seed, ix, iy + 1) + (_lattice(seed, ix + 1, iy + 1) - _lattice(seed, ix, iy + 1)) * u;
    return top + (bottom - top) * v;
}

// One computation as the workers are handed it: the node, its inputs' pictures (null where nothing is
// wired), and the tables its kind bakes first.
struct compute_t
{
    const node_data_t *node;
    const shapes::surface_t *inputs[3];
    shapes::surface_t *target;
    uint32_t size;
    uint8_t tables[3][256];  // Levels per channel, Curve's composite in [0]
    uint8_t map[256][4];     // Gradient Map
    const uint8_t *coverage; // Shape's mask
};

static const uint8_t *_input_pixel(const shapes::surface_t *input, size_t at)
{
    static const uint8_t BLACK[4] = {0, 0, 0, 255};
    return input ? input->pixels + at : BLACK;
}

static uint32_t _blend_channel(uint32_t mode, uint32_t below, uint32_t above)
{
    switch (mode)
    {
    case 1:
        return (below * above + 127u) / 255u; // multiply
    case 2:
        return minimum(below + above, 255u); // add
    case 3:
        return 255u - ((255u - below) * (255u - above) + 127u) / 255u; // screen
    case 4:
        return below < 128u ? (2u * below * above + 127u) / 255u : 255u - (2u * (255u - below) * (255u - above) + 127u) / 255u; // overlay
    default:
        return above; // normal
    }
}

static void _compute_rows(void *user_data, uint32_t begin, uint32_t end, uint32_t worker_index)
{
    PYCO_UNUSED(worker_index);
    const compute_t *compute = (const compute_t *)user_data;
    const node_data_t &node = *compute->node;
    const parameters_t &parameters = node.parameters;
    uint32_t size = compute->size;
    for (uint32_t row = begin; row < end; row++)
    {
        for (uint32_t column = 0; column < size; column++)
        {
            size_t at = ((size_t)row * size + column) * 4;
            uint8_t *out = compute->target->pixels + at;
            uint32_t red = 0;
            uint32_t green = 0;
            uint32_t blue = 0;
            switch (node.kind)
            {
            case node_kind_t::noise:
            {
                float32_t cells = (float32_t)clamp(parameters.scale, 1.0, 64.0);
                uint32_t octaves = (uint32_t)clamp(parameters.octaves, 1.0, 8.0);
                float32_t value = 0.0f;
                float32_t amplitude = 1.0f;
                float32_t total = 0.0f;
                for (uint32_t octave = 0; octave < octaves; octave++)
                {
                    float32_t frequency = cells * (float32_t)(1u << octave) / (float32_t)size;
                    value += amplitude * _value_noise((uint32_t)parameters.seed + octave * 7919u, (float32_t)column * frequency, (float32_t)row * frequency);
                    total += amplitude;
                    amplitude *= 0.5f;
                }
                red = green = blue = _byte(value / total);
                break;
            }
            case node_kind_t::gradient:
            {
                float32_t t = 0.0f;
                if (parameters.direction == 0)
                {
                    t = (float32_t)column / (float32_t)(size - 1);
                }
                else if (parameters.direction == 1)
                {
                    t = (float32_t)row / (float32_t)(size - 1);
                }
                else
                {
                    float32_t dx = (float32_t)column + 0.5f - (float32_t)size * 0.5f;
                    float32_t dy = (float32_t)row + 0.5f - (float32_t)size * 0.5f;
                    t = 1.0f - sqrtf(dx * dx + dy * dy) / ((float32_t)size * 0.5f);
                }
                red = green = blue = _byte(t);
                break;
            }
            case node_kind_t::shape:
                red = green = blue = compute->coverage[(size_t)row * size + column];
                break;
            case node_kind_t::levels:
            {
                const uint8_t *in = _input_pixel(compute->inputs[0], at);
                red = compute->tables[0][in[0]];
                green = compute->tables[1][in[1]];
                blue = compute->tables[2][in[2]];
                break;
            }
            case node_kind_t::curve:
            {
                const uint8_t *in = _input_pixel(compute->inputs[0], at);
                red = compute->tables[0][in[0]];
                green = compute->tables[0][in[1]];
                blue = compute->tables[0][in[2]];
                break;
            }
            case node_kind_t::gradient_map:
            {
                const uint8_t *in = _input_pixel(compute->inputs[0], at);
                const uint8_t *mapped = compute->map[_luma(in[0], in[1], in[2])];
                red = mapped[0];
                green = mapped[1];
                blue = mapped[2];
                break;
            }
            case node_kind_t::blend:
            {
                const uint8_t *above = _input_pixel(compute->inputs[0], at);
                const uint8_t *below = _input_pixel(compute->inputs[1], at);
                // an unwired mask is all of it; the opacity in 256ths, so 100 % is exact
                uint32_t mask = compute->inputs[2] ? compute->inputs[2]->pixels[at] : 255u;
                uint32_t weight = ((uint32_t)(clamp(parameters.opacity, 0.0, 100.0) / 100.0 * 256.0 + 0.5) * mask + 127u) / 255u;
                uint32_t channels[3] = {};
                for (uint32_t channel = 0; channel < 3; channel++)
                {
                    uint32_t blended = _blend_channel(parameters.mode, below[channel], above[channel]);
                    channels[channel] = (below[channel] * (256u - weight) + blended * weight + 128u) >> 8;
                }
                red = channels[0];
                green = channels[1];
                blue = channels[2];
                break;
            }
            case node_kind_t::output:
            {
                const uint8_t *in = _input_pixel(compute->inputs[0], at);
                red = in[0];
                green = in[1];
                blue = in[2];
                break;
            }
            case node_kind_t::count:
                break;
            }
            out[0] = (uint8_t)red;
            out[1] = (uint8_t)green;
            out[2] = (uint8_t)blue;
            out[3] = 255;
        }
    }
}

// The node a port's wire comes from, back through any joints on the way: a reroute point or a
// junction passes what reaches it on. Null where nothing is wired.
static node_data_t *_source(const app_t &app, uint64_t port)
{
    uint64_t endpoint = port;
    list_t<diagram::wire_t> wires = {};
    list_init(&wires, allocator_temporary());
    for (uint32_t hops = 0; hops < 64; hops++)
    {
        wires.length = 0;
        diagram::wires_of(app.graph, diagram::endpoint_t{endpoint}, &wires);
        uint64_t upstream = 0;
        for (uint32_t index = 0; index < wires.length && !upstream; index++)
        {
            diagram::wire_description_t wire = {};
            if (diagram::describe(app.graph, wires.data[index], &wire) && wire.to.id == endpoint)
            {
                upstream = wire.from.id;
            }
        }
        if (!upstream)
        {
            return nullptr;
        }
        if (diagram::element(app.graph, upstream) == diagram::element_t::port)
        {
            diagram::port_description_t from = {};
            diagram::describe(app.graph, diagram::port_t{upstream}, &from);
            return _node(app, from.node.id);
        }
        endpoint = upstream; // a joint: what reaches it
    }
    return nullptr;
}

// A node worked out: its kind's tables baked, its rows on the workers, its histogram binned where it is
// a Levels node, and its picture handed to the gpu whole.
static void _compute(app_t *app, node_data_t *node, node_data_t *const *inputs)
{
    compute_t *compute = allocate_struct<compute_t>(allocator_temporary());
    *compute = {};
    compute->node = node;
    compute->target = &node->picture;
    compute->size = app->picture_size;
    for (uint32_t index = 0; index < 3; index++)
    {
        compute->inputs[index] = inputs[index] ? &inputs[index]->picture : nullptr;
    }
    const parameters_t &parameters = node->parameters;
    shapes::mask_t mask = {};
    if (node->kind == node_kind_t::levels)
    {
        for (uint32_t channel = 0; channel < 3; channel++)
        {
            ui::levels_bake(parameters.levels, channel, compute->tables[channel]);
        }
        ui::histogram_clear(&node->histogram);
        if (compute->inputs[0])
        {
            ui::histogram_add_surface(&node->histogram, *compute->inputs[0], {}, app->jobs);
        }
    }
    else if (node->kind == node_kind_t::curve)
    {
        for (uint32_t entry = 0; entry < 256; entry++)
        {
            compute->tables[0][entry] = _byte(ui::curve_evaluate(node->curve, (float32_t)entry / 255.0f));
        }
    }
    else if (node->kind == node_kind_t::gradient_map)
    {
        for (uint32_t entry = 0; entry < 256; entry++)
        {
            color_t mapped = gradient_evaluate(parameters.map, (float32_t)entry / 255.0f);
            compute->map[entry][0] = _byte(mapped.r);
            compute->map[entry][1] = _byte(mapped.g);
            compute->map[entry][2] = _byte(mapped.b);
            compute->map[entry][3] = 255;
        }
    }
    else if (node->kind == node_kind_t::shape)
    {
        // the outline filled once into a mask - its coverage is the picture - and copied on the workers
        float32_t size = (float32_t)app->picture_size;
        float32_t half = size * 0.5f * (float32_t)clamp(parameters.size, 0.05, 1.0);
        vector2_t middle = {size * 0.5f, size * 0.5f};
        shapes::path_t path = {};
        shapes::path_init(&path, allocator_temporary());
        if (parameters.shape == 0)
        {
            shapes::add_circle(&path, middle, half);
        }
        else if (parameters.shape == 1)
        {
            shapes::add_rectangle(&path, {middle.x - half, middle.y - half}, {middle.x + half, middle.y + half});
        }
        else
        {
            for (uint32_t corner = 0; corner < 10; corner++)
            {
                float32_t angle = 3.14159265f * (float32_t)corner / 5.0f - 3.14159265f * 0.5f;
                float32_t reach = corner % 2 == 0 ? half : half * 0.42f;
                vector2_t point = {middle.x + cosf(angle) * reach, middle.y + sinf(angle) * reach};
                if (corner == 0)
                {
                    shapes::move_to(&path, point);
                }
                else
                {
                    shapes::line_to(&path, point);
                }
            }
            shapes::close(&path);
        }
        shapes::mask_init(&mask, allocator_temporary(), app->picture_size, app->picture_size);
        shapes::fill(&mask, path, shapes::transform_identity(), shapes::fill_rule_t::nonzero);
        compute->coverage = mask.coverage;
    }
    jobs::parallel_for(app->jobs, app->picture_size, PICTURE_ROWS, _compute_rows, compute);
    shapes::mask_free(&mask);
#if !defined(PYCO_NO_GRAPHICS)
    if (graphics::is_valid(app->gpu) && handle_is_valid(node->texture.handle))
    {
        graphics::update(app->gpu, node->texture, node->picture.pixels, app->picture_size * app->picture_size * 4);
    }
#endif
    node->serial++;
}

// **The evaluation**: every node of the graph in topological order - a node after everything that
// feeds it - and worked out where what it is computed from moved: its kind, its parameters' serial and
// each input's node and serial. So a change works its way downstream and nothing else is touched. Run
// after the frame that changed something, never per frame.
//
// Kahn's walk, linear in the nodes and wires: each node's count of inputs not yet worked out, the
// nodes each one feeds, and a ready list that is the order - a node taken from it is worked out then,
// everything it reads having been taken before it. Any such order makes the same pictures, a picture
// being its inputs' and its own settings' alone. A node in a cycle is never ready, and is left as it
// was: `accepts` refuses the wire that would close one.
static void _evaluate(app_t *app)
{
    constexpr uint32_t NONE = UINT32_MAX; // an input with nothing wired
    float64_t started = now();
    app->dirty = false;
    app->evaluated = diagram::version(app->graph);
    app->computed = 0;
    uint32_t count = 0;
    const diagram::node_description_t *records = diagram::node_list(app->graph, &count);
    allocator_t *scratch = allocator_temporary();
    node_data_t **listed = allocate_array<node_data_t *>(scratch, (size_t)count + 1);   // the graph's nodes with the app's records
    uint32_t *place = allocate_array<uint32_t>(scratch, (size_t)app->nodes.length + 1); // a record's place in `listed`, by its place in app->nodes
    uint32_t *inputs = allocate_array<uint32_t>(scratch, (size_t)count * 3 + 1);        // each node's three inputs, by their place in `listed`
    uint32_t *waiting = allocate_array<uint32_t>(scratch, (size_t)count + 1);           // each node's inputs not yet worked out
    uint32_t *first = allocate_array<uint32_t>(scratch, (size_t)count + 2);             // where each node's dependents begin in `dependents`
    uint32_t *dependents = allocate_array<uint32_t>(scratch, (size_t)count * 3 + 1);    // the nodes each one feeds, one entry a wire
    uint32_t *ready = allocate_array<uint32_t>(scratch, (size_t)count + 1);             // the ready list, and the order
    for (uint32_t index = 0; index < app->nodes.length; index++)
    {
        place[index] = NONE;
    }
    uint32_t listed_count = 0;
    for (uint32_t index = 0; index < count; index++)
    {
        const uint32_t *record = records[index].is_frame ? nullptr : map_get(&app->node_index, records[index].id);
        if (record)
        {
            place[*record] = listed_count;
            listed[listed_count++] = app->nodes.data[*record];
        }
    }
    // each input's source, after every node is listed: a source may be listed after what it feeds
    for (uint32_t at = 0; at < listed_count; at++)
    {
        const node_data_t *node = listed[at];
        uint32_t input = 0;
        for (uint32_t port_index = 0; port_index < PORT_COUNTS[(uint32_t)node->kind]; port_index++)
        {
            const port_shape_t &shape = PORTS[(uint32_t)node->kind][port_index];
            if (shape.output || input >= 3)
            {
                continue;
            }
            diagram::port_t port = diagram::port(app->graph, diagram::node_t{node->id}, shape.name);
            const node_data_t *source = port.id ? _source(*app, port.id) : nullptr;
            const uint32_t *record = source ? map_get(&app->node_index, source->id) : nullptr;
            inputs[at * 3 + input++] = record ? place[*record] : NONE;
        }
        while (input < 3)
        {
            inputs[at * 3 + input++] = NONE;
        }
    }
    // the in-counts, and the dependents laid out by node: counted, summed, then filled
    for (uint32_t at = 0; at <= listed_count; at++)
    {
        first[at] = 0;
    }
    for (uint32_t at = 0; at < listed_count; at++)
    {
        waiting[at] = 0;
        for (uint32_t input = 0; input < 3; input++)
        {
            uint32_t source = inputs[at * 3 + input];
            if (source != NONE && source != at)
            {
                waiting[at]++;
                first[source + 1]++;
            }
        }
    }
    for (uint32_t at = 0; at < listed_count; at++)
    {
        first[at + 1] += first[at];
    }
    for (uint32_t at = 0; at < listed_count; at++)
    {
        for (uint32_t input = 0; input < 3; input++)
        {
            uint32_t source = inputs[at * 3 + input];
            if (source != NONE && source != at)
            {
                dependents[first[source]++] = at; // `first` walks to the next node's start, and is put back below
            }
        }
    }
    for (uint32_t at = listed_count; at > 0; at--)
    {
        first[at] = first[at - 1];
    }
    first[0] = 0;
    // the walk: the nodes nothing feeds first, in the graph's order, then each as its last input is worked out
    uint32_t ready_end = 0;
    for (uint32_t at = 0; at < listed_count; at++)
    {
        if (!waiting[at])
        {
            ready[ready_end++] = at;
        }
    }
    for (uint32_t taken = 0; taken < ready_end; taken++)
    {
        uint32_t at = ready[taken];
        node_data_t *node = listed[at];
        node_data_t *feeding[3] = {};
        uint64_t signature = hash_combine(hash_combine(hash_key((uint32_t)node->kind), hash_key(node->parameter_serial)), hash_key(app->picture_size));
        for (uint32_t input = 0; input < 3; input++)
        {
            uint32_t source = inputs[at * 3 + input];
            feeding[input] = source != NONE ? listed[source] : nullptr;
            signature = hash_combine(signature, feeding[input] ? hash_combine(hash_key(feeding[input]->id), hash_key(feeding[input]->serial)) : 0u);
        }
        if (signature != node->signature)
        {
            _compute(app, node, feeding);
            node->signature = signature;
            app->computed++;
        }
        for (uint32_t dependent = first[at]; dependent < first[at + 1]; dependent++)
        {
            if (--waiting[dependents[dependent]] == 0)
            {
                ready[ready_end++] = dependents[dependent];
            }
        }
    }
    app->evaluate_time = now() - started;
}

// ---- the history ---------------------------------------------------------------------------------

static void _entry_free(history_entry_t *entry)
{
    list_free(&entry->edits);
    list_free(&entry->curve_before);
    list_free(&entry->curve_after);
}

static void _stack_clear(list_t<history_entry_t> *stack)
{
    for (uint32_t index = 0; index < stack->length; index++)
    {
        _entry_free(&stack->data[index]);
    }
    stack->length = 0;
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
    list_push(&app->undo_stack, entry);
    _stack_clear(&app->redo_stack);
}

// A node's settings at a control's commit: what they were at the last one, and what they are.
static void _record_parameters(app_t *app, node_data_t *node)
{
    history_entry_t entry = {};
    entry.kind = history_kind_t::parameters;
    entry.node = node->id;
    entry.before = node->committed;
    entry.after = node->parameters;
    list_init(&entry.curve_before, app->allocator);
    list_init(&entry.curve_after, app->allocator);
    _copy_points(&entry.curve_before, node->committed_curve);
    _copy_points(&entry.curve_after, node->curve.points);
    list_push(&app->undo_stack, entry);
    _stack_clear(&app->redo_stack);
    node->committed = node->parameters;
    _copy_points(&node->committed_curve, node->curve.points);
}

static void _changed(app_t *app, node_data_t *node)
{
    node->parameter_serial++;
    app->dirty = true;
}

static void _apply_parameters(app_t *app, uint64_t id, const parameters_t &parameters, const list_t<ui::curve_point_t> &curve)
{
    node_data_t *node = _node(*app, id);
    if (!node)
    {
        return;
    }
    node->parameters = parameters;
    node->committed = parameters;
    _set_curve(&node->curve, curve);
    _copy_points(&node->committed_curve, curve);
    _changed(app, node);
}

// One step back, or forward: the graph's group through the value's own undo and redo, or a node's
// settings put to the other side.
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
    if (entry.kind == history_kind_t::graph)
    {
        bool done = forward ? diagram::redo(&app->graph, entry.edits.data, entry.edits.length) : diagram::undo(&app->graph, entry.edits.data, entry.edits.length);
        if (!done)
        {
            snprintf(app->message, sizeof(app->message), "%s refused: %s", forward ? "redo" : "undo", error());
        }
    }
    else
    {
        _apply_parameters(app, entry.node, forward ? entry.after : entry.before, forward ? entry.curve_after : entry.curve_before);
    }
    list_push(to, entry);
    app->dirty = true;
}

// ---- the clipboard: what the nodes copied mean -----------------------------------------------------
// The view copies the nodes as the graph's .pdoc text and asks the app for its bytes beside it: each
// node's id, kind, settings and curve. A paste and a duplicate hand them back with the ids they became.

static void _write(list_t<uint8_t> *bytes, const void *data, size_t size)
{
    const uint8_t *from = (const uint8_t *)data;
    for (size_t index = 0; index < size; index++)
    {
        list_push(bytes, from[index]);
    }
}

static bool _meaning(void *user_data, const uint64_t *nodes, uint32_t count, allocator_t *allocator, void **data, size_t *size)
{
    const app_t *app = (const app_t *)user_data;
    list_t<uint8_t> bytes = {};
    list_init(&bytes, allocator_temporary());
    for (uint32_t index = 0; index < count; index++)
    {
        const node_data_t *node = _node(*app, nodes[index]);
        if (!node)
        {
            continue;
        }
        uint32_t kind = (uint32_t)node->kind;
        uint32_t points = node->curve.points.length;
        _write(&bytes, &node->id, sizeof(node->id));
        _write(&bytes, &kind, sizeof(kind));
        _write(&bytes, &node->parameters, sizeof(node->parameters));
        _write(&bytes, &points, sizeof(points));
        _write(&bytes, node->curve.points.data, sizeof(ui::curve_point_t) * points);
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

// A paste or a duplicate: each new node made the app's record of what its old one was.
static void _pasted(app_t *app, const ui::diagram_event_t &event)
{
    const uint8_t *cursor = (const uint8_t *)event.meaning;
    const uint8_t *end = cursor ? cursor + event.meaning_size : nullptr;
    list_t<ui::curve_point_t> points = {};
    list_init(&points, allocator_temporary());
    while (cursor && cursor + sizeof(uint64_t) + sizeof(uint32_t) * 2 + sizeof(parameters_t) <= end)
    {
        uint64_t old = 0;
        uint32_t kind = 0;
        uint32_t point_count = 0;
        parameters_t parameters = {};
        memcpy(&old, cursor, sizeof(old));
        cursor += sizeof(old);
        memcpy(&kind, cursor, sizeof(kind));
        cursor += sizeof(kind);
        memcpy(&parameters, cursor, sizeof(parameters));
        cursor += sizeof(parameters);
        memcpy(&point_count, cursor, sizeof(point_count));
        cursor += sizeof(point_count);
        if (kind >= (uint32_t)node_kind_t::count || cursor + sizeof(ui::curve_point_t) * point_count > end)
        {
            break;
        }
        points.length = 0;
        for (uint32_t point = 0; point < point_count; point++)
        {
            ui::curve_point_t read = {};
            memcpy(&read, cursor, sizeof(read));
            cursor += sizeof(read);
            list_push(&points, read);
        }
        for (uint32_t pair = 0; pair < event.map_count; pair++)
        {
            if (event.map[pair * 2] == old)
            {
                node_data_t *made = _make_data(app, event.map[pair * 2 + 1], (node_kind_t)kind, parameters);
                _set_curve(&made->curve, points);
                _copy_points(&made->committed_curve, points);
                _changed(app, made);
            }
        }
    }
}

// ---- what connects to what: the app's word ---------------------------------------------------------

// Does `from` reach `to` downstream, wire by wire? What a connection that would close a cycle answers.
static bool _reaches(const app_t &app, uint64_t from, uint64_t to, uint32_t depth)
{
    if (from == to)
    {
        return true;
    }
    if (depth > 256)
    {
        return true; // deeper than any graph here: refuse rather than walk on
    }
    list_t<diagram::port_t> ports = {};
    list_init(&ports, allocator_temporary());
    diagram::ports_of(app.graph, diagram::node_t{from}, &ports);
    list_t<uint64_t> net = {};
    list_init(&net, allocator_temporary());
    for (uint32_t index = 0; index < ports.length; index++)
    {
        diagram::port_description_t port = {};
        diagram::describe(app.graph, ports.data[index], &port);
        if (port.direction != diagram::direction_t::out)
        {
            continue;
        }
        net.length = 0;
        diagram::net(app.graph, port.id, &net);
        for (uint32_t member = 0; member < net.length; member++)
        {
            diagram::port_description_t reached = {};
            if (diagram::element(app.graph, net.data[member]) == diagram::element_t::port && diagram::describe(app.graph, diagram::port_t{net.data[member]}, &reached) &&
                reached.direction == diagram::direction_t::in && _reaches(app, reached.node.id, to, depth + 1))
            {
                return true;
            }
        }
    }
    return false;
}

// Grayscale into either, color into color, and never a cycle.
static bool _accepts(void *user_data, diagram::port_t from, diagram::port_t to)
{
    const app_t *app = (const app_t *)user_data;
    diagram::port_description_t one = {};
    diagram::port_description_t two = {};
    if (!diagram::describe(app->graph, from, &one) || !diagram::describe(app->graph, to, &two))
    {
        return false;
    }
    const diagram::port_description_t &output = one.direction == diagram::direction_t::out ? one : two;
    const diagram::port_description_t &input = one.direction == diagram::direction_t::out ? two : one;
    if (output.direction != diagram::direction_t::out || input.direction != diagram::direction_t::in)
    {
        return false;
    }
    bool kinds = strcmp(output.kind, GRAYSCALE) == 0 || strcmp(input.kind, COLOR) == 0;
    return kinds && !_reaches(*app, input.node.id, output.node.id, 0);
}

// ---- the material --------------------------------------------------------------------------------

// The first graph: a noise through levels and a gradient map, a shape for the mask and a radial
// gradient through a curve under it, blended into the output - with the noise as its height.
static void _material(app_t *app)
{
    parameters_t noise = _defaults(node_kind_t::noise);
    noise.seed = 11.0;
    noise.scale = 5.0;
    noise.octaves = 5.0;
    parameters_t levels = _defaults(node_kind_t::levels);
    levels.levels.master = {.input_black = 0.18f, .input_gamma = 1.25f, .input_white = 0.86f};
    parameters_t map = _defaults(node_kind_t::gradient_map);
    gradient_t lava = {};
    gradient_add_stop(&lava, {0.0f, {0.05f, 0.02f, 0.06f, 1.0f}, 0.0f});
    gradient_add_stop(&lava, {0.45f, {0.62f, 0.12f, 0.08f, 1.0f}, 0.0f});
    gradient_add_stop(&lava, {0.78f, {0.97f, 0.55f, 0.12f, 1.0f}, 0.0f});
    gradient_add_stop(&lava, {1.0f, {1.0f, 0.93f, 0.62f, 1.0f}, 0.0f});
    lava.space = color_space_t::oklab;
    map.map = lava;
    parameters_t shape = _defaults(node_kind_t::shape);
    shape.shape = 2;
    shape.size = 0.82;
    parameters_t gradient = _defaults(node_kind_t::gradient);
    gradient.direction = 2;
    parameters_t blend = _defaults(node_kind_t::blend);
    blend.mode = 4;
    blend.opacity = 85.0;
    diagram::node_t noise_node = _add_node(app, node_kind_t::noise, 0.0, 0.0, noise, nullptr);
    diagram::node_t levels_node = _add_node(app, node_kind_t::levels, 240.0, 0.0, levels, nullptr);
    diagram::node_t map_node = _add_node(app, node_kind_t::gradient_map, 540.0, 0.0, map, nullptr);
    diagram::node_t shape_node = _add_node(app, node_kind_t::shape, 240.0, 520.0, shape, nullptr);
    diagram::node_t gradient_node = _add_node(app, node_kind_t::gradient, 0.0, 300.0, gradient, nullptr);
    diagram::node_t curve_node = _add_node(app, node_kind_t::curve, 240.0, 260.0, _defaults(node_kind_t::curve), nullptr);
    diagram::node_t blend_node = _add_node(app, node_kind_t::blend, 780.0, 180.0, blend, nullptr);
    diagram::node_t output_node = _add_node(app, node_kind_t::output, 1020.0, 180.0, _defaults(node_kind_t::output), nullptr);
    node_data_t *curve = _node(*app, curve_node.id);
    ui::curve_clear(&curve->curve);
    ui::curve_add(&curve->curve, {.position = {0.0f, 0.0f}});
    ui::curve_add(&curve->curve, {.position = {0.3f, 0.12f}});
    ui::curve_add(&curve->curve, {.position = {0.72f, 0.88f}});
    ui::curve_add(&curve->curve, {.position = {1.0f, 1.0f}});
    _copy_points(&curve->committed_curve, curve->curve.points);
    _wire(app, noise_node, "out", levels_node, "in");
    _wire(app, levels_node, "out", map_node, "in");
    _wire(app, map_node, "out", blend_node, "foreground");
    _wire(app, gradient_node, "out", curve_node, "in");
    _wire(app, curve_node, "out", blend_node, "background");
    _wire(app, shape_node, "out", blend_node, "mask");
    _wire(app, blend_node, "out", output_node, "base color");
    _wire(app, noise_node, "out", output_node, "height");
    const uint64_t selected[1] = {blend_node.id};
    diagram::select(&app->graph, selected, 1);
    diagram::set_active(&app->graph, blend_node.id);
    app->view = {};
    app->view.x = -40.0;
    app->view.y = -40.0;
    app->view.zoom = 0.72f;
    app->dirty = true;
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
    if (ui::toolbar_button(frame, {.label = "Fit the selection", .show_label = true}))
    {
        ui::diagram_fit(&app->view, true);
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
    ui::toolbar_toggle(frame, {.label = "Snap", .show_label = true}, &app->snap);
    ui::toolbar_toggle(frame, {.label = "Overview", .show_label = true}, &app->overview);
    ui::end_toolbar(frame);
}

// A node's picture as a paint: its surface for the software backend, and its texture beside it for the gpu.
static ui::paint_t _picture(const app_t &app, const node_data_t &node)
{
    ui::paint_t paint = ui::image(&node.picture);
#if !defined(PYCO_NO_GRAPHICS)
    if (graphics::is_valid(app.gpu) && handle_is_valid(node.texture.handle))
    {
        paint.texture = node.texture;
    }
#else
    PYCO_UNUSED(app);
#endif
    return paint;
}

// A kind's color: the header's fill, the app's word over the look's.
static ui::paint_t _accent(node_kind_t kind)
{
    switch (kind)
    {
    case node_kind_t::noise:
    case node_kind_t::gradient:
    case node_kind_t::shape:
        return ui::solid({0.49f, 0.36f, 0.75f, 1.0f}); // generators
    case node_kind_t::levels:
    case node_kind_t::curve:
    case node_kind_t::gradient_map:
        return ui::solid({0.18f, 0.55f, 0.52f, 1.0f}); // adjustments
    case node_kind_t::blend:
        return ui::solid({0.78f, 0.45f, 0.17f, 1.0f});
    case node_kind_t::output:
    case node_kind_t::count:
        break;
    }
    return ui::solid({0.31f, 0.42f, 0.56f, 1.0f});
}

// A labelled row of a node's body: its name, and a control after it.
static void _row_label(ui::builder_t frame, const char *label)
{
    ui::text_muted(frame, label, {.width = ui::fixed(52.0f)});
}

// What a node holds: its picture and its kind's own controls. A control's `changed` works the picture
// out live; its commit is the history's step.
static void _body(ui::builder_t frame, app_t *app, node_data_t *node)
{
    ui::box(frame, {.id = "picture", .width = ui::fixed(THUMBNAIL), .height = ui::fixed(THUMBNAIL), .style = {.fill = _picture(*app, *node), .corner_radius = ui::corners(2.0f)}});
    parameters_t &parameters = node->parameters;
    bool changed = false;
    bool committed = false;
    const ui::number_field_options_t integer = {.minimum = 1.0, .maximum = 64.0, .step = 1.0, .decimals = 0, .width = 92.0f};
    switch (node->kind)
    {
    case node_kind_t::noise:
    {
        ui::begin_box(frame, {.id = "seed row", .direction = ui::direction_t::row, .gap = ui::points(6.0f), .align_y = ui::alignment_t::center});
        _row_label(frame, "Seed");
        ui::field_event_t seed = ui::number_field(frame, "##seed", &parameters.seed, {.minimum = 0.0, .maximum = 9999.0, .step = 1.0, .decimals = 0, .width = 92.0f});
        ui::end_box(frame);
        ui::begin_box(frame, {.id = "scale row", .direction = ui::direction_t::row, .gap = ui::points(6.0f), .align_y = ui::alignment_t::center});
        _row_label(frame, "Scale");
        ui::field_event_t scale = ui::number_field(frame, "##scale", &parameters.scale, integer);
        ui::end_box(frame);
        ui::begin_box(frame, {.id = "octaves row", .direction = ui::direction_t::row, .gap = ui::points(6.0f), .align_y = ui::alignment_t::center});
        _row_label(frame, "Octaves");
        ui::field_event_t octaves = ui::number_field(frame, "##octaves", &parameters.octaves, {.minimum = 1.0, .maximum = 8.0, .step = 1.0, .decimals = 0, .width = 92.0f});
        ui::end_box(frame);
        changed = seed.changed || seed.cancelled || scale.changed || scale.cancelled || octaves.changed || octaves.cancelled;
        committed = seed.committed || scale.committed || octaves.committed;
        break;
    }
    case node_kind_t::gradient:
        if (ui::dropdown(frame, "##direction", DIRECTION_NAMES, PYCO_COUNT_OF(DIRECTION_NAMES), &parameters.direction, 128.0f))
        {
            changed = committed = true;
        }
        break;
    case node_kind_t::shape:
    {
        if (ui::dropdown(frame, "##shape", SHAPE_NAMES, PYCO_COUNT_OF(SHAPE_NAMES), &parameters.shape, 128.0f))
        {
            changed = committed = true;
        }
        ui::begin_box(frame, {.id = "size row", .direction = ui::direction_t::row, .gap = ui::points(6.0f), .align_y = ui::alignment_t::center});
        _row_label(frame, "Size");
        ui::field_event_t size = ui::number_field(frame, "##size", &parameters.size, {.minimum = 0.05, .maximum = 1.0, .step = 0.01, .width = 92.0f});
        ui::end_box(frame);
        changed = changed || size.changed || size.cancelled;
        committed = committed || size.committed;
        break;
    }
    case node_kind_t::levels:
    {
        ui::levels_event_t levels = ui::levels(frame, "##levels", &parameters.levels, {.width = 210.0f, .no_auto = true, .histogram = &node->histogram});
        changed = levels.changed || levels.cancelled;
        committed = levels.committed;
        // the white handle on the input track, where the selftest aims: the control's own names for it
        uint64_t control = ui::id(frame, "##levels");
        node->levels_white = ui::element_result(frame, ui::child_id(ui::child_id(control, "input_track"), "white")).rectangle;
        break;
    }
    case node_kind_t::curve:
    {
        ui::curve_event_t curve = ui::curve_editor(frame, "##curve", &node->curve, {.width = 188.0f, .height = 132.0f, .lock_ends = true});
        changed = curve.changed || curve.cancelled;
        committed = curve.committed;
        uint64_t control = ui::id(frame, "##curve");
        node->curve_point = ui::element_result(frame, ui::child_id(control, "point", 2)).rectangle; // its second point: the first after the left end
        break;
    }
    case node_kind_t::gradient_map:
    {
        ui::field_event_t map = ui::gradient_field(frame, "##map", &parameters.map, {.width = 152.0f});
        changed = map.changed || map.cancelled;
        committed = map.committed;
        break;
    }
    case node_kind_t::blend:
    {
        if (ui::dropdown(frame, "##mode", BLEND_NAMES, PYCO_COUNT_OF(BLEND_NAMES), &parameters.mode, 152.0f))
        {
            changed = committed = true;
        }
        ui::begin_box(frame, {.id = "opacity row", .direction = ui::direction_t::row, .gap = ui::points(6.0f), .align_y = ui::alignment_t::center});
        _row_label(frame, "Opacity");
        ui::field_event_t opacity = ui::number_field(frame, "##opacity", &parameters.opacity, {.minimum = 0.0, .maximum = 100.0, .step = 1.0, .decimals = 0, .unit = "%", .width = 92.0f});
        ui::end_box(frame);
        changed = changed || opacity.changed || opacity.cancelled;
        committed = committed || opacity.committed;
        break;
    }
    case node_kind_t::output:
    case node_kind_t::count:
        break;
    }
    if (changed)
    {
        _changed(app, node);
    }
    if (committed)
    {
        _record_parameters(app, node);
    }
}

// The add menu, asked at a point of the diagram - from the ground's menu, a double click there, or a wire
// let go on the ground, whose port the new node comes connected to.
static void _ask_add(ui::builder_t frame, app_t *app, float64_t x, float64_t y, uint64_t from)
{
    app->add_x = x;
    app->add_y = y;
    app->add_from = from;
    ui::open_popup_at(frame, "add node", ui::diagram_to_screen(app->view, x, y));
}

// Is a point the diagram's ground - nothing the last frame drew there but wires? The view tells a
// connection let go over anything that took nothing, a port that refused it among them; one let go over
// a node or a port was aimed at it, and the add menu is offered on the ground alone.
static bool _on_ground(ui::builder_t frame, const app_t &app, float64_t x, float64_t y)
{
    ui::diagram_hit_t hit = {};
    return !ui::diagram_hit_at(frame, app.view, x, y, 0.0f, &hit) || hit.element == diagram::element_t::wire;
}

static void _add_from_menu(app_t *app, node_kind_t kind)
{
    list_t<diagram::edit_t> edits = {};
    list_init(&edits, allocator_temporary());
    diagram::node_t made = _add_node(app, kind, app->add_x, app->add_y, _defaults(kind), &edits);
    diagram::port_description_t from = {};
    if (app->add_from && diagram::describe(app->graph, diagram::port_t{app->add_from}, &from))
    {
        // the first of the new node's ports on the other side that takes it, by the app's own rule
        bool from_output = from.direction == diagram::direction_t::out;
        for (uint32_t index = 0; index < PORT_COUNTS[(uint32_t)kind]; index++)
        {
            const port_shape_t &shape = PORTS[(uint32_t)kind][index];
            if (shape.output == from_output)
            {
                continue;
            }
            diagram::port_t other = diagram::port(app->graph, made, shape.name);
            if (_accepts(app, diagram::port_t{from.id}, other))
            {
                uint64_t out = from_output ? from.id : other.id;
                uint64_t in = from_output ? other.id : from.id;
                diagram::connect(&app->graph, diagram::endpoint_t{out}, diagram::endpoint_t{in}, diagram::shape_t::curve, &edits);
                break;
            }
        }
    }
    _record_graph(app, edits.data, edits.length);
    const uint64_t selected[1] = {made.id};
    diagram::clear_selection(&app->graph);
    diagram::select(&app->graph, selected, 1);
    diagram::set_active(&app->graph, made.id);
    app->dirty = true;
    snprintf(app->message, sizeof(app->message), "%s added", NODE_TITLES[(uint32_t)kind]);
}

static void _diagram(ui::builder_t frame, app_t *app)
{
    const ui::diagram_kind_t kinds[2] = {
        {GRAYSCALE, ui::solid({0.77f, 0.77f, 0.77f, 1.0f}), 2.0f},
        {COLOR, ui::solid({0.90f, 0.70f, 0.31f, 1.0f}), 2.5f},
    };
    ui::diagram_options_t options = {};
    options.interactions = ui::DIAGRAM_INTERACTIVE;
    options.snap = app->snap;
    options.overview = app->overview;
    options.kinds = kinds;
    options.kind_count = 2;
    options.accepts = _accepts;
    options.meaning = _meaning;
    options.clipboard_format = CLIPBOARD_FORMAT.text;
    options.user_data = app;
    options.wire_shape = diagram::shape_t::curve;
    options.box = {.id = "graph", .width = ui::grow(), .height = ui::grow()};
    app->graph_box = ui::id(frame, "graph");
    ui::diagram_event_t event = ui::begin_diagram(frame, &app->view, &app->graph, options);
    uint32_t count = 0;
    const uint64_t *seen = ui::diagram_seen(app->view, &count);
    for (uint32_t index = 0; index < count; index++)
    {
        diagram::node_t node = {seen[index]};
        node_data_t *data = _node(*app, node.id);
        node_kind_t kind = data ? data->kind : node_kind_t::output;
        ui::diagram_detail_t detail = ui::begin_diagram_node(frame, &app->view, node, {.title = data ? NODE_TITLES[(uint32_t)kind] : "?", .accent = _accent(kind), .width = NODE_WIDTHS[(uint32_t)kind]});
        if (detail == ui::diagram_detail_t::whole && data)
        {
            _body(frame, app, data);
        }
        if (detail != ui::diagram_detail_t::none)
        {
            ui::end_diagram_node(frame, &app->view);
        }
        if (data && detail != ui::diagram_detail_t::none)
        {
            // the chevron, for the selftest's aim: the view's own names for the node's parts
            uint64_t content = ui::child_id(ui::child_id(app->graph_box, "canvas"), "content");
            data->chevron = ui::element_result(frame, ui::child_id(ui::child_id(ui::child_id(content, "node", node.id), "header"), "chevron")).rectangle;
        }
    }
    ui::end_diagram(frame, &app->view);
    app->event = event;

    // what the view did, and what the app does with it
    if (event.committed)
    {
        _record_graph(app, event.edits, event.edit_count);
        app->dirty = true;
    }
    if (event.pasted)
    {
        _pasted(app, event);
    }
    if (event.context_menu && !event.node.id)
    {
        _ask_add(frame, app, event.x, event.y, 0);
    }
    else if (event.context_menu)
    {
        ui::open_popup_at(frame, "node menu", ui::diagram_to_screen(app->view, event.x, event.y));
    }
    if (event.double_clicked)
    {
        _ask_add(frame, app, event.x, event.y, 0);
    }
    if (event.wire_dropped && _on_ground(frame, *app, event.x, event.y))
    {
        _ask_add(frame, app, event.x, event.y, event.dropped_from.id);
    }
    app->add_shown = ui::is_popup_open(frame, "add node");
    if (ui::begin_popup(frame, "add node"))
    {
        ui::text_muted(frame, app->add_from ? "Add and connect" : "Add a node");
        for (uint32_t kind = 0; kind < (uint32_t)node_kind_t::count; kind++)
        {
            if (ui::menu_item(frame, NODE_TITLES[kind]))
            {
                _add_from_menu(app, (node_kind_t)kind);
            }
        }
        ui::end_popup(frame);
    }
    if (ui::begin_popup(frame, "node menu"))
    {
        if (ui::menu_item(frame, "Delete"))
        {
            uint32_t selected = 0;
            const uint64_t *ids = diagram::selection(app->graph, &selected);
            list_t<diagram::edit_t> edits = {};
            list_init(&edits, allocator_temporary());
            diagram::remove(&app->graph, ids, selected, diagram::flow_t::across, &edits); // the view's flow, across
            _record_graph(app, edits.data, edits.length);
            app->dirty = true;
        }
        ui::end_popup(frame);
    }
}

// The right pane: the active node's picture as large as the pane is wide - Substance's 2D view.
static void _preview(ui::builder_t frame, app_t *app)
{
    ui::begin_box(frame, {.id = "preview", .width = ui::grow(), .height = ui::grow(), .padding = ui::edges(14.0f), .gap = ui::points(10.0f)});
    const node_data_t *node = _node(*app, diagram::active(app->graph));
    if (!node)
    {
        ui::text_muted(frame, "Select a node to see what it makes.");
        ui::end_box(frame);
        return;
    }
    ui::heading(frame, NODE_TITLES[(uint32_t)node->kind]);
    float32_t side = maximum(app->pane - 28.0f, 64.0f);
    ui::box(frame, {.id = "large", .width = ui::fixed(side), .height = ui::fixed(side), .style = {.fill = _picture(*app, *node), .corner_radius = ui::corners(3.0f)}});
    ui::text_muted(frame, ui::format(frame, "%u x %u, computed %u time%s", app->picture_size, app->picture_size, node->serial, node->serial == 1 ? "" : "s"));
    ui::end_box(frame);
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
    ui::statusbar_item(frame, ui::format(frame, "%u nodes, %u wires", nodes, wires), ui::statusbar_item_kind_t::accent);
    ui::statusbar_item(frame, ui::format(frame, "%u selected", selected));
    ui::statusbar_item(frame, ui::format(frame, "%u worked out in %.1f ms", app->computed, app->evaluate_time * 1000.0));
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

// The chords that are the app's: undo and redo, on an item round the whole window, so they reach it
// from wherever the keyboard is - the canvas, a field in a node that does not take them - routed
// innermost first.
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
    _toolbar(frame, app);
    const ui::pane_options_t workspace = {.split = ui::split_axis_t::columns, .size = &app->pane, .minimum_first = 360.0f, .minimum_second = 220.0f, .track_second = true};
    ui::begin_pane(frame, "workspace", workspace);
    _diagram(frame, app);
    ui::split_next(frame, workspace);
    _preview(frame, app);
    ui::end_pane(frame);
    _statusbar(frame, app);
    ui::end_box(frame); // the window
}

// ---- the selftest ----------------------------------------------------------------------------------
// The gestures through the whole real chain: a pushed SDL event, application's translation, the ui's
// poll hook, the resolve. A press, each motion and the release go on frames of their own, and every
// motion carries its deltas, the core's drag threshold being a sum of them. On a scene of its own at a
// view zoom of 0.8: a noise into levels into a curve, a gradient map and a blend with nothing wired.

static void _check(selftest_t *test, bool ok, const char *what)
{
    test->checks++;
    if (!ok)
    {
        test->failures++;
        log_error("node_graph selftest: %s", what);
    }
}

static SDL_WindowID _window_id(application::window_t window) { return SDL_GetWindowID(application::sdl_window(window)); }

static void _push_motion(application::window_t window, selftest_t *test, vector2_t to, bool held)
{
    SDL_Event event = {};
    event.type = SDL_EVENT_MOUSE_MOTION;
    event.motion.windowID = _window_id(window);
    event.motion.state = held ? SDL_BUTTON_LMASK : 0;
    event.motion.x = to.x;
    event.motion.y = to.y;
    event.motion.xrel = to.x - test->pointer.x;
    event.motion.yrel = to.y - test->pointer.y;
    SDL_PushEvent(&event);
    test->pointer = to;
}

static void _push_button(application::window_t window, const selftest_t &test, bool down)
{
    SDL_Event event = {};
    event.type = down ? SDL_EVENT_MOUSE_BUTTON_DOWN : SDL_EVENT_MOUSE_BUTTON_UP;
    event.button.windowID = _window_id(window);
    event.button.button = SDL_BUTTON_LEFT;
    event.button.down = down;
    event.button.clicks = 1;
    event.button.x = test.pointer.x;
    event.button.y = test.pointer.y;
    SDL_PushEvent(&event);
}

static void _push_wheel(application::window_t window, const selftest_t &test, float32_t notches)
{
    SDL_Event event = {};
    event.type = SDL_EVENT_MOUSE_WHEEL;
    event.wheel.windowID = _window_id(window);
    event.wheel.direction = SDL_MOUSEWHEEL_NORMAL;
    event.wheel.y = notches;
    event.wheel.integer_y = (Sint32)notches;
    event.wheel.mouse_x = test.pointer.x;
    event.wheel.mouse_y = test.pointer.y;
    SDL_PushEvent(&event);
}

// A key with the platform's command modifier and, where said, Shift. SDL_PushEvent queues the key
// event and nothing else, where SDL's keyboard layer also stamps the modifier on every later event - so
// both halves: the key events, and SDL_SetModState, that layer's public door.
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

// A rectangle the frame recorded, in window points, at its middle.
static vector2_t _middle(const app_t &app, rectangle_t pixels) { return {(pixels.x + pixels.width * 0.5f) / app.points_scale, (pixels.y + pixels.height * 0.5f) / app.points_scale}; }

static vector2_t _port_at(const app_t &app, uint64_t node, const char *name)
{
    diagram::port_place_t placed = {};
    diagram::place(app.graph, diagram::port(app.graph, diagram::node_t{node}, name), diagram::flow_t::across, &placed);
    return _at(app, placed.x, placed.y);
}

static uint32_t _wires_into(const app_t &app, uint64_t node, const char *name)
{
    return diagram::wire_count(app.graph, diagram::endpoint_t{diagram::port(app.graph, diagram::node_t{node}, name).id});
}

// Pixels on a lattice that are not what the node's closed form says of its input: its kind's
// function of each input pixel, worked out from the value and never from the app's tables.
static uint32_t _wrong_pixels(const app_t &app, uint64_t id)
{
    const node_data_t *node = _node(app, id);
    const node_data_t *input = node ? _source(app, diagram::port(app.graph, diagram::node_t{id}, "in").id) : nullptr;
    if (!node || !input)
    {
        return UINT32_MAX;
    }
    uint32_t wrong = 0;
    uint32_t size = app.picture_size;
    for (uint32_t row = 1; row < size; row += 13)
    {
        for (uint32_t column = 2; column < size; column += 11)
        {
            size_t at = ((size_t)row * size + column) * 4;
            const uint8_t *from = input->picture.pixels + at;
            const uint8_t *to = node->picture.pixels + at;
            for (uint32_t channel = 0; channel < 3; channel++)
            {
                uint32_t expected = 0;
                if (node->kind == node_kind_t::levels)
                {
                    const ui::levels_value_t &levels = node->parameters.levels;
                    expected = _byte(ui::levels_apply(levels.channel[channel], ui::levels_apply(levels.master, (float32_t)from[channel] / 255.0f)));
                }
                else if (node->kind == node_kind_t::curve)
                {
                    expected = _byte(ui::curve_evaluate(node->curve, (float32_t)from[channel] / 255.0f));
                }
                else if (node->kind == node_kind_t::gradient_map)
                {
                    color_t mapped = gradient_evaluate(node->parameters.map, (float32_t)_luma(from[0], from[1], from[2]) / 255.0f);
                    expected = _byte(channel == 0 ? mapped.r : channel == 1 ? mapped.g
                                                                            : mapped.b);
                }
                wrong += to[channel] == expected ? 0u : 1u;
            }
        }
    }
    return wrong;
}

static bool _same_color(color_t one, color_t two) { return fabsf(one.r - two.r) < 1.0e-4f && fabsf(one.g - two.g) < 1.0e-4f && fabsf(one.b - two.b) < 1.0e-4f && fabsf(one.a - two.a) < 1.0e-4f; }

// **The graph follows the theme** - what it failed to do while its look named fixed colors: the
// ground and the nodes stand at the look's tokens under the preset in force and under another, set as the
// statusbar sets one, and the two differ. Then the preset in force again.
static void _check_look_follows(app_t *app, selftest_t *test)
{
    ui::theme_preset_t first = app->preset;
    ui::theme_preset_t other = first == ui::theme_preset_t::light ? ui::theme_preset_t::dark : ui::theme_preset_t::light;
    const ui::theme_preset_t presets[3] = {first, other, first};
    color_t grounds[3] = {};
    for (uint32_t pass = 0; pass < 3; pass++)
    {
        ui::set_theme(app->panel, presets[pass]);
        ui::theme_t tokens = ui::theme_tokens(presets[pass]);
        ui::style_t ground = ui::theme_style(app->panel, "diagram.ground");
        ui::style_t node = ui::theme_style(app->panel, "diagram.node");
        grounds[pass] = ground.fill.color;
        _check(test, _same_color(ground.fill.color, tokens.background_recessed) && _same_color(ground.border.color, tokens.border), "the graph's ground is not its preset's tokens");
        _check(test, _same_color(node.fill.color, tokens.background_raised) && _same_color(node.border.color, tokens.chrome_border), "the graph's nodes are not their preset's tokens");
    }
    _check(test, !_same_color(grounds[0], grounds[1]), "the graph's ground did not change with the preset");
}

static void _selftest_scene(app_t *app, selftest_t *test)
{
    diagram::graph_clear(&app->graph);
    _stack_clear(&app->undo_stack);
    _stack_clear(&app->redo_stack);
    diagram::node_t noise = _add_node(app, node_kind_t::noise, 0.0, 0.0, _defaults(node_kind_t::noise), nullptr);
    diagram::node_t levels = _add_node(app, node_kind_t::levels, 240.0, 0.0, _defaults(node_kind_t::levels), nullptr);
    diagram::node_t curve = _add_node(app, node_kind_t::curve, 560.0, 0.0, _defaults(node_kind_t::curve), nullptr);
    diagram::node_t map = _add_node(app, node_kind_t::gradient_map, 240.0, 460.0, _defaults(node_kind_t::gradient_map), nullptr);
    diagram::node_t blend = _add_node(app, node_kind_t::blend, 560.0, 380.0, _defaults(node_kind_t::blend), nullptr);
    node_data_t *curve_data = _node(*app, curve.id);
    ui::curve_insert(&curve_data->curve, 0.5f); // a point in the middle, at the identity's height
    _copy_points(&curve_data->committed_curve, curve_data->curve.points);
    _wire(app, noise, "out", levels, "in");
    _wire(app, levels, "out", curve, "in");
    test->noise = noise.id;
    test->levels = levels.id;
    test->curve = curve.id;
    test->map = map.id;
    test->blend = blend.id;
    diagram::clear_selection(&app->graph);
    app->snap = false; // a drag lands where the pointer puts it, and the check is exact
    app->view = {};
    app->view.x = -30.0;
    app->view.y = -30.0;
    app->view.zoom = 0.8f;
    app->dirty = true;
}

static void _selftest_step(app_t *app, selftest_t *test)
{
    application::window_t window = app->window;
    switch (test->step)
    {
    case 0:
        _check(test, app->look_loaded, "the look did not load whole");
        _selftest_scene(app, test);
        break;
    case 6:
    {
        // the scene worked out: the levels at the identity pass the noise on, the curve its own of it
        _check(test, _wrong_pixels(*app, test->levels) == 0, "the levels' picture is not its closed form of the noise");
        _check(test, _wrong_pixels(*app, test->curve) == 0, "the curve's picture is not its closed form of the levels'");
        // 1. a header drag: the gradient map's record moves by the drag over the zoom
        diagram::describe(app->graph, diagram::node_t{test->map}, &test->moved_before);
        _push_motion(window, test, _at(*app, test->moved_before.x + 40.0, test->moved_before.y + 10.0), false);
        break;
    }
    case 7:
        _push_button(window, *test, true);
        break;
    case 8:
        _push_motion(window, test, {test->pointer.x + 20.0f, test->pointer.y + 10.0f}, true);
        break;
    case 9:
        _push_motion(window, test, {test->pointer.x + 20.0f, test->pointer.y + 10.0f}, true);
        break;
    case 10:
        _push_button(window, *test, false);
        break;
    case 12:
    {
        diagram::node_description_t after = {};
        diagram::describe(app->graph, diagram::node_t{test->map}, &after);
        _check(test, fabs(after.x - test->moved_before.x - 40.0 / 0.8) < 1.0e-3 && fabs(after.y - test->moved_before.y - 20.0 / 0.8) < 1.0e-3, "a header dragged 40 x 20 points at 0.8 did not move its node 50 x 25 units");
        // 2. the noise's output dragged to the gradient map's input: a wire, and the map worked out
        _push_motion(window, test, _port_at(*app, test->noise, "out"), false);
        break;
    }
    case 13:
        _push_button(window, *test, true);
        break;
    case 14:
    {
        vector2_t to = _port_at(*app, test->map, "in");
        _push_motion(window, test, {(test->pointer.x + to.x) * 0.5f, (test->pointer.y + to.y) * 0.5f}, true);
        break;
    }
    case 15:
        _push_motion(window, test, _port_at(*app, test->map, "in"), true);
        break;
    case 16:
        _push_button(window, *test, false);
        break;
    case 19:
        _check(test, _wires_into(*app, test->map, "in") == 1, "a drag from the noise's output to the map's input made no wire");
        _check(test, _wrong_pixels(*app, test->map) == 0, "the map's picture is not its closed form of the noise");
        // 3. a refused connection: the levels' color into the blend's grayscale mask makes nothing
        _push_motion(window, test, _port_at(*app, test->levels, "out"), false);
        break;
    case 20:
        _push_button(window, *test, true);
        break;
    case 21:
    {
        vector2_t to = _port_at(*app, test->blend, "mask");
        _push_motion(window, test, {(test->pointer.x + to.x) * 0.5f, (test->pointer.y + to.y) * 0.5f}, true);
        break;
    }
    case 22:
        _push_motion(window, test, _port_at(*app, test->blend, "mask"), true);
        break;
    case 23:
        _push_button(window, *test, false);
        break;
    case 26:
    {
        _check(test, _wires_into(*app, test->blend, "mask") == 0, "color into a grayscale mask was connected");
        _check(test, !app->add_shown, "a connection let go over a port that refused it offered to add a node there");
        // 4. a connection let go on the ground: the add menu at that point, for the port it came from
        diagram::port_place_t from = {};
        diagram::place(app->graph, diagram::port(app->graph, diagram::node_t{test->curve}, "out"), diagram::flow_t::across, &from);
        test->ground_x = from.x + 160.0;
        test->ground_y = from.y + 30.0;
        _push_motion(window, test, _port_at(*app, test->curve, "out"), false);
        break;
    }
    case 27:
        _push_button(window, *test, true);
        break;
    case 28:
    {
        vector2_t to = _at(*app, test->ground_x, test->ground_y);
        _push_motion(window, test, {(test->pointer.x + to.x) * 0.5f, (test->pointer.y + to.y) * 0.5f}, true);
        break;
    }
    case 29:
        _push_motion(window, test, _at(*app, test->ground_x, test->ground_y), true);
        break;
    case 30:
        _push_button(window, *test, false);
        break;
    case 32:
        _check(test, app->add_shown && app->add_from == diagram::port(app->graph, diagram::node_t{test->curve}, "out").id, "a connection let go on the ground did not offer to add a node for its port");
        _check(test, _wires_into(*app, test->curve, "out") == 0 && app->undo_stack.length == 2, "a connection let go on the ground changed the graph");
        _push_key(window, SDL_SCANCODE_ESCAPE, SDLK_ESCAPE, SDL_KMOD_NONE, true);
        break;
    case 33:
        _push_key(window, SDL_SCANCODE_ESCAPE, SDLK_ESCAPE, SDL_KMOD_NONE, false);
        break;
    case 34:
    {
        _check(test, !app->add_shown, "Escape did not close the add menu");
        // 5. the levels' white handle, dragged left inside its node
        node_data_t *levels = _node(*app, test->levels);
        test->white_before = levels ? (levels->parameters.levels.master.input_white == 0.0f ? 1.0f : levels->parameters.levels.master.input_white) : 0.0f;
        test->noise_serial = _node(*app, test->noise)->serial;
        _check(test, levels && levels->levels_white.width > 0.0f, "the levels' white handle was never laid out");
        _push_motion(window, test, levels ? _middle(*app, levels->levels_white) : test->pointer, false);
        break;
    }
    case 35:
        _push_button(window, *test, true);
        break;
    case 36:
        _push_motion(window, test, {test->pointer.x - 20.0f, test->pointer.y}, true);
        break;
    case 37:
        _push_motion(window, test, {test->pointer.x - 40.0f, test->pointer.y}, true);
        break;
    case 38:
        _push_button(window, *test, false);
        break;
    case 40:
    {
        const node_data_t *levels = _node(*app, test->levels);
        _check(test, levels && levels->parameters.levels.master.input_white > 0.0f && levels->parameters.levels.master.input_white < test->white_before - 0.05f, "the white handle dragged left did not lower the white point");
        // the control is solved at the view's zoom, and the handle stays under the pointer that dragged it
        _check(test, levels && fabsf(_middle(*app, levels->levels_white).x - test->pointer.x) <= 1.0f / app->points_scale, "the white handle does not stand under the pointer that dragged it");
        _check(test, _wrong_pixels(*app, test->levels) == 0, "the levels' picture is not its closed form after the drag");
        _check(test, _wrong_pixels(*app, test->curve) == 0, "the curve downstream was not worked out again");
        _check(test, _node(*app, test->noise)->serial == test->noise_serial, "the noise upstream was worked out again: a change works downstream alone");
        // 6. the curve's middle point, dragged up inside its node
        node_data_t *curve = _node(*app, test->curve);
        test->point_before = curve && curve->curve.points.length > 1 ? curve->curve.points.data[1].position.y : 0.0f;
        _check(test, curve && curve->curve_point.width > 0.0f, "the curve's point was never laid out");
        _push_motion(window, test, curve ? _middle(*app, curve->curve_point) : test->pointer, false);
        break;
    }
    case 41:
        _push_button(window, *test, true);
        break;
    case 42:
        _push_motion(window, test, {test->pointer.x, test->pointer.y - 12.0f}, true);
        break;
    case 43:
        _push_motion(window, test, {test->pointer.x, test->pointer.y - 18.0f}, true);
        break;
    case 44:
        _push_button(window, *test, false);
        break;
    case 46:
    {
        const node_data_t *curve = _node(*app, test->curve);
        _check(test, curve && curve->curve.points.length == 3 && curve->curve.points.data[1].position.y > test->point_before + 0.05f, "the curve's point dragged up did not rise");
        _check(test, curve && fabsf(_middle(*app, curve->curve_point).y - test->pointer.y) <= 1.0f / app->points_scale, "the curve's point does not stand under the pointer that dragged it");
        _check(test, _wrong_pixels(*app, test->curve) == 0, "the curve's picture is not its closed form after the drag");
        // 7. the noise's chevron: it collapses, and its output gathers to its header
        node_data_t *noise = _node(*app, test->noise);
        test->port_before = _port_at(*app, test->noise, "out");
        _check(test, noise && noise->chevron.width > 0.0f, "the noise's chevron was never laid out");
        _push_motion(window, test, noise ? _middle(*app, noise->chevron) : test->pointer, false);
        break;
    }
    case 47:
        _push_button(window, *test, true);
        break;
    case 48:
        _push_button(window, *test, false);
        break;
    case 50:
    {
        diagram::node_description_t noise = {};
        diagram::describe(app->graph, diagram::node_t{test->noise}, &noise);
        _check(test, noise.collapsed, "the chevron did not collapse the noise");
        _push_motion(window, test, test->port_before, false);
        break;
    }
    case 51:
        _check(test, app->event.hovered.element != diagram::element_t::port, "the collapsed noise's output is still a port where it stood open");
        // 8. Control or Command with the wheel: the zoom about the pointer, over the ground
        _push_motion(window, test, _at(*app, 470.0, 300.0), false);
        break;
    case 52:
        _push_key(window, COMMAND_KEY == SDL_KMOD_LGUI ? SDL_SCANCODE_LGUI : SDL_SCANCODE_LCTRL, COMMAND_KEY == SDL_KMOD_LGUI ? SDLK_LGUI : SDLK_LCTRL, COMMAND_KEY, true);
        break;
    case 53:
        test->zoom_before = app->view.zoom;
        ui::diagram_from_screen(app->view, test->pointer, &test->under_x, &test->under_y);
        _push_wheel(window, *test, 1.0f);
        break;
    case 54:
    {
        float32_t expected = test->zoom_before * powf(2.0f, 1.0f / ui::DIAGRAM_ZOOM_NOTCHES);
        _check(test, fabsf(app->view.zoom - expected) <= expected * 1.0e-4f, "a wheel notch with the modifier did not zoom by a third of a doubling");
        float64_t x = 0.0;
        float64_t y = 0.0;
        ui::diagram_from_screen(app->view, test->pointer, &x, &y);
        float64_t bound = 1.0 / ((float64_t)app->view.zoom * (float64_t)app->points_scale) + 1.0e-3; // a device pixel either side, drawn
        _check(test, fabs(x - test->under_x) <= bound && fabs(y - test->under_y) <= bound, "the point under the pointer moved through the zoom");
        _push_key(window, COMMAND_KEY == SDL_KMOD_LGUI ? SDL_SCANCODE_LGUI : SDL_SCANCODE_LCTRL, COMMAND_KEY == SDL_KMOD_LGUI ? SDLK_LGUI : SDLK_LCTRL, SDL_KMOD_NONE, false);
        test->undo_presses = 0;
        break;
    }
    default:
        if (test->step >= 56 && test->step < 56 + 4 * 8)
        {
            // 9. Command Z until the history is empty, a press and a release on frames of their own
            uint32_t phase = (test->step - 56) % 4;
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
        else if (test->step == 56 + 4 * 8)
        {
            // the records as the scene made them: the map where it stood, no wire into it, the noise open,
            // the levels and the curve at their first settings - five steps, each put back
            _check(test, test->undo_presses == 5 && app->undo_stack.length == 0, "the history did not hold the five steps the gestures made");
            diagram::node_description_t map = {};
            diagram::node_description_t noise = {};
            diagram::describe(app->graph, diagram::node_t{test->map}, &map);
            diagram::describe(app->graph, diagram::node_t{test->noise}, &noise);
            _check(test, map.x == test->moved_before.x && map.y == test->moved_before.y, "Command Z did not put the map back where it stood");
            _check(test, _wires_into(*app, test->map, "in") == 0 && !noise.collapsed, "Command Z did not take the wire away and open the noise");
            const node_data_t *levels = _node(*app, test->levels);
            const node_data_t *curve = _node(*app, test->curve);
            _check(test, levels && levels->parameters.levels.master.input_white == 0.0f, "Command Z did not put the white point back");
            _check(test, curve && curve->curve.points.length == 3 && curve->curve.points.data[1].position.y == test->point_before, "Command Z did not put the curve's point back");
            _check(test, _wrong_pixels(*app, test->levels) == 0 && _wrong_pixels(*app, test->curve) == 0, "the pictures did not follow the history back");
            uint32_t diagnostics = 0;
            ui::diagnostics(app->panel, &diagnostics);
            _check(test, diagnostics == 0, "the frame has diagnostics");
            _check_look_follows(app, test);
            test->finished = true;
            application::request_quit();
        }
        break;
    }
    test->step++;
}

// ---- the benchmark ---------------------------------------------------------------------------------
// A thousand nodes in 250 chains of four - a noise into levels into a curve into a gradient map - each
// picture 64 x 64, on a hidden window. The evaluation's cost once, then the frames at three views: a
// screenful at zoom 1, everything at its header's detail, and a move of 50 nodes held by real events.
// A median, a p90, a p99 and the worst of the wall clock around the ui's own calls, and the core's phase
// record under it: printed, never asked.

constexpr uint32_t BENCHMARK_MAXIMUM_FRAMES = 2048;
constexpr uint32_t BENCHMARK_PHASES = 3;
static const char *const PHASE_NAMES[BENCHMARK_PHASES] = {"a screenful at zoom 1", "everything at its header's detail", "a move of 50 nodes held"};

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
    selftest_t pointer;                            // the pushed pointer, for the held move
    float64_t evaluate_seconds;
};

static void _benchmark_field(app_t *app, uint32_t nodes)
{
    uint32_t chains = maximum(nodes / 4, 1u);
    const node_kind_t KINDS[4] = {node_kind_t::noise, node_kind_t::levels, node_kind_t::curve, node_kind_t::gradient_map};
    for (uint32_t chain = 0; chain < chains; chain++)
    {
        float64_t x = (float64_t)(chain % 10) * 1080.0;
        float64_t y = (float64_t)(chain / 10) * 460.0;
        diagram::node_t made[4] = {};
        for (uint32_t link = 0; link < 4; link++)
        {
            parameters_t parameters = _defaults(KINDS[link]);
            parameters.seed = (float64_t)(chain * 4 + link);
            made[link] = _add_node(app, KINDS[link], x + (float64_t)link * 260.0, y, parameters, nullptr);
        }
        _wire(app, made[0], "out", made[1], "in");
        _wire(app, made[1], "out", made[2], "in");
        _wire(app, made[2], "out", made[3], "in");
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

static void _benchmark_line(benchmark_t *benchmark, const char *label, const float64_t *samples)
{
    memcpy(benchmark->sorted, samples, sizeof(float64_t) * benchmark->collected);
    qsort(benchmark->sorted, benchmark->collected, sizeof(float64_t), _compare_samples);
    printf("    %-16s %10.1f %10.1f %10.1f %10.1f\n", label, _percentile(benchmark->sorted, benchmark->collected, 0.5), _percentile(benchmark->sorted, benchmark->collected, 0.9),
           _percentile(benchmark->sorted, benchmark->collected, 0.99), _percentile(benchmark->sorted, benchmark->collected, 1.0));
}

static void _benchmark_report(benchmark_t *benchmark)
{
    printf("\n  %s: %u frame(s) after %u warm-up, microseconds\n", PHASE_NAMES[benchmark->phase], benchmark->collected, benchmark->warmup);
    printf("    %-16s %10s %10s %10s %10s\n", "", "median", "p90", "p99", "worst");
    _benchmark_line(benchmark, "frame (ui calls)", benchmark->samples);
    static const char *const LABELS[5] = {"  input", "  declaration", "  layout", "  emit", "  draw"};
    for (uint32_t series = 0; series < 5; series++)
    {
        float64_t column[BENCHMARK_MAXIMUM_FRAMES];
        for (uint32_t index = 0; index < benchmark->collected; index++)
        {
            column[index] = benchmark->phases[index][series];
        }
        _benchmark_line(benchmark, LABELS[series], column);
    }
    printf("    %u element(s), %u primitive(s), %u text leaf/leaves\n", benchmark->last.elements, benchmark->last.primitives, benchmark->last.texts);
}

// The phase's view, asked as it begins: the corner at zoom 1, everything fitted, or the corner again
// with fifty nodes selected and the first of them pressed by its header.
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
    selftest_t *pointer = &benchmark->pointer;
    if (benchmark->phase == 2)
    {
        // the held move: pressed on the first node's header in the warm-up's second frame, then the pointer
        // walks back and forth a few points a frame, the view moving the fifty every frame
        if (benchmark->frame == 2)
        {
            diagram::node_description_t first = {};
            uint32_t count = 0;
            const diagram::node_description_t *records = diagram::node_list(app->graph, &count);
            first = count ? records[0] : first;
            _push_motion(window, pointer, _at(*app, first.x + 40.0, first.y + 10.0), false);
        }
        else if (benchmark->frame == 3)
        {
            _push_button(window, *pointer, true);
        }
        else if (benchmark->frame > 3)
        {
            float32_t step = (benchmark->frame / 40) % 2 == 0 ? 3.0f : -3.0f;
            _push_motion(window, pointer, {pointer->pointer.x + step, pointer->pointer.y + step * 0.5f}, true);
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
            _push_button(window, *pointer, false);
        }
        _benchmark_report(benchmark);
        benchmark->phase++;
        benchmark->frame = 0;
        benchmark->collected = 0;
        if (benchmark->phase >= BENCHMARK_PHASES)
        {
            printf("\n  caveats\n");
            printf("    - CPU only: `draw` is the cost of recording the draw, never the GPU's own time.\n");
            printf("    - the move is held by pushed events, one motion a frame; the pictures are not worked out again by it.\n\n");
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
        printf("node_graph --rest: at rest, %.3f s - %s\n", rest->state.held, said);
    }
    else
    {
        printf("node_graph --rest: NOT AT REST - still asking after %.1f s: %s; --inspect says who asks\n", rest->state.held, said);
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
    // present are the window's cost, and the evaluation is printed on its own. `render` / `present` below.
    float64_t started = now();
    ui::builder_t frame = ui::begin(panel);
    _declare(frame, &app);
    ui::end(frame);
    float64_t elapsed = now() - started;
    // After the frame that changed something and before it is drawn: the frame that moved a handle shows
    // what it did.
    if (app.dirty || diagram::version(app.graph) != app.evaluated)
    {
        _evaluate(&app);
    }

    uint32_t diagnostic_count = 0;
    const ui::diagnostic_t *diagnostics = ui::diagnostics(panel, &diagnostic_count);
    for (uint32_t index = 0; index < diagnostic_count; index++)
    {
        log_warn("node_graph: %s", diagnostics[index].message);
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
    ui::theme_preset_t preset = ui::theme_preset_t::dark;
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
            benchmark_nodes = (uint32_t)strtoul(arguments[++index], nullptr, 10);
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
        tracking_set_scope(&tracking, "node_graph");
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
        application::make_window({.title = "pyco base - node graph", .width = window_width, .height = window_height, .hidden = hidden, .minimum_width = 720, .minimum_height = 480});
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
    app.jobs = jobs::create({.name = "node_graph", .allocator = allocator});
    if (!jobs::is_valid(app.jobs))
    {
        log_error("%s", error());
        return 1;
    }
    // the look: a style file and nothing else, in the theme's tokens, so it follows every preset
    app.look_loaded = ui::styles_load(panel, NODE_GRAPH_DIRECTORY "/assets/substance.pdoc");
    if (!app.look_loaded)
    {
        log_warn("node_graph: the look did not load whole: %s", error());
    }
    ui::show_inspector(panel, inspect);
    if (screenshot_path || benchmark || selftest)
    {
        ui::set_motion_scale(panel, 0.0f); // a picture, a measure and a check read no clock: a fit lands at once
    }

    app.graph.allocator = owner;
    list_init(&app.nodes, owner);
    map_init(&app.node_index, owner);
    list_init(&app.undo_stack, owner);
    list_init(&app.redo_stack, owner);
    app.picture_size = benchmark ? BENCHMARK_PICTURE_SIZE : PICTURE_SIZE;
    app.preset = preset;
    app.pane = PREVIEW_PANE;
    app.snap = true;
    app.overview = true;
    if (benchmark)
    {
        _benchmark_field(&app, benchmark_nodes);
        _evaluate(&app);
        BENCHMARK.active = true;
        BENCHMARK.nodes = benchmark_nodes;
        BENCHMARK.warmup = benchmark_warmup;
        BENCHMARK.frames = benchmark_frames;
        BENCHMARK.evaluate_seconds = app.evaluate_time;
        printf("benchmark: node_graph (pyco base ui core, %s backend), %u nodes, %u wires\n", software ? "software" : "gpu", benchmark_nodes / 4 * 4, benchmark_nodes / 4 * 3);
        printf("  the evaluation, once: %u pictures of %u x %u in %.1f ms\n", app.computed, app.picture_size, app.picture_size, app.evaluate_time * 1000.0);
        _benchmark_begin(&app, &BENCHMARK);
    }
    else
    {
        _material(&app);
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
    app.test = &loop.test;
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
        printf("node_graph selftest: %u check(s), %u failure(s)\n", loop.test.checks, loop.test.failures);
        result = loop.test.failures || !loop.test.finished ? 1 : 0;
    }

    ui::destroy(panel);
    jobs::destroy(app.jobs);
    _stack_clear(&app.undo_stack);
    _stack_clear(&app.redo_stack);
    list_free(&app.undo_stack);
    list_free(&app.redo_stack);
    for (uint32_t index = 0; index < app.nodes.length; index++)
    {
        _free_data(&app, app.nodes.data[index]);
    }
    list_free(&app.nodes);
    map_free(&app.node_index);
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
        log_info("node_graph: %llu live block(s), %llu byte(s); peak %llu", (unsigned long long)stats.live_count, (unsigned long long)stats.live_bytes, (unsigned long long)stats.peak_bytes);
        result = (!tracking_check(&tracking) || stats.live_count != 0) ? 1 : result;
        tracking_free(&tracking);
    }
    return result;
}
