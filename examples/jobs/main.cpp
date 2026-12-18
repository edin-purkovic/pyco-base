// jobs - worker threads. Left: a 1024x1024 box blur run serially and with
// jobs::parallel_for, timed. Right: 32 "asset loads" (procedural tiles rendered at 4x and
// downsampled on the io workers) streaming into an atlas while the frame keeps going: each
// worker creates the tile texture, uploads it and composites it into the atlas through its
// own graphics::commands_t, and only the bookkeeping goes through jobs::run_on_main. A panel
// shows the timings and how many jobs each worker ran.
// Keys: B re-runs the blur, L reloads the atlas, Escape quits.
//   jobs --selftest                  runs the blur and the loads headlessly (a device without a window), exit 0 on pass
//   jobs --screenshot out.png        saves frame 30 and quits
//   jobs --close-after N             pushes the window's close event after N frames
//   jobs --track-memory              every context on a tracking allocator; exit 1 on leaks
//
// On `application::poll()` on purpose: what it shows is work landing while the frame keeps going - the atlas
// filling a tile at a time, the counts climbing - so a loop that turns every iteration is the point; and it is
// an example of one feature, which nobody resizes to look at.

#include "pyco_base.h"
#include "pyco_sdl.h" // --close-after pushes a real window-close event
#include "jobs_shader.h"
#include <stdio.h>
#include <stdlib.h>
#include <float.h>

using namespace pyco;

constexpr uint32_t IMAGE_SIZE = 1024;
constexpr uint32_t BLUR_RADIUS = 4;
constexpr uint32_t ATLAS_COLUMNS = 8;
constexpr uint32_t ATLAS_ROWS = 4;
constexpr uint32_t TILE_SIZE = 128;
constexpr uint32_t TILE_SUPERSAMPLE = 4;
constexpr uint32_t TILE_COUNT = ATLAS_COLUMNS * ATLAS_ROWS;
constexpr uint32_t TILE_MARGIN = 4; // pixels of atlas background left around each composited tile

// ---- per-worker counters --------------------------------------------------------------

struct worker_stats_t
{
    atomic_int32_t jobs_done[jobs::MAXIMUM_WORKERS + 1]; // index 0: the main thread helping
    atomic_int32_t busy[jobs::MAXIMUM_WORKERS + 1];
};

// ---- the image and the blur ------------------------------------------------------------

static void fill_plasma(uint8_t *pixels, uint32_t size, uint32_t seed)
{
    float32_t phase = (float32_t)(seed % 97) * 0.37f;
    for (uint32_t y = 0; y < size; y++)
    {
        for (uint32_t x = 0; x < size; x++)
        {
            float32_t u = (float32_t)x / (float32_t)size;
            float32_t v = (float32_t)y / (float32_t)size;
            float32_t wave = sinf(u * 12.0f + phase) + sinf(v * 9.0f - phase) + sinf((u + v) * 7.0f + phase * 2.0f);
            float32_t noise = random_hash_float(x * 65599u + y * 31u, seed);
            uint8_t *pixel = pixels + ((size_t)y * size + x) * 4;
            pixel[0] = (uint8_t)clamp((wave * 0.16f + 0.5f) * 255.0f + noise * 40.0f, 0.0f, 255.0f);
            pixel[1] = (uint8_t)clamp((sinf(u * 20.0f + v * 3.0f + phase) * 0.5f + 0.5f) * 255.0f, 0.0f, 255.0f);
            pixel[2] = (uint8_t)clamp((0.6f - wave * 0.15f) * 255.0f + noise * 60.0f, 0.0f, 255.0f);
            pixel[3] = 255;
        }
    }
}

struct blur_t
{
    const uint8_t *source;
    uint8_t *destination;
    uint32_t size;
    worker_stats_t *stats;
};

