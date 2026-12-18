// imaging: a small image tool - the consumer that proves the authoring family's controls together, the way
// workbook proved the grid. The canvas owns the window's middle; the adjustment stack in the right
// pane is Levels (the control over the histogram), Curves (the curve editor with the
// histogram behind it and the other channels faded through `others`) and a Gradient map (the gradient
// editor, the picture's luminance through `gradient_evaluate`), each with an opacity. Each is baked
// to a 256-entry table and the tables are applied on `parallel_for` over the rows into the working
// surface; the histogram of the result is binned on the workers through the histogram's own jobs
// door, and a selection limits both. The pipeline runs when something changed - an adjustment, an
// opacity, the selection, a new picture - and never per frame.
//
//   imaging                                   the generated picture under the stack
//   imaging --file <path>                     a PNG or BMP instead
//   imaging --seed <n>                        the generated picture's seed (default 2402)
//   imaging --plain                           the stack at identity: the picture as it is
//   imaging --select <x,y,w,h>                a selection, in image pixels, before the first frame
//   imaging --zoom <percent>                  the canvas at that zoom before the first frame; else it fits
//   imaging --scroll <points>                 the adjustments pane scrolled that far, for what a headless run has no wheel to reach
//   imaging --theme <name>                    default, dark, light, one_dark, tiniri_dark, tiniri_light
//   imaging --software                        the ui's software backend (always, in the nographics build)
//   imaging --width <w> --height <h>          the window, in points
//   imaging --inspect                         the inspector over it
//   imaging --screenshot out.png --frames N   render N frames, save the backbuffer, quit
//   imaging --track-memory --close-after N    every allocation through a tracking allocator; exit 1 on a leak
//   imaging --selftest                        the gestures through real SDL events and the pixels against
//                                             the closed forms, on a hidden window; exit 0 on pass
//   imaging --rest                            left alone on a hidden window until it asks for nothing;
//                                             exit 1 if it does not
//
// Everything a screenshot shows comes from the seed: the picture is generated, the stack's starting
// values are constants, and nothing reads the clock. A tool on `application::run`, at rest until
// there is a reason to draw: the stack is baked in the frame that changed it, and a picture the Open
// dialog chose arrives inside the loop's pump, which brings its frame.

#include "pyco_base.h"
#include "pyco_sdl.h" // --selftest pushes real mouse events, so the whole chain is exercised: SDL -> application -> the ui's hook -> the resolve
#include "imaging_icons.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

using namespace pyco;

// ---- the icons -------------------------------------------------------------------------------
// The example's own glyphs, named one by one in examples/CMakeLists.txt; the chrome's come from the
// built-in set, and neither is registered with the context.

static const shapes::figure_set_t &_icons()
{
    static const shapes::figure_set_t set = imaging_icons::set();
    return set;
}

static uint32_t _icon(const char *name)
{
    uint32_t index = 0;
    ui::icon_index(_icons(), name, &index);
    return index;
}

static uint32_t _builtin(const char *name)
{
    uint32_t index = 0;
    ui::icon_index(ui::builtin_icons(), name, &index);
    return index;
}

// ---- the model -------------------------------------------------------------------------------

constexpr uint32_t PICTURE_WIDTH = 512; // the generated picture
constexpr uint32_t PICTURE_HEIGHT = 320;
constexpr uint32_t DEFAULT_SEED = 2402;
constexpr uint32_t PIPELINE_ROWS = 16;      // rows a worker takes at a time
constexpr float32_t PANE_WIDTH = 360.0f;    // the adjustments pane, points
constexpr float32_t CURVES_HEIGHT = 220.0f; // the curve editor's plot, points: square, so this is its width too

enum class curve_channel_t : uint32_t
{
    rgb = 0, // the composite, applied to all three before a channel's own
    red,
    green,
    blue,
};
static const char *const CURVE_CHANNEL_NAMES[] = {"RGB", "Red", "Green", "Blue"};

// The adjustment stack, bottom to top: levels, curves, the gradient map. Every opacity is a percent.
struct adjustments_t
{
    ui::levels_value_t levels;
    float32_t levels_opacity;
    ui::curve_t curves[4];  // indexed by curve_channel_t: the composite and the three channels
    uint32_t curve_channel; // which the editor shows
    float32_t curves_opacity;
    gradient_t gradient_map;
    float32_t gradient_opacity;
};

// The stack baked: what a worker reads. A weight is an opacity in 256ths, so 100 % is exact.
struct tables_t
{
    uint8_t levels[3][256];
    uint8_t curves[3][256];
    uint8_t gradient[256][4]; // RGBA by the luminance of what levels and curves made
    uint32_t levels_weight, curves_weight, gradient_weight;
};

// One pipeline run, as the workers are handed it: every row is written, and the stack applies
// inside [left, right) x [top, bottom) - the selection, or the whole picture - and outside it the
// source shows.
struct run_t
{
    const tables_t *tables;
    const uint8_t *source;
    uint8_t *target;
    uint32_t width;
    uint32_t left, top, right, bottom;
};

static const char *const PRESET_LABELS[] = {"Default", "Dark", "Light", "One Dark", "Tiniri", "Tiniri Light"};
static const char *const THEME_NAMES[] = {"default", "dark", "light", "one_dark", "tiniri_dark", "tiniri_light"};

struct app_t
{
    allocator_t *allocator; // everything the example owns, so --track-memory sees it
    application::window_t window;
    ui::context_t panel;
    jobs::context_t jobs;
#if !defined(PYCO_NO_GRAPHICS)
    graphics::context_t gpu;
    graphics::texture_t texture; // the working surface, uploaded whole after every run
#endif
    image_t source;                   // the picture as it was opened or generated
    shapes::surface_t working;        // the stack applied: what the canvas draws and what its probe reads
    uint32_t source_serial;           // moves with every new picture
    ui::histogram_t source_histogram; // the source over the selection: what levels and curves draw behind their handles
    rectangle_t source_region;        // ...the region it was binned over, and for which picture
    uint32_t histogram_serial;
    ui::histogram_t result_histogram; // the result over the same region, at the top of the pane
    char name[128];
    adjustments_t stack;
    ui::canvas_t canvas;
    bool checkerboard, pixel_grid, rulers, snap;
    float32_t pane;
    ui::theme_preset_t preset;
    bool dirty;                        // the stack must run before this frame is drawn
    uint32_t runs;                     // how many times it has: the selftest's "never per frame"
    char message[160];                 // the statusbar's last word
    rectangle_t canvas_box;            // the canvas element as the last solve placed it, pixels
    ui::scroll_offset_t canvas_offset; // its scroll offset as this frame left it, points: what the selftest's pan reads
    float32_t points_scale;            // pixels per point, for the selftest's window points
    float32_t pane_scroll;             // --scroll: the adjustments pane's offset to start at, points; 0 once applied
};

// ---- the stack ---------------------------------------------------------------------------------

// A tone curve's identity: the two ends, automatic tangents, in the unit square.
static void _curve_identity(ui::curve_t *curve, allocator_t *allocator)
{
    curve->allocator = allocator;
    ui::curve_clear(curve);
    ui::curve_add(curve, {.position = {0.0f, 0.0f}});
    ui::curve_add(curve, {.position = {1.0f, 1.0f}});
}

static void _stack_identity(adjustments_t *stack, allocator_t *allocator)
{
    stack->levels = {};
    stack->levels_opacity = 100.0f;
    for (uint32_t channel = 0; channel < 4; channel++)
    {
        _curve_identity(&stack->curves[channel], allocator);
    }
    stack->curves_opacity = 100.0f;
    stack->gradient_map = gradient_two({0.0f, 0.0f, 0.0f, 1.0f}, {1.0f, 1.0f, 1.0f, 1.0f});
    stack->gradient_opacity = 0.0f;
}

// The stack a first frame opens on - a warm, contrasty grade, so the picture shows the stack doing
// something: levels closing in on the data, an S on the composite, red lifted and blue lowered in
// the mids, and a sunset map at a quarter over it all.
static void _stack_warm(adjustments_t *stack, allocator_t *allocator)
{
    _stack_identity(stack, allocator);
    stack->levels.master = {.input_black = 0.05f, .input_gamma = 1.12f, .input_white = 0.94f};
    ui::curve_t *rgb = &stack->curves[(uint32_t)curve_channel_t::rgb];
    ui::curve_clear(rgb);
    ui::curve_add(rgb, {.position = {0.0f, 0.0f}});
    ui::curve_add(rgb, {.position = {0.26f, 0.2f}});
    ui::curve_add(rgb, {.position = {0.74f, 0.82f}});
    ui::curve_add(rgb, {.position = {1.0f, 1.0f}});
    ui::curve_insert(&stack->curves[(uint32_t)curve_channel_t::red], 0.5f);
    stack->curves[(uint32_t)curve_channel_t::red].points.data[1].position.y = 0.55f;
    ui::curve_insert(&stack->curves[(uint32_t)curve_channel_t::blue], 0.5f);
    stack->curves[(uint32_t)curve_channel_t::blue].points.data[1].position.y = 0.46f;
    gradient_t sunset = {};
    gradient_add_stop(&sunset, {0.0f, {0.14f, 0.1f, 0.32f, 1.0f}, 0.0f});
    gradient_add_stop(&sunset, {0.4f, {0.62f, 0.18f, 0.45f, 1.0f}, 0.0f});
    gradient_add_stop(&sunset, {0.72f, {0.96f, 0.45f, 0.26f, 1.0f}, 0.0f});
    gradient_add_stop(&sunset, {1.0f, {0.99f, 0.84f, 0.38f, 1.0f}, 0.0f});
    sunset.space = color_space_t::oklab;
    stack->gradient_map = sunset;
    stack->gradient_opacity = 25.0f;
}