static void blur_rows(const blur_t *blur, uint32_t begin, uint32_t end)
{
    const int32_t size = (int32_t)blur->size;
    const int32_t radius = (int32_t)BLUR_RADIUS;
    const uint32_t taps = (uint32_t)((2 * radius + 1) * (2 * radius + 1));
    for (uint32_t row = begin; row < end; row++)
    {
        for (int32_t x = 0; x < size; x++)
        {
            uint32_t sum[3] = {0, 0, 0};
            for (int32_t dy = -radius; dy <= radius; dy++)
            {
                int32_t sample_y = clamp((int32_t)row + dy, 0, size - 1);
                const uint8_t *source_row = blur->source + (size_t)sample_y * blur->size * 4;
                for (int32_t dx = -radius; dx <= radius; dx++)
                {
                    int32_t sample_x = clamp(x + dx, 0, size - 1);
                    const uint8_t *pixel = source_row + (size_t)sample_x * 4;
                    sum[0] += pixel[0];
                    sum[1] += pixel[1];
                    sum[2] += pixel[2];
                }
            }
            uint8_t *destination = blur->destination + ((size_t)row * blur->size + (size_t)x) * 4;
            destination[0] = (uint8_t)(sum[0] / taps);
            destination[1] = (uint8_t)(sum[1] / taps);
            destination[2] = (uint8_t)(sum[2] / taps);
            destination[3] = 255;
        }
    }
}

static void _blur_range(void *user_data, uint32_t begin, uint32_t end, uint32_t worker_index)
{
    blur_t *blur = (blur_t *)user_data;
    atomic_add(&blur->stats->busy[worker_index], 1);
    blur_rows(blur, begin, end);
    atomic_add(&blur->stats->busy[worker_index], -1);
    atomic_add(&blur->stats->jobs_done[worker_index], 1);
}

struct blur_timing_t
{
    float64_t serial_milliseconds;
    float64_t parallel_milliseconds;
    bool identical; // the parallel result matches the serial one byte for byte
};

static blur_timing_t run_blur(jobs::context_t compute, blur_t *blur, uint8_t *serial_destination)
{
    blur_timing_t timing = {};
    blur_t serial = *blur;
    serial.destination = serial_destination;
    float64_t start = now();
    blur_rows(&serial, 0, blur->size);
    timing.serial_milliseconds = (now() - start) * 1000.0;
    start = now();
    jobs::parallel_for(compute, blur->size, 8, _blur_range, blur); // 8 rows per job: 128 jobs for a 1024 image
    timing.parallel_milliseconds = (now() - start) * 1000.0;
    timing.identical = memcmp(serial_destination, blur->destination, (size_t)blur->size * blur->size * 4) == 0;
    return timing;
}

// ---- streamed tiles ----------------------------------------------------------------------

struct atlas_t
{
    graphics::context_t gpu;
    graphics::texture_t texture; // sampled by the frame, color target of the workers' composite passes
    graphics::pipeline_t composite;
    graphics::sampler_t sampler;
    allocator_t *allocator;
    uint32_t generation;
    uint32_t landed;
    uint32_t landed_this_frame;
    float64_t started;
    float64_t finished;
};

struct tile_load_t
{
    jobs::context_t jobs;
    atlas_t *atlas;
    worker_stats_t *stats;
    uint32_t index;
    uint32_t generation;
    uint8_t *pixels; // TILE_SIZE^2 RGBA, produced on the worker
};

// Main thread: the bookkeeping. The tile itself already reached the GPU from the worker.
static void _landed(void *user_data, uint32_t)
{
    tile_load_t *load = (tile_load_t *)user_data;
    atlas_t *atlas = load->atlas;
    if (load->generation == atlas->generation) // a load from before an L press is not counted
    {
        atlas->landed++;
        atlas->landed_this_frame++;
        if (atlas->landed == TILE_COUNT)
        {
            atlas->finished = now();
        }
    }
    free(atlas->allocator, load, sizeof(*load));
}