static uint8_t _byte(float32_t value)
{
    float32_t settled = clamp(value, 0.0f, 1.0f) * 255.0f + 0.5f; // levels_bake's rounding, so the two tables agree about a value
    return (uint8_t)(settled > 255.0f ? 255.0f : settled);
}

static uint32_t _weight(float32_t percent) { return (uint32_t)(clamp(percent, 0.0f, 100.0f) / 100.0f * 256.0f + 0.5f); }

// The luminance the gradient map is indexed by: the histogram's own weights - Rec. 709 over the
// sRGB-encoded values, in 16-bit fixed point - so the map's axis is the histogram's axis.
static uint32_t _luma(uint32_t red, uint32_t green, uint32_t blue)
{
    uint32_t luma = (13933u * red + 46871u * green + 4732u * blue + 32768u) >> 16;
    return luma > 255u ? 255u : luma;
}

static void _bake(const adjustments_t &stack, tables_t *tables)
{
    for (uint32_t channel = 0; channel < 3; channel++)
    {
        ui::levels_bake(stack.levels, channel, tables->levels[channel]);
    }
    // The composite first and then the channel's own - the order levels_bake composes in, and every
    // image tool's. Composed in float, so a value is rounded once rather than at each curve.
    float32_t composite[256];
    ui::curve_bake(stack.curves[(uint32_t)curve_channel_t::rgb], composite, 256, 0.0f, 1.0f);
    for (uint32_t channel = 0; channel < 3; channel++)
    {
        const ui::curve_t &own = stack.curves[channel + 1];
        for (uint32_t entry = 0; entry < 256; entry++)
        {
            tables->curves[channel][entry] = _byte(ui::curve_evaluate(own, clamp(composite[entry], 0.0f, 1.0f)));
        }
    }
    for (uint32_t entry = 0; entry < 256; entry++)
    {
        color_t mapped = gradient_evaluate(stack.gradient_map, (float32_t)entry / 255.0f);
        tables->gradient[entry][0] = _byte(mapped.r);
        tables->gradient[entry][1] = _byte(mapped.g);
        tables->gradient[entry][2] = _byte(mapped.b);
        tables->gradient[entry][3] = _byte(mapped.a);
    }
    tables->levels_weight = _weight(stack.levels_opacity);
    tables->curves_weight = _weight(stack.curves_opacity);
    tables->gradient_weight = _weight(stack.gradient_opacity);
}

static uint32_t _mix(uint32_t from, uint32_t to, uint32_t weight) { return (from * (256u - weight) + to * weight + 128u) >> 8; }

static void _apply(const tables_t &tables, uint8_t *pixel)
{
    uint32_t red = pixel[0];
    uint32_t green = pixel[1];
    uint32_t blue = pixel[2];
    red = _mix(red, tables.levels[0][red], tables.levels_weight);
    green = _mix(green, tables.levels[1][green], tables.levels_weight);
    blue = _mix(blue, tables.levels[2][blue], tables.levels_weight);
    red = _mix(red, tables.curves[0][red], tables.curves_weight);
    green = _mix(green, tables.curves[1][green], tables.curves_weight);
    blue = _mix(blue, tables.curves[2][blue], tables.curves_weight);
    // The map replaces a color by the run's color at its luminance; a stop's alpha lets the
    // color under it through, as the opacity does.
    const uint8_t *mapped = tables.gradient[_luma(red, green, blue)];
    uint32_t weight = (tables.gradient_weight * mapped[3] + 127u) / 255u;
    pixel[0] = (uint8_t)_mix(red, mapped[0], weight);
    pixel[1] = (uint8_t)_mix(green, mapped[1], weight);
    pixel[2] = (uint8_t)_mix(blue, mapped[2], weight);
}

static void _run_rows(void *user_data, uint32_t begin, uint32_t end, uint32_t worker_index)
{
    PYCO_UNUSED(worker_index);
    const run_t *run = (const run_t *)user_data;
    size_t stride = (size_t)run->width * 4;
    for (uint32_t row = begin; row < end; row++)
    {
        uint8_t *target = run->target + (size_t)row * stride;
        memcpy(target, run->source + (size_t)row * stride, stride);
        if (row < run->top || row >= run->bottom)
        {
            continue; // outside the selection the source shows
        }
        for (uint32_t column = run->left; column < run->right; column++)
        {
            _apply(*run->tables, target + (size_t)column * 4);
        }
    }
}

// Where the stack applies: the selection in whole pixels and inside the picture, or all of it.
static void _region(const app_t &app, uint32_t *left, uint32_t *top, uint32_t *right, uint32_t *bottom)
{
    uint32_t width = app.source.width;
    uint32_t height = app.source.height;
    *left = 0;
    *top = 0;
    *right = width;
    *bottom = height;
    if (!app.canvas.has_selection)
    {
        return;
    }
    const rectangle_t &selection = app.canvas.selection;
    *left = (uint32_t)clamp(floorf(selection.x + 0.5f), 0.0f, (float32_t)width);
    *top = (uint32_t)clamp(floorf(selection.y + 0.5f), 0.0f, (float32_t)height);
    *right = (uint32_t)clamp(floorf(selection.x + selection.width + 0.5f), (float32_t)*left, (float32_t)width);
    *bottom = (uint32_t)clamp(floorf(selection.y + selection.height + 0.5f), (float32_t)*top, (float32_t)height);
}

static bool _same_rectangle(rectangle_t first, rectangle_t second) { return first.x == second.x && first.y == second.y && first.width == second.width && first.height == second.height; }

// **The pipeline**: bake the stack, run it over the rows on the workers, bin the result where it
// applied - and the source there too, when the region or the picture is new - and hand the result
// to the gpu whole. Called when something changed, and never per frame.
static void _run_stack(app_t *app)
{
    app->dirty = false;
    if (!app->source.pixels || !app->working.pixels)
    {
        return;
    }
    tables_t tables = {};
    _bake(app->stack, &tables);
    run_t run = {&tables, app->source.pixels, app->working.pixels, app->source.width, 0, 0, 0, 0};
    _region(*app, &run.left, &run.top, &run.right, &run.bottom);
    jobs::parallel_for(app->jobs, app->source.height, PIPELINE_ROWS, _run_rows, &run);

    // The histograms, through the histogram's own jobs door: each batch of rows counted into a
    // partial of its own and merged, which is the one counting pass the library has. An empty
    // selection bins nothing - {} would be read as the whole picture.
    bool selected = app->canvas.has_selection;
    bool empty = run.right <= run.left || run.bottom <= run.top;
    rectangle_t region = selected ? rectangle_t{(float32_t)run.left, (float32_t)run.top, (float32_t)(run.right - run.left), (float32_t)(run.bottom - run.top)} : rectangle_t{};
    if (!_same_rectangle(region, app->source_region) || app->histogram_serial != app->source_serial)
    {
        ui::histogram_clear(&app->source_histogram);
        if (!empty)
        {
            ui::histogram_add_image(&app->source_histogram, app->source, region, app->jobs);
        }
        app->source_region = region;
        app->histogram_serial = app->source_serial;
    }
    ui::histogram_clear(&app->result_histogram);
    if (!empty)
    {
        ui::histogram_add_surface(&app->result_histogram, app->working, region, app->jobs);
    }
#if !defined(PYCO_NO_GRAPHICS)
    if (graphics::is_valid(app->gpu) && handle_is_valid(app->texture.handle))
    {
        // Whole, so it cycles: the frame the ui draws after this reads the new pixels, and the one
        // before it keeps the old ones.
        graphics::update(app->gpu, app->texture, app->working.pixels, app->working.width * app->working.height * 4);
    }
#endif
    app->runs++;
}

// ---- the picture -----------------------------------------------------------------------------

// A generated picture, the same for a seed on every run: a sky over ground, a field of soft noise
// over both, and three shapes drawn through `shapes` - mountains, a sun, and a rounded hole whose
// alpha falls to nothing, which is what the checkerboard is for.
static bool _generate(image_t *image, allocator_t *allocator, uint32_t seed)
{
    uint32_t width = PICTURE_WIDTH;
    uint32_t height = PICTURE_HEIGHT;
    image->width = width;
    image->height = height;
    image->allocator = allocator;
    image->pixels = allocate_array<uint8_t>(allocator, (size_t)width * height * 4);
    if (!image->pixels)
    {
        return false;
    }
    random_t random = {};
    random_seed(&random, seed);
    // A coarse lattice of values, bilinear between its points: variation a person reads as light
    // and haze rather than as grain.
    constexpr uint32_t LATTICE_X = 17;
    constexpr uint32_t LATTICE_Y = 11;
    float32_t lattice[LATTICE_Y][LATTICE_X];
    for (uint32_t row = 0; row < LATTICE_Y; row++)
    {
        for (uint32_t column = 0; column < LATTICE_X; column++)
        {
            lattice[row][column] = random_range(&random, -1.0f, 1.0f);
        }
    }
    const float32_t horizon = 0.6f;
    for (uint32_t row = 0; row < height; row++)
    {
        float32_t down = (float32_t)row / (float32_t)(height - 1);
        for (uint32_t column = 0; column < width; column++)
        {
            float32_t across = (float32_t)column / (float32_t)(width - 1);
            color_t color = {};
            if (down < horizon)
            {
                float32_t toward = down / horizon; // 0 at the top, 1 at the horizon
                color = {0.09f + 0.86f * toward * toward, 0.14f + 0.46f * toward, 0.36f + 0.02f * toward, 1.0f};
            }
            else
            {
                float32_t below = (down - horizon) / (1.0f - horizon);
                color = {0.24f - 0.14f * below + 0.05f * across, 0.27f - 0.15f * below, 0.12f - 0.05f * below, 1.0f};
            }
            float32_t lattice_x = across * (float32_t)(LATTICE_X - 1);
            float32_t lattice_y = down * (float32_t)(LATTICE_Y - 1);
            uint32_t cell_x = minimum((uint32_t)lattice_x, LATTICE_X - 2);
            uint32_t cell_y = minimum((uint32_t)lattice_y, LATTICE_Y - 2);
            float32_t fraction_x = lattice_x - (float32_t)cell_x;
            float32_t fraction_y = lattice_y - (float32_t)cell_y;
            float32_t top = lattice[cell_y][cell_x] + (lattice[cell_y][cell_x + 1] - lattice[cell_y][cell_x]) * fraction_x;
            float32_t bottom = lattice[cell_y + 1][cell_x] + (lattice[cell_y + 1][cell_x + 1] - lattice[cell_y + 1][cell_x]) * fraction_x;
            float32_t haze = (top + (bottom - top) * fraction_y) * 0.05f + random_range(&random, -0.012f, 0.012f);
            uint8_t *pixel = image->pixels + ((size_t)row * width + column) * 4;
            pixel[0] = _byte(color.r + haze);
            pixel[1] = _byte(color.g + haze);
            pixel[2] = _byte(color.b + haze);
            pixel[3] = 255;
        }
    }

    // The shapes, drawn onto the image's own pixels through a surface over them.
    shapes::surface_t surface = {width, height, image->pixels, allocator};
    shapes::mask_t mask = {};
    shapes::path_t path = {};
    if (!shapes::mask_init(&mask, allocator, width, height))
    {
        return false;
    }
    shapes::path_init(&path, allocator);
    // the sun, low over the horizon
    shapes::add_circle(&path, {(float32_t)width * 0.7f, (float32_t)height * 0.5f}, 30.0f);
    shapes::fill(&mask, path, shapes::transform_identity(), shapes::fill_rule_t::nonzero);
    shapes::composite(&surface, mask, {1.0f, 0.88f, 0.52f, 1.0f}, {0.0f, 0.0f});
    // the mountains across it, their peaks from the seed
    shapes::path_clear(&path);
    shapes::mask_clear(&mask);
    float32_t base = (float32_t)height * (horizon + 0.04f);
    shapes::move_to(&path, {0.0f, base});
    const uint32_t peaks = 7;
    for (uint32_t peak = 0; peak <= peaks; peak++)
    {
        float32_t x = (float32_t)width * ((float32_t)peak + 0.5f) / (float32_t)(peaks + 1);
        float32_t rise = random_range(&random, 36.0f, 92.0f);
        shapes::line_to(&path, {x - (float32_t)width / (float32_t)(peaks + 1) * 0.5f, base - rise * 0.35f});
        shapes::line_to(&path, {x, base - rise});
    }
    shapes::line_to(&path, {(float32_t)width, base - 20.0f});
    shapes::line_to(&path, {(float32_t)width, base + 14.0f});
    shapes::line_to(&path, {0.0f, base + 14.0f});
    shapes::close(&path);
    shapes::fill(&mask, path, shapes::transform_identity(), shapes::fill_rule_t::nonzero);
    shapes::composite(&surface, mask, {0.15f, 0.17f, 0.26f, 1.0f}, {0.0f, 0.0f});
    // the hole: alpha out of the picture itself, not paint over it
    shapes::path_clear(&path);
    shapes::mask_clear(&mask);
    shapes::add_rounded_rectangle(&path, {26.0f, 22.0f}, {136.0f, 92.0f}, 18.0f);
    shapes::fill(&mask, path, shapes::transform_identity(), shapes::fill_rule_t::nonzero);
    for (size_t pixel = 0; pixel < (size_t)width * height; pixel++)
    {
        uint32_t coverage = mask.coverage[pixel];
        image->pixels[pixel * 4 + 3] = (uint8_t)((image->pixels[pixel * 4 + 3] * (255u - coverage) + 127u) / 255u);
    }
    shapes::path_free(&path);
    shapes::mask_free(&mask);
    return true;
}

// A new picture: the source, a working copy the size of it, the texture, and the canvas fitted to
// it with no selection and no guides - a guide at y 120 of one picture means nothing on another.
static void _adopt(app_t *app, image_t *image, const char *name)
{
    image_free(&app->source);
    shapes::surface_free(&app->working);
    app->source = *image;
    *image = {};
    if (!shapes::surface_init(&app->working, app->allocator, app->source.width, app->source.height))
    {
        snprintf(app->message, sizeof(app->message), "%s", error());
        return;
    }
    memcpy(app->working.pixels, app->source.pixels, (size_t)app->source.width * app->source.height * 4);
#if !defined(PYCO_NO_GRAPHICS)
    if (graphics::is_valid(app->gpu))
    {
        if (handle_is_valid(app->texture.handle))
        {
            graphics::destroy(app->gpu, app->texture);
        }
        app->texture = graphics::make_texture(app->gpu, {.width = app->working.width,
                                                         .height = app->working.height,
                                                         .data = app->working.pixels,
                                                         .data_size = app->working.width * app->working.height * 4,
                                                         .label = "imaging working copy"});
    }
#endif
    app->source_serial++;
    app->canvas.has_selection = false;
    app->canvas.guides.length = 0;
    ui::canvas_fit(&app->canvas);
    snprintf(app->name, sizeof(app->name), "%s", name);
    app->dirty = true;
}

static bool _load(app_t *app, const char *path)
{
    image_t image = {};
    if (!image_load(&image, app->allocator, path))
    {
        snprintf(app->message, sizeof(app->message), "could not open %s", path);
        return false;
    }
    const char *slash = strrchr(path, '/');
    _adopt(app, &image, slash ? slash + 1 : path);
    snprintf(app->message, sizeof(app->message), "opened %u x %u", app->source.width, app->source.height);
    return true;
}

static void _opened(void *user_data, const char *const *paths, uint32_t path_count)
{
    if (path_count > 0)
    {
        _load((app_t *)user_data, paths[0]); // on the main thread, inside the loop's pump: outside every frame
    }
}

static void _open(app_t *app)
{
    static const filesystem::dialog_filter_t FILTERS[] = {{"Images", "png;bmp"}};
    if (!filesystem::show_open_file_dialog({.window = app->window, .title = "Open an image", .filters = FILTERS, .filter_count = PYCO_COUNT_OF(FILTERS)}, _opened, app))
    {
        snprintf(app->message, sizeof(app->message), "%s", error());
    }
}

// ---- the window --------------------------------------------------------------------------------

static void _titlebar(ui::builder_t frame, app_t *app)
{
    application::titlebar_metrics_t metrics = application::titlebar_metrics(app->window);
    ui::begin_titlebar(frame);
    ui::text(frame, ui::format(frame, "pyco base imaging - %s, %u x %u", app->name, app->source.width, app->source.height));
    ui::titlebar_right(frame);
    if (!metrics.system_buttons)
    {
        if (ui::icon_button(frame, ui::builtin_icons(), _builtin("minus"), "##minimise", {.kind = ui::button_kind_t::ghost, .tooltip = "Minimise"}))
        {
            application::minimize(app->window);
        }
        if (ui::icon_button(frame, ui::builtin_icons(), _builtin("square"), "##restore", {.kind = ui::button_kind_t::ghost, .tooltip = "Maximise"}))
        {
            if (application::is_maximized(app->window))
            {
                application::restore(app->window);
            }
            else
            {
                application::maximize(app->window);
            }
        }
        if (ui::icon_button(frame, ui::builtin_icons(), _builtin("x"), "##close", {.kind = ui::button_kind_t::danger, .tooltip = "Close"}))
        {
            application::request_quit();
        }
    }
    ui::end_titlebar(frame);
}