// Worker: composite the tile into the atlas with its own commands. The tile texture is
// created without data and filled through the same commands, so the upload is ordered
// before the pass that samples it; the atlas is a color target the pass draws into.
// GPU order is submit order, so the frame that samples the atlas next sees the tile.
static bool composite_tile(tile_load_t *load)
{
    atlas_t *atlas = load->atlas;
    graphics::context_t gpu = atlas->gpu;
    graphics::texture_t tile = graphics::make_texture(gpu, {.width = TILE_SIZE, .height = TILE_SIZE, .label = "tile"});
    graphics::commands_t commands = graphics::begin_commands(gpu);
    if (!graphics::is_valid(gpu, tile) || !handle_is_valid(commands.handle) || !graphics::update(commands, tile, load->pixels, TILE_SIZE * TILE_SIZE * 4))
    {
        graphics::destroy(gpu, tile);
        graphics::submit(commands);
        return false;
    }
    graphics::pass_description_t pass = {};
    pass.color_targets[0].texture = atlas->texture;
    pass.color_targets[0].load = graphics::load_action_t::load;
    pass.label = "composite tile";
    graphics::begin_pass(commands, pass);
    graphics::apply_pipeline(commands, atlas->composite);
    graphics::bindings_t bindings = {};
    bindings.fragment.textures[0] = tile;
    bindings.fragment.samplers[0] = atlas->sampler;
    graphics::apply_bindings(commands, bindings);
    // the tile's rectangle, inset by TILE_MARGIN, in the atlas' clip space (row 0 at the top)
    const float32_t atlas_width = (float32_t)(ATLAS_COLUMNS * TILE_SIZE), atlas_height = (float32_t)(ATLAS_ROWS * TILE_SIZE);
    float32_t left = (float32_t)((load->index % ATLAS_COLUMNS) * TILE_SIZE + TILE_MARGIN);
    float32_t top = (float32_t)((load->index / ATLAS_COLUMNS) * TILE_SIZE + TILE_MARGIN);
    float32_t extent = (float32_t)(TILE_SIZE - 2 * TILE_MARGIN);
    jobs_shader::quad quad = {};
    quad.scale = {extent / atlas_width * 2.0f, extent / atlas_height * 2.0f};
    quad.offset = {left / atlas_width * 2.0f - 1.0f, 1.0f - (top + extent) / atlas_height * 2.0f};
    graphics::apply_uniforms(commands, graphics::shader_stage_t::vertex, jobs_shader::quad_SLOT, &quad, sizeof(quad));
    graphics::draw(commands, 0, 6);
    graphics::end_pass(commands);
    graphics::submit(commands);
    graphics::destroy(gpu, tile); // SDL keeps it alive until the submitted commands are done
    return true;
}

// Worker: render the tile at 4x into the worker's scratch arena, box-downsample it, then
// composite it into the atlas from this thread.
static void _load_tile(void *user_data, uint32_t worker_index)
{
    tile_load_t *load = (tile_load_t *)user_data;
    atomic_add(&load->stats->busy[worker_index], 1);
    const uint32_t large = TILE_SIZE * TILE_SUPERSAMPLE;
    uint8_t *scratch = (uint8_t *)allocate(allocator_temporary(), (size_t)large * large * 4); // gone when the job returns
    fill_plasma(scratch, large, load->index * 7919u + load->generation * 131u);
    load->pixels = (uint8_t *)allocate(allocator_temporary(), (size_t)TILE_SIZE * TILE_SIZE * 4);
    for (uint32_t y = 0; y < TILE_SIZE; y++)
    {
        for (uint32_t x = 0; x < TILE_SIZE; x++)
        {
            uint32_t sum[4] = {0, 0, 0, 0};
            for (uint32_t sub_y = 0; sub_y < TILE_SUPERSAMPLE; sub_y++)
            {
                for (uint32_t sub_x = 0; sub_x < TILE_SUPERSAMPLE; sub_x++)
                {
                    const uint8_t *pixel = scratch + (((size_t)y * TILE_SUPERSAMPLE + sub_y) * large + (size_t)x * TILE_SUPERSAMPLE + sub_x) * 4;
                    for (uint32_t channel = 0; channel < 4; channel++)
                    {
                        sum[channel] += pixel[channel];
                    }
                }
            }
            uint8_t *destination = load->pixels + ((size_t)y * TILE_SIZE + x) * 4;
            for (uint32_t channel = 0; channel < 4; channel++)
            {
                destination[channel] = (uint8_t)(sum[channel] / (TILE_SUPERSAMPLE * TILE_SUPERSAMPLE));
            }
        }
    }
    if (!composite_tile(load))
    {
        log_error("jobs: tile %u: %s", load->index, error());
    }
    load->pixels = nullptr; // temporary memory, already copied into the staging ring
    atomic_add(&load->stats->busy[worker_index], -1);
    atomic_add(&load->stats->jobs_done[worker_index], 1);
    if (!jobs::run_on_main(load->jobs, {_landed, load}))
    {
        log_error("jobs: tile %u: %s", load->index, error());
        free(load->atlas->allocator, load, sizeof(*load));
    }
}