static void _toolbar(ui::builder_t frame, app_t *app)
{
    ui::begin_toolbar(frame);
    if (ui::toolbar_button(frame, {.label = "Open", .set = &ui::builtin_icons(), .icon = _builtin("folder-open")}))
    {
        _open(app);
    }
    ui::toolbar_separator(frame);
    if (ui::toolbar_button(frame, {.label = "Fit", .set = &_icons(), .icon = _icon("arrows-maximize")}))
    {
        ui::canvas_fit(&app->canvas);
    }
    if (ui::toolbar_button(frame, {.label = "Actual pixels", .set = &_icons(), .icon = _icon("zoom-reset")}))
    {
        ui::canvas_actual_pixels(&app->canvas);
    }
    if (ui::toolbar_button(frame, {.label = "Zoom out", .set = &_icons(), .icon = _icon("zoom-out")}))
    {
        ui::canvas_step_zoom(&app->canvas, -1);
    }
    ui::text(frame, ui::format(frame, "%.0f %%", (float64_t)app->canvas.zoom * 100.0), {.width = ui::fixed(56.0f), .align = pyco::text::align_t::center});
    if (ui::toolbar_button(frame, {.label = "Zoom in", .set = &_icons(), .icon = _icon("zoom-in")}))
    {
        ui::canvas_step_zoom(&app->canvas, 1);
    }
    ui::toolbar_separator(frame);
    ui::toolbar_toggle(frame, {.label = "Checkerboard", .set = &_icons(), .icon = _icon("chess")}, &app->checkerboard);
    ui::toolbar_toggle(frame, {.label = "Pixel grid", .set = &_icons(), .icon = _icon("grid-dots")}, &app->pixel_grid);
    ui::toolbar_toggle(frame, {.label = "Rulers", .set = &_icons(), .icon = _icon("ruler-2")}, &app->rulers);
    ui::toolbar_toggle(frame, {.label = "Snap to guides", .set = &_icons(), .icon = _icon("magnet")}, &app->snap);
    ui::end_toolbar(frame);
}

static void _select_all(app_t *app)
{
    app->canvas.has_selection = true;
    app->canvas.selection = {0.0f, 0.0f, (float32_t)app->source.width, (float32_t)app->source.height};
    app->dirty = true;
}

static void _deselect(app_t *app)
{
    if (app->canvas.has_selection)
    {
        app->canvas.has_selection = false;
        app->dirty = true;
    }
}

static const char *_axis_name(ui::canvas_axis_t axis) { return axis == ui::canvas_axis_t::horizontal ? "y" : "x"; }

static ui::canvas_event_t _canvas(ui::builder_t frame, app_t *app)
{
    ui::canvas_options_t options = {};
    options.width = app->working.width;
    options.height = app->working.height;
    options.surface = &app->working; // the software backend's picture, and what the probe reads: the result, which is what a person sees
#if !defined(PYCO_NO_GRAPHICS)
    options.texture = app->texture;
#endif
    options.checkerboard = app->checkerboard;
    options.pixel_grid = app->pixel_grid;
    options.rulers = app->rulers;
    options.snap_to_guides = app->snap;
    // **Not CANVAS_WHEEL_ZOOM**, though the canvas owns the window's middle. That flag would cost a
    // trackpad nothing - it lets a mouse's notch through the zoom's gate and nothing else, so two
    // fingers still pan - but a mouse's bare wheel scrolls the picture in an image editor, and the
    // modifier is what makes it a zoom. So, as in an image tool: two fingers and the wheel scroll
    // the view on both axes, a pinch zooms about the pointer and so does Control or Command with
    // the wheel, and Space-drag and the middle button pan.
    options.interactions = ui::CANVAS_INTERACTIVE;
    options.box = {.id = "canvas", .width = ui::grow(), .height = ui::grow()};
    ui::canvas_event_t event = ui::canvas_view(frame, &app->canvas, options);
    uint64_t canvas_id = ui::id(frame, "canvas");
    app->canvas_box = ui::element_result(frame, canvas_id).rectangle;
    app->canvas_offset = ui::scroll_offset(frame, canvas_id);

    // What an image tool does with the canvas's reports. A click drops the selection - the view
    // never does it, since a click is as often the start of a tool's own gesture; a double click
    // fits the picture, as double-clicking the hand does; the selection moving runs the stack.
    if (event.clicked && app->canvas.has_selection)
    {
        _deselect(app);
        snprintf(app->message, sizeof(app->message), "selection dropped");
    }
    if (event.double_clicked)
    {
        ui::canvas_fit(&app->canvas);
    }
    if (event.selection_changed)
    {
        app->dirty = true;
    }
    if (event.selection_ended)
    {
        app->dirty = true;
        snprintf(app->message, sizeof(app->message), "selected %.0f x %.0f", (float64_t)app->canvas.selection.width, (float64_t)app->canvas.selection.height);
    }
    if (event.guide_added && event.guide < app->canvas.guides.length)
    {
        const ui::canvas_guide_t &guide = app->canvas.guides.data[event.guide];
        snprintf(app->message, sizeof(app->message), "guide added at %s %.0f", _axis_name(guide.axis), (float64_t)guide.position);
    }
    else if (event.guide_moved && event.guide < app->canvas.guides.length)
    {
        const ui::canvas_guide_t &guide = app->canvas.guides.data[event.guide];
        snprintf(app->message, sizeof(app->message), "guide at %s %.0f", _axis_name(guide.axis), (float64_t)guide.position);
    }
    if (event.guide_removed)
    {
        snprintf(app->message, sizeof(app->message), "guide removed");
    }
    // The canvas's own right click - never one on a ruler - opens the menu at the pointer.
    if (event.context_menu)
    {
        ui::open_popup_at(frame, "canvas menu", ui::pointer(frame));
    }
    if (ui::begin_popup(frame, "canvas menu"))
    {
        if (ui::menu_item(frame, "Select all"))
        {
            _select_all(app);
        }
        if (ui::menu_item(frame, "Deselect"))
        {
            _deselect(app);
        }
        if (ui::menu_item(frame, "Fit"))
        {
            ui::canvas_fit(&app->canvas);
        }
        if (ui::menu_item(frame, "Actual pixels"))
        {
            ui::canvas_actual_pixels(&app->canvas);
        }
        if (ui::menu_item(frame, "Clear guides"))
        {
            app->canvas.guides.length = 0;
        }
        ui::end_popup(frame);
    }
    return event;
}

// An adjustment's heading: its name, and its opacity at the far end. True when the opacity moved -
// Escape putting it back included, which is a move too.
static bool _section(ui::builder_t frame, const char *title, const char *id, float32_t *opacity)
{
    ui::begin_box(frame, {.id = id, .width = ui::grow(), .direction = ui::direction_t::row, .gap = ui::points(8.0f), .align_y = ui::alignment_t::center});
    ui::text(frame, title);
    ui::box(frame, {.width = ui::grow()});
    ui::text_muted(frame, "Opacity");
    ui::field_event_t moved = ui::slider(frame, "##opacity", opacity, {.minimum = 0.0, .maximum = 100.0, .step = 1.0, .decimals = 0, .unit = "%", .width = 150.0f, .value_width = 64.0f, .show_value = true});
    ui::end_box(frame);
    return moved.changed || moved.cancelled;
}