static void start_loads(jobs::context_t io, atlas_t *atlas, worker_stats_t *stats)
{
    atlas->generation++;
    atlas->landed = 0;
    atlas->started = now();
    atlas->finished = 0.0;
    for (uint32_t index = 0; index < TILE_COUNT; index++)
    {
        tile_load_t *load = allocate_struct<tile_load_t>(atlas->allocator);
        *load = {io, atlas, stats, index, atlas->generation, nullptr};
        if (!jobs::run(io, {_load_tile, load}))
        {
            log_error("jobs: %s", error());
            free(atlas->allocator, load, sizeof(*load));
        }
    }
}

// The atlas texture (a color target the workers draw into) and the composite pipeline.
static bool create_atlas(atlas_t *atlas, graphics::context_t gpu, graphics::shader_t shader, allocator_t *allocator)
{
    *atlas = {};
    atlas->gpu = gpu;
    atlas->allocator = allocator;
    const uint32_t size = ATLAS_COLUMNS * TILE_SIZE * ATLAS_ROWS * TILE_SIZE * 4;
    uint8_t *grey = (uint8_t *)allocate(allocator, size);
    memset(grey, 0x30, size);
    atlas->texture = graphics::make_texture(gpu, {.width = ATLAS_COLUMNS * TILE_SIZE, .height = ATLAS_ROWS * TILE_SIZE, .usage = graphics::TEXTURE_USAGE_SAMPLED | graphics::TEXTURE_USAGE_COLOR_TARGET, .data = grey, .data_size = size, .label = "atlas"});
    free(allocator, grey, size);
    graphics::pipeline_description_t pipeline_description = {};
    pipeline_description.shader = shader;
    pipeline_description.color_target_formats[0] = graphics::texture_format_t::rgba8; // the atlas, not a window
    pipeline_description.label = "composite";
    atlas->composite = graphics::make_pipeline(gpu, pipeline_description);
    atlas->sampler = graphics::make_sampler(gpu, {.wrap_u = graphics::wrap_t::clamp, .wrap_v = graphics::wrap_t::clamp, .label = "clamp"});
    // The grey went into this thread's implicit upload commands. GPU order is submit order, so
    // they must be submitted before a worker's composite is, or the grey lands on top of the tiles.
    graphics::flush(gpu);
    return graphics::is_valid(gpu, atlas->texture) && handle_is_valid(atlas->composite.handle) && handle_is_valid(atlas->sampler.handle);
}

static void clear_atlas(atlas_t *atlas)
{
    const uint32_t size = ATLAS_COLUMNS * TILE_SIZE * ATLAS_ROWS * TILE_SIZE * 4;
    uint8_t *grey = (uint8_t *)allocate(allocator_temporary(), size);
    memset(grey, 0x30, size);
    graphics::update(atlas->gpu, atlas->texture, grey, size);
    graphics::flush(atlas->gpu); // before the reloaded tiles composite over it (see create_atlas)
}

static void destroy_atlas(atlas_t *atlas)
{
    graphics::destroy(atlas->gpu, atlas->sampler);
    graphics::destroy(atlas->gpu, atlas->composite);
    graphics::destroy(atlas->gpu, atlas->texture);
}

// ---- panel ---------------------------------------------------------------------------------

constexpr float32_t HISTOGRAM_HEIGHT = 36.0f; // points, as imgui's PlotHistogram was given

// The example's readout panel: a raised, bordered card in the window's corner, placed
// absolutely so it is out of the flow and never moves the scene under it. This is what
// ImGui::Begin gave for free; on the core it is a box, and the theme says what it looks
// like. Every example that shows numbers over a scene declares its own - one main.cpp per
// example is the rule here, and a shared helper would only hide four lines of style.
static void _begin_readout(ui::builder_t frame, const char *title)
{
    const ui::theme_t &tokens = ui::theme(frame);
    ui::begin_box(frame, {.id = title,
                          .gap = ui::points(4.0f),
                          .padding = ui::edges(12.0f, 10.0f),
                          .position = ui::position_t::absolute,
                          .offset = {10.0f, 372.0f},
                          .style = {.fill = ui::solid(tokens.background_raised),
                                    .border = ui::solid(tokens.border),
                                    .border_width = ui::pixels(1.0f),
                                    .corner_radius = ui::corners(tokens.corner_radius_large)}});
}

static void _end_readout(ui::builder_t frame)
{
    ui::end_box(frame);
}