static void _adjustments(ui::builder_t frame, app_t *app)
{
    const ui::theme_t &tokens = ui::theme(frame);
    if (app->pane_scroll > 0.0f)
    {
        // a headless run has no wheel: the offset a person would scroll to, asked for once
        ui::set_scroll_offset(frame, ui::id(frame, "adjustments"), {0.0, (float64_t)app->pane_scroll});
        app->pane_scroll = 0.0f;
    }
    ui::begin_box(frame, {.id = "adjustments", .width = ui::grow(), .height = ui::grow(), .padding = ui::edges(14.0f), .gap = ui::points(10.0f), .overflow = ui::overflow_t::scroll_y});

    // the result, where the stack applied: the histogram a person reads the stack against
    ui::text(frame, app->canvas.has_selection ? "Result - the selection" : "Result");
    ui::histogram_view(frame, &app->result_histogram, {.height = 96.0f, .channels = ui::HISTOGRAM_RGB, .clipping = true, .readout = true, .key = 1});
    ui::separator(frame);

    // Levels, over the source's histogram. Escape's `cancelled` puts a drag's values back, and the
    // picture has to follow them back.
    adjustments_t &stack = app->stack;
    if (_section(frame, "Levels", "levels heading", &stack.levels_opacity))
    {
        app->dirty = true;
    }
    ui::levels_event_t levels = ui::levels(frame, "##levels", &stack.levels, {.histogram = &app->source_histogram});
    if (levels.changed || levels.cancelled)
    {
        app->dirty = true;
    }
    if (levels.auto_pressed)
    {
        snprintf(app->message, sizeof(app->message), "levels set from the histogram");
    }
    ui::separator(frame);

    // Curves: the composite and the three channels, the others faded behind the one shown
    if (_section(frame, "Curves", "curves heading", &stack.curves_opacity))
    {
        app->dirty = true;
    }
    ui::begin_box(frame, {.id = "curves channel", .width = ui::grow(), .direction = ui::direction_t::row, .gap = ui::points(8.0f), .align_y = ui::alignment_t::center});
    ui::text_muted(frame, "Channel");
    ui::dropdown(frame, "##channel", CURVE_CHANNEL_NAMES, PYCO_COUNT_OF(CURVE_CHANNEL_NAMES), &stack.curve_channel, 110.0f);
    ui::end_box(frame);
    const color_t channel_colors[4] = {tokens.text_muted, tokens.error, tokens.success, tokens.link};
    const uint32_t backdrops[4] = {ui::HISTOGRAM_LUMINANCE, ui::HISTOGRAM_RED, ui::HISTOGRAM_GREEN, ui::HISTOGRAM_BLUE};
    uint32_t shown = minimum(stack.curve_channel, 3u);
    const ui::curve_t *others[3] = {};
    color_t other_colors[3] = {};
    uint32_t other_count = 0;
    for (uint32_t channel = 0; channel < 4; channel++)
    {
        if (channel != shown)
        {
            others[other_count] = &stack.curves[channel];
            other_colors[other_count] = channel_colors[channel];
            other_count++;
        }
    }
    ui::curve_editor_options_t curve_options = {};
    curve_options.height = CURVES_HEIGHT;
    curve_options.square = true;
    curve_options.lock_ends = true;
    curve_options.readout = true;
    curve_options.others = others;
    curve_options.other_colors = other_colors;
    curve_options.other_count = other_count;
    curve_options.color = shown == 0 ? color_t{} : channel_colors[shown];
    curve_options.backdrop = &app->source_histogram;
    curve_options.backdrop_channel = backdrops[shown];
    ui::curve_event_t curve = ui::curve_editor(frame, "##curves", &stack.curves[shown], curve_options);
    if (curve.changed || curve.cancelled)
    {
        app->dirty = true;
    }
    ui::separator(frame);

    // the gradient map, over the luminance of what levels and curves made
    if (_section(frame, "Gradient map", "gradient heading", &stack.gradient_opacity))
    {
        app->dirty = true;
    }
    ui::gradient_event_t gradient = ui::gradient_editor(frame, "##gradient", &stack.gradient_map, {.no_settings = false});
    if (gradient.changed || gradient.cancelled)
    {
        app->dirty = true;
    }
    // A right click on a stop, which the editor has selected: the run's own two edits.
    if (gradient.context_menu)
    {
        ui::open_popup_at(frame, "gradient menu", ui::pointer(frame));
    }
    if (ui::begin_popup(frame, "gradient menu"))
    {
        if (ui::menu_item(frame, "Reverse"))
        {
            gradient_reverse(&stack.gradient_map);
            app->dirty = true;
        }
        if (ui::menu_item(frame, "Distribute"))
        {
            gradient_distribute(&stack.gradient_map);
            app->dirty = true;
        }
        ui::end_popup(frame);
    }
    ui::end_box(frame);
}