// A rule with what follows it named under it: imgui's SeparatorText the other way round.
static void _section(ui::builder_t frame, const char *title)
{
    ui::separator(frame);
    ui::text(frame, title, {.style = {.text = ui::solid(ui::theme(frame).text_muted)}});
}

// A histogram is a row of bars, so here it is a row of boxes: each bar takes an equal share of
// the width and is as tall as its share of the tallest, sitting on the bottom edge. Nothing is
// drawn and nothing is measured - the solver does both - and unlike a plot drawn into a render
// buffer it is never a frame behind the width it was given.
static void worker_histogram(ui::builder_t frame, const char *label, jobs::context_t context, const worker_stats_t *stats)
{
    const ui::theme_t &tokens = ui::theme(frame);
    uint32_t count = jobs::worker_count(context);
    float32_t done[jobs::MAXIMUM_WORKERS + 1];
    int32_t total = 0, busy = 0;
    float32_t peak = 0.0f;
    for (uint32_t worker_index = 0; worker_index <= count; worker_index++)
    {
        done[worker_index] = (float32_t)atomic_load(&stats->jobs_done[worker_index]);
        total += atomic_load(&stats->jobs_done[worker_index]);
        busy += atomic_load(&stats->busy[worker_index]) > 0 ? 1 : 0;
        peak = maximum(peak, done[worker_index]);
    }
    ui::text(frame, ui::format(frame, "%s: %d job(s) over main + %u worker(s), %d busy now", label, total, count, busy));
    ui::begin_box(frame, {.id = label,
                          .width = ui::grow(),
                          .height = ui::fixed(HISTOGRAM_HEIGHT),
                          .direction = ui::direction_t::row,
                          .gap = ui::points(2.0f),
                          .align_y = ui::alignment_t::end,
                          .style = {.fill = ui::solid(tokens.background_recessed), .corner_radius = ui::corners(tokens.corner_radius)}});
    for (uint32_t worker_index = 0; worker_index <= count; worker_index++)
    {
        float32_t bar = peak > 0.0f ? done[worker_index] / peak * HISTOGRAM_HEIGHT : 0.0f;
        ui::box(frame, {.key = worker_index + 1, .width = ui::grow(), .height = ui::fixed(maximum(1.0f, bar)), .style = {.fill = ui::solid(tokens.accent)}});
    }
    ui::end_box(frame);
}

// ---- selftest --------------------------------------------------------------------------------