static void _statusbar(ui::builder_t frame, app_t *app, const ui::canvas_event_t &event)
{
    ui::begin_statusbar(frame);
    ui::statusbar_item(frame, _icons(), _icon("photo"), app->name, ui::statusbar_item_kind_t::accent);
    ui::statusbar_item(frame, ui::format(frame, "%.0f %%", (float64_t)app->canvas.zoom * 100.0), ui::statusbar_item_kind_t::normal, 52.0f);
    // the pointer in image pixels - the pixel it is over, so the floor
    const char *where = event.pointer_valid ? ui::format(frame, "%.0f, %.0f", (float64_t)floorf(event.pointer.x), (float64_t)floorf(event.pointer.y)) : "-";
    ui::statusbar_item(frame, where, ui::statusbar_item_kind_t::normal, 88.0f, 1); // keyed: it and the hex both read "-" off the picture
    // the probe: a swatch over the checkerboard, so its alpha shows, and the hex
    ui::begin_box(frame, {.id = "probe", .width = ui::fixed(14.0f), .height = ui::fixed(14.0f), .style = {.fill = ui::checkerboard_paint(ui::context(frame), 3.5f), .corner_radius = ui::corners(3.0f)}});
    ui::box(frame, {.id = "probe color", .width = ui::grow(), .height = ui::grow(), .style = {.fill = event.pixel_valid ? ui::solid(event.pixel) : ui::none(), .corner_radius = ui::corners(3.0f)}});
    ui::end_box(frame);
    const char *hex = "-";
    if (event.pixel_valid)
    {
        hex = ui::format(frame, "#%02x%02x%02x%02x", (uint32_t)(event.pixel.r * 255.0f + 0.5f), (uint32_t)(event.pixel.g * 255.0f + 0.5f), (uint32_t)(event.pixel.b * 255.0f + 0.5f),
                         (uint32_t)(event.pixel.a * 255.0f + 0.5f));
    }
    ui::statusbar_item(frame, hex, ui::statusbar_item_kind_t::normal, 92.0f, 2);
    // What is only sometimes there takes room only then: a narrow window has none to spare, and the
    // guides are on the canvas with their events in the message.
    if (app->canvas.has_selection)
    {
        ui::statusbar_separator(frame);
        ui::statusbar_item(frame, ui::format(frame, "selection %.0f x %.0f", (float64_t)app->canvas.selection.width, (float64_t)app->canvas.selection.height));
    }
    if (app->message[0])
    {
        ui::statusbar_separator(frame);
        ui::statusbar_item(frame, app->message);
    }

    ui::statusbar_right(frame);
    // the theme: its name opens the list, flipped above the bar by the ordinary placement rule
    if (ui::statusbar_item(frame, PRESET_LABELS[(uint32_t)app->preset]))
    {
        ui::open_popup(frame, "theme");
    }
    ui::tooltip(frame, "The theme preset");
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

static void _declare(ui::builder_t frame, app_t *app)
{
    app->points_scale = ui::scale(frame);
    const ui::theme_t &tokens = ui::theme(frame);
    ui::begin_box(frame, {.id = "window", .width = ui::grow(), .height = ui::grow(), .style = {.fill = ui::solid(tokens.background)}});
    _titlebar(frame, app);
    _toolbar(frame, app);
    ui::begin_box(frame, {.id = "body", .width = ui::grow(), .height = ui::grow(), .direction = ui::direction_t::row});
    // The adjustments are the second pane and keep their width when the window resizes: the canvas
    // is what flexes.
    const ui::pane_options_t workspace = {.split = ui::split_axis_t::columns, .size = &app->pane, .minimum_first = 320.0f, .minimum_second = 300.0f, .track_second = true};
    ui::begin_pane(frame, "workspace", workspace);
    ui::canvas_event_t event = _canvas(frame, app);
    ui::split_next(frame, workspace);
    _adjustments(frame, app);
    ui::end_pane(frame);
    ui::end_box(frame); // the body
    _statusbar(frame, app, event);
    ui::end_box(frame); // the window
}

// The hit test the custom titlebar needs: the window's edges resize it and the bar drags it, from
// geometry the last solve recorded (titlebar_drag_at) - never from a hover state.
static application::hit_test_t _hit_test(application::window_t window, vector2_t point, void *user_data)
{
    using application::hit_test_t;
    app_t *app = (app_t *)user_data;
    int32_t width = 0;
    int32_t height = 0;
    application::window_size(window, &width, &height);
    const float32_t edge = 6.0f;
    if (!application::is_fullscreen(window) && !application::is_maximized(window))
    {
        bool left = point.x < edge;
        bool right = point.x > (float32_t)width - edge;
        bool top = point.y < edge;
        bool bottom = point.y > (float32_t)height - edge;
        if (top && left)
        {
            return hit_test_t::resize_top_left;
        }
        if (top && right)
        {
            return hit_test_t::resize_top_right;
        }
        if (bottom && left)
        {
            return hit_test_t::resize_bottom_left;
        }
        if (bottom && right)
        {
            return hit_test_t::resize_bottom_right;
        }
        if (top)
        {
            return hit_test_t::resize_top;
        }
        if (bottom)
        {
            return hit_test_t::resize_bottom;
        }
        if (left)
        {
            return hit_test_t::resize_left;
        }
        if (right)
        {
            return hit_test_t::resize_right;
        }
    }
    if (ui::titlebar_drag_at(app->panel, point.x, point.y) && !application::is_fullscreen(window))
    {
        return hit_test_t::draggable;
    }
    return hit_test_t::normal;
}

// ---- the selftest --------------------------------------------------------------------------------
// The gestures through the whole real chain: a pushed SDL event, application's translation, the
// ui's poll hook, the resolve. A press, each motion and the release go on frames of their own, and
// every motion carries its deltas, since the core's drag threshold is a sum of them rather than a
// difference of positions. The zooms are the two the canvas answers without CANVAS_WHEEL_ZOOM - a
// wheel notch with the modifier held, and a pinch - and the pan is two fingers on a trackpad,
// which is the wheel with nothing held: fractional deltas, which the core reads as travel and
// never as a notch.

struct selftest_t
{
    uint32_t checks;
    uint32_t failures;
    uint32_t step;
    bool finished;          // the last step ran: a run that stopped short did not pass
    vector2_t pointer;      // where the pushed pointer is, window points: a motion's deltas are from here
    vector2_t at;           // the zooms' point and the pan's fixed one, window points
    vector2_t image_before; // the picture's point under it before a gesture
    float32_t zoom_before;
    ui::scroll_offset_t offset_before; // the canvas's scroll offset before the pan
    uint32_t runs_before;              // the pipeline's count when the gestures that must not run it began
    ui::canvas_guide_t guide;          // the guide as it was added
};

// Two fingers on a trackpad, as SDL reports the swipe: the wheel in fractions of a notch on both
// axes at once, with nothing held - and not a whole notch between them, which is what the core
// takes for a mouse's. Binary fractions, so the travel the core makes of them is whole points and
// the check on it exact.
constexpr vector2_t TRACKPAD_SWIPE = {0.375f, -0.5625f};
constexpr float32_t PINCH_FACTOR = 1.5f;

static void _check(selftest_t *test, bool ok, const char *what)
{
    test->checks++;
    if (!ok)
    {
        test->failures++;
        log_error("imaging selftest: %s", what);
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

// The wheel, in notches: whole ones from a mouse, fractions of one from a trackpad.
static void _push_wheel(application::window_t window, const selftest_t &test, vector2_t notches)
{
    SDL_Event event = {};
    event.type = SDL_EVENT_MOUSE_WHEEL;
    event.wheel.windowID = _window_id(window);
    event.wheel.direction = SDL_MOUSEWHEEL_NORMAL;
    event.wheel.x = notches.x;
    event.wheel.y = notches.y;
    event.wheel.integer_x = (Sint32)notches.x;
    event.wheel.integer_y = (Sint32)notches.y;
    event.wheel.mouse_x = test.pointer.x;
    event.wheel.mouse_y = test.pointer.y;
    SDL_PushEvent(&event);
}

// The zoom's modifier going down or coming up, as the platform delivers it: Command on Apple,
// Control elsewhere - the canvas takes either. SDL_PushEvent queues the key event and does nothing
// else, where SDL's keyboard layer, sending a modifier key from the platform, also sets the
// modifier flags it stamps on every later event - and a wheel event carries none of its own, so
// application's translation asks SDL_GetModState for them. So both halves: the key event, and
// SDL_SetModState, that layer's public door.
static void _push_zoom_modifier(application::window_t window, bool down)
{
#if defined(__APPLE__)
    const SDL_Scancode scancode = SDL_SCANCODE_LGUI;
    const SDL_Keycode key = SDLK_LGUI;
    const SDL_Keymod modifier = SDL_KMOD_LGUI;
#else
    const SDL_Scancode scancode = SDL_SCANCODE_LCTRL;
    const SDL_Keycode key = SDLK_LCTRL;
    const SDL_Keymod modifier = SDL_KMOD_LCTRL;
#endif
    SDL_SetModState(down ? modifier : SDL_KMOD_NONE);
    SDL_Event event = {};
    event.type = down ? SDL_EVENT_KEY_DOWN : SDL_EVENT_KEY_UP;
    event.key.windowID = _window_id(window);
    event.key.scancode = scancode;
    event.key.key = key;
    event.key.mod = down ? modifier : SDL_KMOD_NONE;
    event.key.down = down;
    SDL_PushEvent(&event);
}

// A pinch as SDL reports one, except that it names the window. The OS names none - macOS passes
// null for a magnify - and application then stamps the begin with the window the mouse or the
// keyboard is in, which a hidden window never is; named, the begin is stamped with this one and
// the whole gesture is its. The begin and the end carry no scale.
static void _push_pinch(application::window_t window, SDL_EventType type, float32_t scale)
{
    SDL_Event event = {};
    event.type = type;
    event.pinch.windowID = _window_id(window);
    event.pinch.scale = scale;
    SDL_PushEvent(&event);
}

// The canvas's element, in window points.
static vector2_t _canvas_origin(const app_t &app) { return {app.canvas_box.x / app.points_scale, app.canvas_box.y / app.points_scale}; }

// A point of the picture, in window points, through the canvas's own mapping.
static vector2_t _window_point(const app_t &app, vector2_t image_point)
{
    vector2_t origin = _canvas_origin(app);
    vector2_t local = ui::canvas_to_screen(app.canvas, image_point);
    return {origin.x + local.x, origin.y + local.y};
}

// ...and back: the picture's point under a window point.
static vector2_t _image_under(const app_t &app, vector2_t window_point)
{
    vector2_t origin = _canvas_origin(app);
    return ui::canvas_from_screen(app.canvas, {window_point.x - origin.x, window_point.y - origin.y});
}

// How far the public mapping may put a point from where the view has it, over the two frames
// compared. It is the drawing: each frame is the exact view snapped onto whole device pixels, so
// each can be off by half a device pixel - 0.5 / zoom image pixels - and no more (the exact view's
// 1e-3 is the core case's).
static float32_t _drawn_bound(float32_t zoom_before, float32_t zoom_after) { return 0.5f / zoom_before + 0.5f / zoom_after + 1.0e-4f; }

// A zoom by `factor` about the zooms' point: the zoom is the one asked for, and the picture's point
// under the pointer is where it was.
static void _check_zoom(selftest_t *test, const app_t &app, float32_t factor, const char *failed, const char *moved)
{
    float32_t expected = test->zoom_before * factor;
    _check(test, fabsf(app.canvas.zoom - expected) <= expected * 1.0e-5f, failed);
    vector2_t after = _image_under(app, test->at);
    float32_t bound = _drawn_bound(test->zoom_before, app.canvas.zoom);
    _check(test, fabsf(after.x - test->image_before.x) <= bound && fabsf(after.y - test->image_before.y) <= bound, moved);
}

// The known stack the pixels are checked under, with its closed form: levels opening the input to
// [0, 0.5], so a channel doubles and clips at 255; a curve inverting the composite; the gradient map
// off; both at 100 %. Every value is a whole number, so the check is exact.
static void _stack_known(adjustments_t *stack, allocator_t *allocator)
{
    _stack_identity(stack, allocator);
    stack->levels.master.input_white = 0.5f;
    ui::curve_t *rgb = &stack->curves[(uint32_t)curve_channel_t::rgb];
    ui::curve_clear(rgb);
    ui::curve_add(rgb, {.position = {0.0f, 1.0f}});
    ui::curve_add(rgb, {.position = {1.0f, 0.0f}});
}

static uint32_t _known(uint32_t value) { return 255u - minimum(2u * value, 255u); }

// Pixels on a lattice over the picture that are not what they should be: the known stack inside
// [left, right) x [top, bottom), the source outside - and the alpha untouched everywhere.
static uint32_t _wrong_pixels(const app_t &app, uint32_t left, uint32_t top, uint32_t right, uint32_t bottom, uint32_t *inside, uint32_t *outside)
{
    uint32_t wrong = 0;
    *inside = 0;
    *outside = 0;
    for (uint32_t row = 1; row < app.source.height; row += 13)
    {
        for (uint32_t column = 2; column < app.source.width; column += 17)
        {
            const uint8_t *from = app.source.pixels + ((size_t)row * app.source.width + column) * 4;
            const uint8_t *to = app.working.pixels + ((size_t)row * app.source.width + column) * 4;
            bool adjusted = column >= left && column < right && row >= top && row < bottom;
            *(adjusted ? inside : outside) += 1;
            for (uint32_t channel = 0; channel < 3; channel++)
            {
                uint32_t expected = adjusted ? _known(from[channel]) : from[channel];
                wrong += to[channel] == expected ? 0u : 1u;
            }
            wrong += to[3] == from[3] ? 0u : 1u;
        }
    }
    return wrong;
}

static void _selftest_step(app_t *app, selftest_t *test)
{
    vector2_t origin = _canvas_origin(*app);
    const float32_t ruler = ui::CANVAS_RULER_THICKNESS;
    application::window_t window = app->window;
    switch (test->step)
    {
    case 0:
        // the picture as it is, so the gestures below run nothing a pixel check could confuse
        _stack_identity(&app->stack, app->allocator);
        app->dirty = true;
        break;
    case 4:
    {
        _check(test, app->canvas.zoom > 0.0f && app->canvas_box.width > 0.0f, "the canvas was never laid out");
        test->runs_before = app->runs;
        // 1. the zooms, about a point that is on no grid of any kind: a mouse's first, a wheel notch
        //    with the modifier held down across it...
        test->at = _window_point(*app, {200.37f, 130.61f});
        _push_motion(window, test, test->at, false);
        break;
    }
    case 5:
        _push_zoom_modifier(window, true);
        break;
    case 6:
        test->image_before = _image_under(*app, test->at);
        test->zoom_before = app->canvas.zoom;
        _push_wheel(window, *test, {0.0f, 1.0f});
        break;
    case 7:
        _check_zoom(test, *app, powf(2.0f, 1.0f / ui::CANVAS_ZOOM_NOTCHES), "a wheel notch with the modifier did not zoom by a third of a doubling",
                    "the point under the pointer moved through the wheel's zoom");
        _push_zoom_modifier(window, false);
        break;
    case 8:
        // ...then a trackpad's: a pinch, its begin, an update and its end on frames of their own
        test->image_before = _image_under(*app, test->at);
        test->zoom_before = app->canvas.zoom;
        _push_pinch(window, SDL_EVENT_PINCH_BEGIN, 0.0f);
        break;
    case 9:
        _push_pinch(window, SDL_EVENT_PINCH_UPDATE, PINCH_FACTOR);
        break;
    case 10:
        _check_zoom(test, *app, PINCH_FACTOR, "a pinch did not zoom by the factor it reported", "the point under the pointer moved through the pinch");
        _push_pinch(window, SDL_EVENT_PINCH_END, 0.0f);
        break;
    case 11:
    {
        // 2. two fingers on the trackpad, zoomed in far enough that both axes have a range to scroll
        float32_t unit = app->canvas.zoom / app->points_scale; // points per image pixel
        float32_t inside_width = app->canvas_box.width / app->points_scale - ruler;
        float32_t inside_height = app->canvas_box.height / app->points_scale - ruler;
        _check(test, (float32_t)app->source.width * unit > inside_width && (float32_t)app->source.height * unit > inside_height,
               "zoomed in, the picture does not overflow the view on both axes");
        test->zoom_before = app->canvas.zoom;
        test->offset_before = app->canvas_offset;
        test->image_before = _image_under(*app, test->at);
        _push_wheel(window, *test, TRACKPAD_SWIPE);
        break;
    }
    case 12:
    {
        // The zoom untouched, and the view scrolled by the core's travel on both axes: (x, -y)
        // notches of WHEEL_SCROLL_POINTS, positive moving the view forward, down and right - the
        // offset by exactly that, and the picture under a fixed point by that in image pixels.
        // Notches, because a pushed event has no AppKit scroll behind it and so carries no
        // points: a swipe without them, fractions of a notch as on a platform that says none. A
        // hand's swipe on macOS scrolls by the points the OS said, which no headless run makes.
        vector2_t travel = {TRACKPAD_SWIPE.x * ui::WHEEL_SCROLL_POINTS, -TRACKPAD_SWIPE.y * ui::WHEEL_SCROLL_POINTS};
        _check(test, app->canvas.zoom == test->zoom_before, "two fingers on the trackpad zoomed the picture");
        float64_t scrolled_x = app->canvas_offset.x - test->offset_before.x;
        float64_t scrolled_y = app->canvas_offset.y - test->offset_before.y;
        _check(test, fabs(scrolled_x - (float64_t)travel.x) <= 1.0e-3 && fabs(scrolled_y - (float64_t)travel.y) <= 1.0e-3,
               "two fingers did not scroll the view by the wheel's travel on both axes");
        float32_t unit = app->canvas.zoom / app->points_scale;
        vector2_t after = _image_under(*app, test->at);
        float32_t bound = _drawn_bound(test->zoom_before, app->canvas.zoom);
        _check(test, fabsf(after.x - test->image_before.x - travel.x / unit) <= bound && fabsf(after.y - test->image_before.y - travel.y / unit) <= bound,
               "the picture did not move under a fixed point with the view");
        break;
    }
    case 15:
    {
        // 3. a guide out of the top ruler into the picture, and back onto the ruler
        _check(test, app->canvas.guides.length == 0, "a guide before any was dragged out");
        _push_motion(window, test, {origin.x + ruler + 150.0f, origin.y + ruler * 0.5f}, false);
        break;
    }
    case 16:
        _push_button(window, *test, true);
        break;
    case 17:
        _push_motion(window, test, {test->pointer.x, origin.y + ruler - 1.0f}, true); // past the drag threshold, still on the ruler
        break;
    case 18:
        _check(test, app->canvas.guides.length == 0, "a guide was added while the pointer was still on its ruler");
        _push_motion(window, test, {test->pointer.x, origin.y + ruler + 60.3f}, true);
        break;
    case 19:
        _check(test, app->canvas.guides.length == 1, "dragged into the picture, the guide was not added");
        if (app->canvas.guides.length == 1)
        {
            test->guide = app->canvas.guides.data[0];
            _check(test, test->guide.axis == ui::canvas_axis_t::horizontal && test->guide.position == floorf(test->guide.position), "the guide is not horizontal and whole");
        }
        _push_motion(window, test, {test->pointer.x, origin.y + ruler * 0.5f}, true);
        break;
    case 20:
        _check(test, app->canvas.guides.length == 1, "the guide went before its release");
        _push_button(window, *test, false);
        break;
    case 21:
        _check(test, app->canvas.guides.length == 0, "the guide dropped back on its ruler was kept");
        // nothing above changed the picture, so nothing above ran the stack
        _check(test, app->runs == test->runs_before, "the stack ran for a zoom, a pan or a guide");
        ui::canvas_fit(&app->canvas); // the whole picture in view for the selection below
        break;
    case 24:
        // 4. the pixels: the known stack over the whole picture...
        _stack_known(&app->stack, app->allocator);
        app->canvas.has_selection = false;
        app->dirty = true;
        break;
    case 25:
    {
        uint32_t inside = 0;
        uint32_t outside = 0;
        uint32_t wrong = _wrong_pixels(*app, 0, 0, app->source.width, app->source.height, &inside, &outside);
        _check(test, inside > 100 && wrong == 0, "the known stack's pixels are not its closed form");
        _check(test, app->result_histogram.total && app->result_histogram.total[0] == (uint64_t)app->source.width * app->source.height, "the result's histogram is not the whole picture's");
        test->runs_before = app->runs;
        _push_motion(window, test, _window_point(*app, {100.3f, 60.6f}), false);
        break;
    }
    case 26:
        // ...and inside a selection drawn with a real drag
        _push_button(window, *test, true);
        break;
    case 27:
        _push_motion(window, test, _window_point(*app, {180.0f, 120.0f}), true);
        break;
    case 28:
        _push_motion(window, test, _window_point(*app, {300.2f, 200.4f}), true);
        break;
    case 29:
        _push_button(window, *test, false);
        break;
    case 31:
    {
        const rectangle_t &selection = app->canvas.selection;
        _check(test, app->canvas.has_selection && selection.x == 100.0f && selection.y == 61.0f && selection.width == 200.0f && selection.height == 139.0f,
               "the drag did not select the whole pixels (100, 61) to (300, 200)");
        _check(test, app->runs > test->runs_before, "the selection did not run the stack");
        uint32_t inside = 0;
        uint32_t outside = 0;
        uint32_t wrong = _wrong_pixels(*app, 100, 61, 300, 200, &inside, &outside);
        _check(test, inside > 50 && outside > 50 && wrong == 0, "inside the selection the stack, outside it the source: not so");
        _check(test, app->result_histogram.total && app->result_histogram.total[0] == 200u * 139u, "the result's histogram is not the selection's");
        break;
    }
    case 32:
    {
        uint32_t diagnostics = 0;
        ui::diagnostics(app->panel, &diagnostics);
        _check(test, diagnostics == 0, "the frame has diagnostics");
        test->finished = true;
        application::request_quit();
        break;
    }
    default:
        break;
    }
    test->step++;
}

// ---- main --------------------------------------------------------------------------------------

// --rest: the program left alone, which is the check that a tool at rest asks for nothing.
// Its window is hidden and every level held to sixty a second, so its frames come whatever
// it asks; `application::rest_judge` says when it is at rest - a frame with nothing for the
// app, and nothing asked within REST_WINDOW by its context or by the loop, a time further off a
// deadline - and still asking after REST_WINDOW it says what asked and what it was showing, and
// exits 1. Which ui asker asked is the inspector's Timing pane's to say (--inspect, on a shown window).

struct rest_walk_t
{
    bool active;
    bool failed;
    application::rest_t state; // the state judged: one, the program left alone
};

// One frame of the walk, after the frame was drawn: at rest, still asking past the window, or
// neither yet. `showing` is the tool's own word for what it has on screen.
static void _rest_step(rest_walk_t *rest, ui::context_t panel, const char *showing)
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
        printf("imaging --rest: at rest, %.3f s - %s\n", rest->state.held, said);
    }
    else
    {
        printf("imaging --rest: NOT AT REST - still asking after %.1f s: %s, showing %s; --inspect says who asks\n", rest->state.held, said, showing);
        rest->failed = true;
    }
    rest->active = false;
    application::request_quit();
}

// What the frame reads besides the app's own state: the frame is a function `run` calls, so what
// was `main`'s is a struct's.
struct loop_t
{
    app_t *app;
    bool software;
    bool selftest;
    selftest_t test;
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
    ui::builder_t frame = ui::begin(panel);
    _declare(frame, &app);
    ui::end(frame);
    // After the frame that reported the change and before it is drawn: the software present and
    // the gpu pass both read the result, so the frame that moved a handle shows what it did.
    if (app.dirty)
    {
        _run_stack(&app);
    }

    uint32_t diagnostic_count = 0;
    const ui::diagnostic_t *diagnostics = ui::diagnostics(panel, &diagnostic_count);
    for (uint32_t index = 0; index < diagnostic_count; index++)
    {
        log_warn("imaging: %s", diagnostics[index].message);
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
            ui::render(panel, commands);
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
        ui::present(panel, ui::theme(panel).background);
    }
    if (loop->screenshot_path && application::frame_index() > loop->screenshot_frame)
    {
        application::request_quit();
    }
    if (loop->close_after && application::frame_index() >= loop->close_after)
    {
        application::request_quit();
    }
    _rest_step(&loop->rest, panel, loop->rest.active ? string_format(allocator_temporary(), "the picture %s at %.0f %%", app.name, (float64_t)app.canvas.zoom * 100.0) : "");
}

int main(int argument_count, char **arguments)
{
    bool software = false;
    bool inspect = false;
    bool selftest = false;
    bool rest = false;
    bool track_memory = false;
    bool plain = false;
    const char *screenshot_path = nullptr;
    const char *file_path = nullptr;
    uint64_t screenshot_frame = 8;
    uint32_t close_after = 0;
    uint32_t seed = DEFAULT_SEED;
    float32_t zoom_percent = 0.0f;
    float32_t pane_scroll = 0.0f;
    bool staged_selection = false;
    uint32_t selection[4] = {};
    int32_t window_width = 1280;
    int32_t window_height = 820;
    ui::theme_preset_t preset = ui::theme_preset_t::default_theme;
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
        else if (strcmp(argument, "--plain") == 0)
        {
            plain = true;
        }
        else if (strcmp(argument, "--screenshot") == 0 && has_value)
        {
            screenshot_path = arguments[++index];
        }
        else if (strcmp(argument, "--frames") == 0 && has_value)
        {
            screenshot_frame = (uint64_t)strtoul(arguments[++index], nullptr, 10);
        }
        else if (strcmp(argument, "--close-after") == 0 && has_value)
        {
            close_after = (uint32_t)strtoul(arguments[++index], nullptr, 10);
        }
        else if (strcmp(argument, "--file") == 0 && has_value)
        {
            file_path = arguments[++index];
        }
        else if (strcmp(argument, "--seed") == 0 && has_value)
        {
            seed = (uint32_t)strtoul(arguments[++index], nullptr, 10);
        }
        else if (strcmp(argument, "--zoom") == 0 && has_value)
        {
            zoom_percent = (float32_t)strtod(arguments[++index], nullptr);
        }
        else if (strcmp(argument, "--scroll") == 0 && has_value)
        {
            pane_scroll = (float32_t)strtod(arguments[++index], nullptr);
        }
        else if (strcmp(argument, "--select") == 0 && has_value)
        {
            // x,y,w,h in whole image pixels
            char *cursor = arguments[++index];
            uint32_t parts = 0;
            while (parts < 4 && cursor && *cursor)
            {
                selection[parts++] = (uint32_t)strtoul(cursor, &cursor, 10);
                cursor = cursor && *cursor == ',' ? cursor + 1 : cursor;
            }
            staged_selection = parts == 4 && selection[2] > 0 && selection[3] > 0;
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
        tracking_set_scope(&tracking, "imaging");
        tracked = tracking_allocator(&tracking);
        allocator = &tracked;
    }
    allocator_t *owner = allocator ? allocator : allocator_default();

    if (!application::init({.allocator = allocator, .no_gamepads = true})) // a tool takes no gamepad (decision 8)
    {
        log_error("%s", error());
        return 1;
    }
    application::window_t window = application::make_window({.title = "pyco base - imaging",
                                                             .width = window_width,
                                                             .height = window_height,
                                                             .custom_titlebar = true,
                                                             .hidden = selftest || rest,
                                                             .minimum_width = 720,
                                                             .minimum_height = 480});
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
    ui::context_t panel = ui::create({.allocator = allocator, .window = window, .theme = preset});
#else
    if (!software && !selftest)
    {
        app.gpu = graphics::create({.debug = true, .allocator = allocator});
        if (!graphics::is_valid(app.gpu) || !graphics::claim(app.gpu, window, {}))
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
    app.jobs = jobs::create({.name = "imaging", .allocator = allocator});
    if (!jobs::is_valid(app.jobs))
    {
        log_error("%s", error());
        return 1;
    }
    ui::show_inspector(panel, inspect);
    if (screenshot_path)
    {
        ui::set_motion_scale(panel, 0.0f); // a picture must not read the clock: whatever the desk's pointer rests on is drawn settled
    }
    application::set_titlebar_height(window, 38.0f);
    application::set_hit_test(window, _hit_test, &app);

    app.preset = preset;
    app.pane = PANE_WIDTH;
    app.pane_scroll = pane_scroll;
    app.checkerboard = true;
    app.pixel_grid = true;
    app.rulers = true;
    app.snap = true;
    app.canvas.guides.allocator = owner;
    if (plain)
    {
        _stack_identity(&app.stack, owner);
    }
    else
    {
        _stack_warm(&app.stack, owner);
    }
    if (!ui::histogram_init(&app.source_histogram, owner, 256, ui::HISTOGRAM_IMAGE_CHANNELS) || !ui::histogram_init(&app.result_histogram, owner, 256, ui::HISTOGRAM_IMAGE_CHANNELS))
    {
        log_error("%s", error());
        return 1;
    }
    app.histogram_serial = UINT32_MAX; // no source is binned yet
    if (!file_path || !_load(&app, file_path))
    {
        image_t generated = {};
        if (!_generate(&generated, owner, seed))
        {
            log_error("%s", error());
            return 1;
        }
        char name[64];
        snprintf(name, sizeof(name), "generated %u", seed);
        _adopt(&app, &generated, name);
    }
    if (staged_selection)
    {
        app.canvas.has_selection = true;
        app.canvas.selection = {(float32_t)selection[0], (float32_t)selection[1], (float32_t)selection[2], (float32_t)selection[3]};
    }
    if (zoom_percent > 0.0f)
    {
        // after the fit a new picture asks for: the later request wins, about the picture's middle
        ui::canvas_zoom_to(&app.canvas, zoom_percent / 100.0f, {(float32_t)app.source.width * 0.5f, (float32_t)app.source.height * 0.5f});
    }
    _run_stack(&app);

    static loop_t loop = {};
    loop.app = &app;
    loop.software = software;
    loop.selftest = selftest;
    loop.screenshot_path = screenshot_path;
    loop.screenshot_frame = screenshot_frame;
    loop.close_after = close_after;
    loop.rest.active = rest;
    // At rest until there is a reason to draw, at every level. A run that counts
    // frames or drives a hidden window states none of its own and runs continuously (decision 9);
    // --rest holds every level to sixty a second, so its frames come whatever the program asks.
    if (rest)
    {
        application::set_pacing({.foreground = application::pacing_capped(60.0f), .background = application::pacing_capped(60.0f), .unseen = application::pacing_capped(60.0f)});
        application::rest_begin(&loop.rest.state);
    }
    else if (!screenshot_path && !close_after && !selftest)
    {
        application::set_pacing({.foreground = application::pacing_on_demand(), .background = application::pacing_on_demand(), .unseen = application::pacing_on_demand()});
    }
    application::run(_frame, &loop);

    selftest_t &test = loop.test;
    int32_t result = loop.rest.failed ? 1 : 0;
    if (selftest)
    {
        printf("imaging selftest: %u check(s), %u failure(s)\n", test.checks, test.failures);
        result = test.failures || !test.finished ? 1 : 0;
    }

    ui::destroy(panel);
    jobs::destroy(app.jobs);
    ui::canvas_free(&app.canvas);
    for (uint32_t channel = 0; channel < 4; channel++)
    {
        ui::curve_free(&app.stack.curves[channel]);
    }
    ui::histogram_free(&app.source_histogram);
    ui::histogram_free(&app.result_histogram);
    shapes::surface_free(&app.working);
    image_free(&app.source);
#if !defined(PYCO_NO_GRAPHICS)
    if (graphics::is_valid(app.gpu))
    {
        if (handle_is_valid(app.texture.handle))
        {
            graphics::destroy(app.gpu, app.texture);
        }
        graphics::destroy(app.gpu);
    }
#endif
    application::destroy(window);
    application::shutdown();
    if (track_memory)
    {
        tracking_stats_t stats = tracking_stats(&tracking);
        log_info("imaging: %llu live block(s), %llu byte(s); peak %llu", (unsigned long long)stats.live_count, (unsigned long long)stats.live_bytes, (unsigned long long)stats.peak_bytes);
        result = (!tracking_check(&tracking) || stats.live_count != 0) ? 1 : result;
        tracking_free(&tracking);
    }
    return result;
}