static int selftest(allocator_t *allocator)
{
    jobs::context_t compute = jobs::create({.name = "compute", .allocator = allocator});
    jobs::context_t io = jobs::create({.worker_count = 2, .name = "io", .allocator = allocator});
    graphics::context_t gpu = graphics::create({.debug = true, .allocator = allocator}); // no window: a device is enough to composite and read back
    if (!jobs::is_valid(compute) || !jobs::is_valid(io) || !graphics::is_valid(gpu))
    {
        log_error("%s", error());
        return 1;
    }
    worker_stats_t *compute_stats = allocate_struct<worker_stats_t>(allocator);
    worker_stats_t *io_stats = allocate_struct<worker_stats_t>(allocator);
    uint8_t *source = (uint8_t *)allocate(allocator, (size_t)IMAGE_SIZE * IMAGE_SIZE * 4);
    uint8_t *serial = (uint8_t *)allocate(allocator, (size_t)IMAGE_SIZE * IMAGE_SIZE * 4);
    uint8_t *parallel = (uint8_t *)allocate(allocator, (size_t)IMAGE_SIZE * IMAGE_SIZE * 4);
    fill_plasma(source, IMAGE_SIZE, 1);
    blur_t blur = {source, parallel, IMAGE_SIZE, compute_stats};
    blur_timing_t timing = run_blur(compute, &blur, serial);
    log_info("jobs selftest: blur serial %.1f ms, parallel %.1f ms on %u worker(s) + main, %s", timing.serial_milliseconds, timing.parallel_milliseconds, jobs::worker_count(compute), timing.identical ? "identical" : "DIFFERENT");
    bool ok = timing.identical;

    graphics::shader_t shader = graphics::make_shader(gpu, jobs_shader::description());
    atlas_t atlas = {};
    if (!create_atlas(&atlas, gpu, shader, allocator))
    {
        log_error("jobs selftest: %s", error());
        ok = false;
    }
    start_loads(io, &atlas, io_stats);
    float64_t deadline = now() + 30.0;
    while (atlas.landed < TILE_COUNT && now() < deadline)
    {
        jobs::update(io); // no poll() here: deliver by hand
        thread_sleep(1);
    }
    log_info("jobs selftest: %u / %u tile(s) composited on the io workers in %.1f ms", atlas.landed, TILE_COUNT, (atlas.finished - atlas.started) * 1000.0);
    ok = ok && atlas.landed == TILE_COUNT;

    // read the atlas back: every tile's centre is plasma, its margin still the background grey
    image_t image = {};
    if (ok && !graphics::read_texture(gpu, atlas.texture, allocator, &image))
    {
        log_error("jobs selftest: %s", error());
        ok = false;
    }
    for (uint32_t index = 0; ok && index < TILE_COUNT; index++)
    {
        uint32_t column = index % ATLAS_COLUMNS, row = index / ATLAS_COLUMNS;
        const uint8_t *centre = image.pixels + (((size_t)row * TILE_SIZE + TILE_SIZE / 2) * image.width + (size_t)column * TILE_SIZE + TILE_SIZE / 2) * 4;
        const uint8_t *margin = image.pixels + (((size_t)row * TILE_SIZE + 1) * image.width + (size_t)column * TILE_SIZE + 1) * 4;
        bool centre_plasma = centre[3] == 255 && !(centre[0] == 0x30 && centre[1] == 0x30 && centre[2] == 0x30);
        bool margin_grey = margin[0] == 0x30 && margin[1] == 0x30 && margin[2] == 0x30;
        if (!centre_plasma || !margin_grey)
        {
            log_error("jobs selftest: tile %u: centre %u,%u,%u,%u margin %u,%u,%u", index, centre[0], centre[1], centre[2], centre[3], margin[0], margin[1], margin[2]);
            ok = false;
        }
    }
    image_free(&image);

    jobs::destroy(io); // the loads in flight finish first
    jobs::destroy(compute);
    destroy_atlas(&atlas);
    graphics::destroy(gpu, shader);
    graphics::destroy(gpu);
    free(allocator, source, (size_t)IMAGE_SIZE * IMAGE_SIZE * 4);
    free(allocator, serial, (size_t)IMAGE_SIZE * IMAGE_SIZE * 4);
    free(allocator, parallel, (size_t)IMAGE_SIZE * IMAGE_SIZE * 4);
    free(allocator, compute_stats, sizeof(*compute_stats));
    free(allocator, io_stats, sizeof(*io_stats));
    log_info("jobs selftest: %s", ok ? "pass" : "FAIL");
    return ok ? 0 : 1;
}

// ---- main -------------------------------------------------------------------------------------

int main(int argument_count, char **arguments)
{
    const char *screenshot_path = nullptr;
    uint64_t screenshot_frame = 30;
    uint64_t close_after_frame = 0;
    bool run_selftest = false;
    bool track_memory = false;
    for (int argument_index = 1; argument_index < argument_count; argument_index++)
    {
        if (strcmp(arguments[argument_index], "--screenshot") == 0 && argument_index + 1 < argument_count)
        {
            screenshot_path = arguments[++argument_index];
        }
        else if (strcmp(arguments[argument_index], "--frames") == 0 && argument_index + 1 < argument_count)
        {
            screenshot_frame = (uint64_t)atoi(arguments[++argument_index]);
        }
        else if (strcmp(arguments[argument_index], "--close-after") == 0 && argument_index + 1 < argument_count)
        {
            close_after_frame = (uint64_t)atoi(arguments[++argument_index]);
        }
        else if (strcmp(arguments[argument_index], "--selftest") == 0)
        {
            run_selftest = true;
        }
        else if (strcmp(arguments[argument_index], "--track-memory") == 0)
        {
            track_memory = true;
        }
    }

    tracking_allocator_t tracking = {};
    allocator_t tracking_adapter = {};
    allocator_t *allocator = allocator_default();
    if (track_memory)
    {
        tracking_init(&tracking);
        tracking_adapter = tracking_allocator(&tracking);
        allocator = &tracking_adapter;
        tracking_set_scope(&tracking, "jobs");
    }

    if (!application::init({.allocator = allocator}))
    {
        log_error("%s", error());
        return 1;
    }
    int result = 0;
    if (run_selftest)
    {
        result = selftest(allocator);
    }
    else
    {
        application::window_t window = application::make_window({.title = "pyco base - jobs  (B: blur again, L: reload atlas)", .width = 1280, .height = 720});
        graphics::context_t gpu = graphics::create({.debug = true, .allocator = allocator});
        if (!application::is_valid(window) || !graphics::is_valid(gpu) || !graphics::claim(gpu, window, {}))
        {
            log_error("%s", error());
            return 1;
        }
        ui::context_t panel = ui::create({.graphics = gpu, .window = window});
        jobs::context_t compute = jobs::create({.name = "compute", .allocator = allocator});
        jobs::context_t io = jobs::create({.worker_count = 2, .name = "io", .allocator = allocator});

        graphics::shader_t shader = graphics::make_shader(gpu, jobs_shader::description());
        graphics::pipeline_description_t pipeline_description = {};
        pipeline_description.shader = shader;
        pipeline_description.label = "jobs quad";
        graphics::pipeline_t pipeline = graphics::make_pipeline(gpu, pipeline_description);

        worker_stats_t *compute_stats = allocate_struct<worker_stats_t>(allocator);
        worker_stats_t *io_stats = allocate_struct<worker_stats_t>(allocator);
        uint8_t *source = (uint8_t *)allocate(allocator, (size_t)IMAGE_SIZE * IMAGE_SIZE * 4);
        uint8_t *serial = (uint8_t *)allocate(allocator, (size_t)IMAGE_SIZE * IMAGE_SIZE * 4);
        uint8_t *parallel = (uint8_t *)allocate(allocator, (size_t)IMAGE_SIZE * IMAGE_SIZE * 4);
        fill_plasma(source, IMAGE_SIZE, 1);
        blur_t blur = {source, parallel, IMAGE_SIZE, compute_stats};
        blur_timing_t timing = run_blur(compute, &blur, serial);
        graphics::texture_t blurred = graphics::make_texture(gpu, {.width = IMAGE_SIZE, .height = IMAGE_SIZE, .data = parallel, .data_size = IMAGE_SIZE * IMAGE_SIZE * 4, .label = "blurred"});

        atlas_t atlas = {};
        if (!create_atlas(&atlas, gpu, shader, allocator))
        {
            log_error("%s", error());
            return 1;
        }
        start_loads(io, &atlas, io_stats);

        float64_t longest_frame = 0.0;
        while (application::poll())
        {
            if (track_memory)
            {
                tracking_next_frame(&tracking);
            }
            if (application::key_pressed(window, application::key_t::escape))
            {
                application::request_quit();
            }
            if (application::key_pressed(window, application::key_t::b) && !ui::wants_keyboard(panel))
            {
                timing = run_blur(compute, &blur, serial);
                graphics::update(gpu, blurred, parallel, IMAGE_SIZE * IMAGE_SIZE * 4);
            }
            if (application::key_pressed(window, application::key_t::l) && !ui::wants_keyboard(panel))
            {
                clear_atlas(&atlas);
                start_loads(io, &atlas, io_stats);
            }
            if (application::frame_index() > 1 && application::delta_time() > longest_frame)
            {
                longest_frame = application::delta_time();
            }
            if (screenshot_path && application::frame_index() == screenshot_frame)
            {
                graphics::screenshot(gpu, screenshot_path);
            }
            if (screenshot_path && application::frame_index() > screenshot_frame)
            {
                application::request_quit();
            }
            if (close_after_frame && application::frame_index() == close_after_frame)
            {
                SDL_Event close_event = {};
                close_event.type = SDL_EVENT_WINDOW_CLOSE_REQUESTED;
                close_event.window.windowID = SDL_GetWindowID(application::sdl_window(window));
                SDL_PushEvent(&close_event);
            }

            ui::builder_t panel_frame = ui::begin(panel);
            _begin_readout(panel_frame, "jobs");
            ui::text(panel_frame, ui::format(panel_frame, "%u logical cores; compute: %u workers, io: %u workers", processor_count(), jobs::worker_count(compute), jobs::worker_count(io)));
            _section(panel_frame, "box blur, 1024 x 1024, radius 4 (B)");
            ui::text(panel_frame, ui::format(panel_frame, "serial   %7.1f ms", timing.serial_milliseconds));
            ui::text(panel_frame, ui::format(panel_frame, "parallel %7.1f ms   x%.1f   %s", timing.parallel_milliseconds, timing.parallel_milliseconds > 0.0 ? timing.serial_milliseconds / timing.parallel_milliseconds : 0.0, timing.identical ? "identical" : "DIFFERENT"));
            _section(panel_frame, "atlas, 32 tiles rendered at 4x and composited on io, each through its own commands (L)");
            if (atlas.finished > 0.0)
            {
                ui::text(panel_frame, ui::format(panel_frame, "%u / %u landed, streamed in %.0f ms", atlas.landed, TILE_COUNT, (atlas.finished - atlas.started) * 1000.0));
            }
            else
            {
                ui::text(panel_frame, ui::format(panel_frame, "%u / %u landed, %u this frame, main-queue pending %u", atlas.landed, TILE_COUNT, atlas.landed_this_frame, jobs::main_pending(io)));
            }
            ui::text(panel_frame, ui::format(panel_frame, "frame %.2f ms, longest %.2f ms", application::delta_time() * 1000.0, longest_frame * 1000.0));
            _section(panel_frame, "jobs per thread (bar 0 is the main thread helping)");
            worker_histogram(panel_frame, "compute", compute, compute_stats);
            worker_histogram(panel_frame, "io", io, io_stats);
            _end_readout(panel_frame);
            ui::end(panel_frame);
            atlas.landed_this_frame = 0;

            graphics::commands_t frame = graphics::begin_frame(gpu);
            if (!handle_is_valid(frame.handle))
            {
                continue;
            }
            if (graphics::begin_window(frame, window))
            {
                int32_t width = 0, height = 0;
                application::pixel_size(window, &width, &height);
                float32_t aspect = height ? (float32_t)width / (float32_t)height : 1.0f;
                graphics::pass_description_t pass = {};
                pass.color_targets[0].clear = color(0.08f, 0.08f, 0.1f);
                graphics::begin_pass(frame, pass);
                graphics::apply_pipeline(frame, pipeline);
                graphics::bindings_t bindings = {};
                bindings.fragment.samplers[0] = atlas.sampler;

                jobs_shader::quad left = {}; // the blurred image: square, the top half of the window
                left.scale = {0.96f / aspect, 0.96f};
                left.offset = {-0.97f, 0.0f};
                bindings.fragment.textures[0] = blurred;
                graphics::apply_bindings(frame, bindings);
                graphics::apply_uniforms(frame, graphics::shader_stage_t::vertex, jobs_shader::quad_SLOT, &left, sizeof(left));
                graphics::draw(frame, 0, 6);

                jobs_shader::quad right = {}; // the atlas: 2:1, next to it
                right.scale = {1.92f / aspect, 0.96f};
                right.offset = {-0.97f + 0.96f / aspect + 0.04f, 0.0f};
                bindings.fragment.textures[0] = atlas.texture;
                graphics::apply_bindings(frame, bindings);
                graphics::apply_uniforms(frame, graphics::shader_stage_t::vertex, jobs_shader::quad_SLOT, &right, sizeof(right));
                graphics::draw(frame, 0, 6);
                graphics::end_pass(frame);
                ui::render(panel, frame);
                graphics::end_window(frame);
            }
            graphics::end_frame(frame);
        }

        jobs::destroy(io); // finishes the loads in flight and lands them (the gpu is still alive)
        jobs::destroy(compute);
        free(allocator, source, (size_t)IMAGE_SIZE * IMAGE_SIZE * 4);
        free(allocator, serial, (size_t)IMAGE_SIZE * IMAGE_SIZE * 4);
        free(allocator, parallel, (size_t)IMAGE_SIZE * IMAGE_SIZE * 4);
        free(allocator, compute_stats, sizeof(*compute_stats));
        free(allocator, io_stats, sizeof(*io_stats));
        destroy_atlas(&atlas);
        graphics::destroy(gpu, blurred);
        graphics::destroy(gpu, pipeline);
        graphics::destroy(gpu, shader);
        ui::destroy(panel);
        graphics::destroy(gpu);
        application::destroy(window);
    }
    application::shutdown();

    if (track_memory)
    {
        tracking_stats_t stats = tracking_stats(&tracking);
        tracking_report(&tracking, stats.live_count ? log_level_t::error : log_level_t::info);
        bool clean = tracking_check(&tracking) && stats.live_count == 0;
        tracking_free(&tracking);
        if (!clean)
        {
            result = 1;
        }
    }
    return result;
}
