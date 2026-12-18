// visibility - what is seen, counted on the GPU. What an occlusion query answers, without one: every
// object draws its id into an r32u target beside the picture, the depth test keeping the nearest; a compute pass adds
// one to its id's count for every texel of that target, with atomics, into a storage buffer; and a read request
// (graphics::request_read) brings the counts back a frame or two later, never waited for. A wall stands in the middle
// of the scene and eight boxes swing through it: the panel lists each one's texels, and one behind the wall counts 0.
//
//   visibility              a window: the scene, and the panel with every object's texels and how many are seen
//   visibility --selftest   no window - the application up (SDL_GPU makes a device only with SDL's video running,
//                           SDL_gpu.c:602-607) and a device: a still scene at 256 x 256 whose answer is known, the
//                           GPU's counts against a count made on the CPU from the same ID target read back, every box
//                           behind the wall at 0 and every one in front of it seen; exit 0 on pass
//
// On `application::poll()`: the boxes move with the clock, so the loop turns every iteration.

#include "pyco_base.h"
#include "visibility_scene_shader.h"
#include "visibility_ids_shader.h"
#include "visibility_count_shader.h"
#include <math.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

using namespace pyco;

struct vertex_t
{
    float32_t x, y, z;
    float32_t nx, ny, nz;
};

// A unit box, 24 vertices so every face has its own normal.
static vertex_t BOX[24];
static uint16_t BOX_INDICES[36];

static void _build_box()
{
    const float32_t NORMALS[6][3] = {{0, 0, -1}, {0, 0, 1}, {0, -1, 0}, {0, 1, 0}, {-1, 0, 0}, {1, 0, 0}};
    const float32_t TANGENTS[6][3] = {{1, 0, 0}, {-1, 0, 0}, {1, 0, 0}, {1, 0, 0}, {0, 0, 1}, {0, 0, -1}};
    for (uint32_t face = 0; face < 6; face++)
    {
        vector3_t normal = {NORMALS[face][0], NORMALS[face][1], NORMALS[face][2]};
        vector3_t tangent = {TANGENTS[face][0], TANGENTS[face][1], TANGENTS[face][2]};
        vector3_t bitangent = vector3_cross(tangent, normal);
        for (uint32_t corner = 0; corner < 4; corner++)
        {
            float32_t u = (corner == 1 || corner == 2) ? 0.5f : -0.5f;
            float32_t v = (corner >= 2) ? 0.5f : -0.5f;
            vector3_t position = normal * 0.5f + tangent * u + bitangent * v;
            BOX[face * 4 + corner] = {position.x, position.y, position.z, normal.x, normal.y, normal.z};
        }
        uint16_t base = (uint16_t)(face * 4);
        uint16_t *index = BOX_INDICES + face * 6;
        index[0] = base;
        index[1] = base + 1;
        index[2] = base + 2;
        index[3] = base;
        index[4] = base + 2;
        index[5] = base + 3;
    }
}

// ---- the scene ---------------------------------------------------------------------------------------------------
// Ids: 0 is nothing, 1 .. OBJECT_COUNT the boxes, WALL_ID the wall. The camera looks down +z at the wall, which stands
// at z = 0, WALL_WIDTH x WALL_HEIGHT; each box swings in z through it on a lane of its own. The still scene - the
// selftest's - puts each box at its STILL_DEPTH: the ones at +3 stand wholly in the wall's shadow (their lanes lie
// well inside it as seen from the eye), the ones at -3 wholly in front of it.

constexpr uint32_t OBJECT_COUNT = 8;
constexpr uint32_t WALL_ID = OBJECT_COUNT + 1;
constexpr uint32_t ID_COUNT = WALL_ID + 1;
constexpr float32_t WALL_WIDTH = 6.0f;
constexpr float32_t WALL_HEIGHT = 4.0f;
constexpr float32_t BOX_SIZE = 0.8f;
constexpr float32_t SWING = 3.0f; // how far in front of and behind the wall a box swings
constexpr uint32_t SELFTEST_SIZE = 256;
const vector3_t EYE = {0.0f, 0.0f, -10.0f};
const float32_t LANES_X[OBJECT_COUNT] = {-2.4f, -0.8f, 0.8f, 2.4f, -2.4f, -0.8f, 0.8f, 2.4f};
const float32_t LANES_Y[OBJECT_COUNT] = {1.0f, 1.0f, 1.0f, 1.0f, -1.0f, -1.0f, -1.0f, -1.0f};
const float32_t STILL_DEPTH[OBJECT_COUNT] = {-SWING, SWING, -SWING, SWING, SWING, -SWING, SWING, -SWING};

// Where box `index` stands: swinging with the clock, or still at its STILL_DEPTH (the selftest's scene).
static matrix4_t _box_model(uint32_t index, float32_t time, bool still)
{
    float32_t depth = still ? STILL_DEPTH[index] : SWING * sinf(time * 0.5f + (float32_t)index * 0.8f);
    float32_t turn = still ? 0.0f : time * 0.6f + (float32_t)index;
    return matrix4_translate({LANES_X[index], LANES_Y[index], depth}) * matrix4_rotate_y(turn) * matrix4_scale({BOX_SIZE, BOX_SIZE, BOX_SIZE});
}

static matrix4_t _wall_model() { return matrix4_scale({WALL_WIDTH, WALL_HEIGHT, 0.2f}); }

static vector4_t _box_color(uint32_t index)
{
    float32_t hue = (float32_t)index / (float32_t)OBJECT_COUNT;
    return {0.5f + 0.45f * cosf(6.2831853f * hue), 0.5f + 0.45f * cosf(6.2831853f * (hue - 0.333f)), 0.5f + 0.45f * cosf(6.2831853f * (hue - 0.667f)), 1.0f};
}

static matrix4_t _view_projection(uint32_t width, uint32_t height)
{
    matrix4_t view = matrix4_look_at(EYE, {0.0f, 0.0f, 0.0f}, {0.0f, 1.0f, 0.0f});
    return matrix4_perspective(radians(50.0f), (float32_t)width / (float32_t)height, 0.1f, 100.0f) * view;
}

// What the GPU needs for the ids and their counts, the window's and the selftest's alike.
struct counter_t
{
    graphics::buffer_t vertices;
    graphics::buffer_t indices;
    graphics::shader_t id_shader;
    graphics::pipeline_t id_pipeline;
    graphics::compute_pipeline_t count_pipeline;
    graphics::buffer_t counts; // ID_COUNT texel counts, written by the count pass, read back by a request
    graphics::texture_t id_target;
    graphics::texture_t id_depth;
    uint32_t width, height;
};

static bool _counter_targets(graphics::context_t gpu, counter_t *counter, uint32_t width, uint32_t height)
{
    graphics::destroy(gpu, counter->id_target);
    graphics::destroy(gpu, counter->id_depth);
    counter->width = width;
    counter->height = height;
    // a color target the pass draws ids into, and a storage texture the count pass loads by texel
    counter->id_target = graphics::make_texture(gpu, {.width = width, .height = height, .format = graphics::texture_format_t::r32u, .usage = graphics::TEXTURE_USAGE_COLOR_TARGET | graphics::TEXTURE_USAGE_STORAGE_READ, .label = "ids"});
    counter->id_depth = graphics::make_texture(gpu, {.width = width, .height = height, .format = graphics::texture_format_t::depth32f, .usage = graphics::TEXTURE_USAGE_DEPTH_TARGET, .label = "ids' depth"});
    return graphics::is_valid(gpu, counter->id_target) && graphics::is_valid(gpu, counter->id_depth);
}

static bool _counter_make(graphics::context_t gpu, counter_t *counter, uint32_t width, uint32_t height)
{
    if (!graphics::texture_format_supported(gpu, graphics::texture_format_t::r32u, graphics::TEXTURE_USAGE_COLOR_TARGET | graphics::TEXTURE_USAGE_STORAGE_READ))
    {
        log_error("visibility: r32u is not a color target and a storage texture on this device");
        return false;
    }
    counter->vertices = graphics::make_buffer(gpu, {.usage = graphics::BUFFER_USAGE_VERTEX, .data = BOX, .data_size = sizeof(BOX), .label = "box"});
    counter->indices = graphics::make_buffer(gpu, {.usage = graphics::BUFFER_USAGE_INDEX, .data = BOX_INDICES, .data_size = sizeof(BOX_INDICES), .label = "box indices"});
    counter->id_shader = graphics::make_shader(gpu, visibility_ids_shader::description());
    graphics::pipeline_description_t ids = {};
    ids.shader = counter->id_shader;
    ids.vertex_buffers[0].pitch = sizeof(vertex_t);
    ids.vertex_attributes[0] = {0, 0, graphics::vertex_format_t::float3, offsetof(vertex_t, x)};
    ids.vertex_attributes[1] = {1, 0, graphics::vertex_format_t::float3, offsetof(vertex_t, nx)};
    ids.cull = graphics::cull_t::back;
    ids.depth_test = true;
    ids.depth_write = true;
    ids.color_target_formats[0] = graphics::texture_format_t::r32u; // no blending: integer targets refuse it
    ids.depth_format = graphics::texture_format_t::depth32f;
    ids.label = "ids";
    counter->id_pipeline = graphics::make_pipeline(gpu, ids);
    counter->count_pipeline = graphics::make_compute_pipeline(gpu, visibility_count_shader::compute_description());
    counter->counts = graphics::make_buffer(gpu, {.usage = graphics::BUFFER_USAGE_STORAGE | graphics::BUFFER_USAGE_STORAGE_WRITE, .size = ID_COUNT * sizeof(uint32_t), .label = "counts"});
    return graphics::is_valid(gpu, counter->vertices) && graphics::is_valid(gpu, counter->indices) && handle_is_valid(counter->id_pipeline.handle) && handle_is_valid(counter->count_pipeline.handle) &&
           graphics::is_valid(gpu, counter->counts) && _counter_targets(gpu, counter, width, height);
}

static void _counter_free(graphics::context_t gpu, counter_t *counter)
{
    graphics::destroy(gpu, counter->id_target);
    graphics::destroy(gpu, counter->id_depth);
    graphics::destroy(gpu, counter->counts);
    graphics::destroy(gpu, counter->count_pipeline);
    graphics::destroy(gpu, counter->id_pipeline);
    graphics::destroy(gpu, counter->id_shader);
    graphics::destroy(gpu, counter->indices);
    graphics::destroy(gpu, counter->vertices);
    *counter = {};
}

// The ids drawn, then counted: the counts zeroed, every object's id into the target with the nearest kept - the wall
// among them unless `wall` is false - and a count pass over every texel. Recorded on `commands`; a read request after
// it brings the counts back.
static void _counter_record(graphics::commands_t commands, const counter_t &counter, float32_t time, bool still, bool wall)
{
    const uint32_t zeros[ID_COUNT] = {};
    graphics::update(commands, counter.counts, zeros, sizeof(zeros));

    graphics::pass_description_t pass = {};
    pass.color_targets[0].texture = counter.id_target; // cleared to 0: nothing
    pass.depth.texture = counter.id_depth;
    pass.depth.discard = true;
    pass.label = "ids";
    graphics::begin_pass(commands, pass);
    graphics::apply_pipeline(commands, counter.id_pipeline);
    graphics::bindings_t bindings = {};
    bindings.vertex_buffers[0] = counter.vertices;
    bindings.index_buffer = counter.indices;
    graphics::apply_bindings(commands, bindings);
    matrix4_t view_projection = _view_projection(counter.width, counter.height);
    for (uint32_t id = 1; id <= (wall ? WALL_ID : OBJECT_COUNT); id++)
    {
        visibility_ids_shader::object uniforms = {};
        uniforms.model_view_projection = view_projection * (id == WALL_ID ? _wall_model() : _box_model(id - 1, time, still));
        uniforms.object_id = id;
        graphics::apply_uniforms(commands, graphics::shader_stage_t::vertex, visibility_ids_shader::object_SLOT, &uniforms, sizeof(uniforms));
        graphics::apply_uniforms(commands, graphics::shader_stage_t::fragment, visibility_ids_shader::object_SLOT, &uniforms, sizeof(uniforms));
        graphics::draw_indexed(commands, 0, PYCO_COUNT_OF(BOX_INDICES));
    }
    graphics::end_pass(commands);

    graphics::compute_pass_description_t count_pass = {};
    count_pass.readwrite_buffers[0].buffer = counter.counts;
    count_pass.label = "count";
    graphics::begin_compute_pass(commands, count_pass);
    graphics::apply_compute_pipeline(commands, counter.count_pipeline);
    graphics::stage_bindings_t read = {};
    read.storage_textures[0] = counter.id_target;
    graphics::apply_compute_bindings(commands, read);
    visibility_count_shader::counting counting = {};
    counting.size[0] = counter.width;
    counting.size[1] = counter.height;
    counting.id_count = ID_COUNT;
    graphics::apply_uniforms(commands, graphics::shader_stage_t::compute, visibility_count_shader::counting_SLOT, &counting, sizeof(counting));
    graphics::dispatch(commands, (counter.width + 7) / 8, (counter.height + 7) / 8);
    graphics::end_compute_pass(commands);
}

// ---- the selftest: a device and no window ------------------------------------------------------------------------------

// What id `id` is in the still scene, and whether it is wholly hidden there: the background and the wall are seen,
// a box at a positive STILL_DEPTH stands in the wall's shadow, one at a negative depth in front of it.
static void _still_id(uint32_t id, const char **name, bool *hidden)
{
    if (id == 0)
    {
        *name = "nothing";
        *hidden = false;
    }
    else if (id == WALL_ID)
    {
        *name = "the wall";
        *hidden = false;
    }
    else if (STILL_DEPTH[id - 1] > 0.0f)
    {
        *name = "a box behind the wall";
        *hidden = true;
    }
    else
    {
        *name = "a box in front of it";
        *hidden = false;
    }
}

static int32_t _selftest()
{
    graphics::context_t gpu = graphics::create({.debug = true}); // no window: a device is enough to draw, count and read back
    if (!graphics::is_valid(gpu))
    {
        log_error("visibility selftest: %s", error());
        return 1;
    }
    counter_t counter = {};
    if (!_counter_make(gpu, &counter, SELFTEST_SIZE, SELFTEST_SIZE))
    {
        log_error("visibility selftest: %s", error());
        _counter_free(gpu, &counter);
        graphics::destroy(gpu);
        return 1;
    }
    graphics::commands_t commands = graphics::begin_commands(gpu);
    _counter_record(commands, counter, 0.0f, true, true);
    graphics::read_request_t counts_read = graphics::request_read(commands, counter.counts);
    graphics::read_request_t ids_read = graphics::request_read(commands, counter.id_target); // the same ids, for the CPU's own count
    // and the same scene with the wall taken away: every box in view, so a 0 above is the wall's doing, not the frame's
    _counter_record(commands, counter, 0.0f, true, false);
    graphics::read_request_t open_read = graphics::request_read(commands, counter.counts);
    bool ok = graphics::submit(commands);
    void *counts_data = nullptr, *ids_data = nullptr, *open_data = nullptr;
    uint32_t counts_size = 0, ids_size = 0, open_size = 0;
    ok = ok && graphics::read_wait(gpu, counts_read) && graphics::read_take(gpu, counts_read, allocator_default(), &counts_data, &counts_size);
    ok = ok && graphics::read_wait(gpu, ids_read) && graphics::read_take(gpu, ids_read, allocator_default(), &ids_data, &ids_size);
    ok = ok && graphics::read_wait(gpu, open_read) && graphics::read_take(gpu, open_read, allocator_default(), &open_data, &open_size);
    if (!ok)
    {
        log_error("visibility selftest: %s", error());
    }
    const uint32_t texels = SELFTEST_SIZE * SELFTEST_SIZE;
    ok = ok && counts_size == ID_COUNT * sizeof(uint32_t) && ids_size == texels * sizeof(uint32_t) && open_size == ID_COUNT * sizeof(uint32_t);
    uint32_t failures = ok ? 0 : 1;
    if (ok)
    {
        const uint32_t *gpu_counts = (const uint32_t *)counts_data;
        const uint32_t *ids = (const uint32_t *)ids_data;
        uint32_t cpu_counts[ID_COUNT] = {};
        uint32_t strays = 0; // texels holding no id of the list
        for (uint32_t texel = 0; texel < texels; texel++)
        {
            if (ids[texel] < ID_COUNT)
            {
                cpu_counts[ids[texel]]++;
            }
            else
            {
                strays++;
            }
        }
        uint32_t sum = 0;
        for (uint32_t id = 0; id < ID_COUNT; id++)
        {
            sum += gpu_counts[id];
            const char *name = nullptr;
            bool hidden = false; // the scene's known answer: what this id is expected to count
            _still_id(id, &name, &hidden);
            bool known = hidden ? gpu_counts[id] == 0 : gpu_counts[id] > 0;
            bool same = gpu_counts[id] == cpu_counts[id];
            log_info("visibility selftest: id %u, %s: %u texel(s) on the GPU, %u on the CPU%s", id, name, gpu_counts[id], cpu_counts[id], same && known ? "" : "  <- FAIL");
            failures += same && known ? 0 : 1;
        }
        if (strays != 0 || sum != texels)
        {
            log_error("visibility selftest: %u texel(s) of no id, %u counted of %u", strays, sum, texels);
            failures++;
        }
        const uint32_t *open_counts = (const uint32_t *)open_data;
        for (uint32_t id = 1; id <= WALL_ID; id++)
        {
            bool known = id == WALL_ID ? open_counts[id] == 0 : open_counts[id] > 0;
            log_info("visibility selftest: with no wall, id %u: %u texel(s)%s", id, open_counts[id], known ? "" : "  <- FAIL");
            failures += known ? 0 : 1;
        }
    }
    if (counts_data)
    {
        free(allocator_default(), counts_data, counts_size);
    }
    if (ids_data)
    {
        free(allocator_default(), ids_data, ids_size);
    }
    if (open_data)
    {
        free(allocator_default(), open_data, open_size);
    }
    _counter_free(gpu, &counter);
    graphics::destroy(gpu);
    log_info("visibility selftest: %s", failures == 0 ? "pass" : "FAIL");
    return failures == 0 ? 0 : 1;
}

// ---- the window ----------------------------------------------------------------------------------------------------

int main(int argument_count, char **arguments)
{
    _build_box();
    bool selftest = false;
    for (int argument_index = 1; argument_index < argument_count; argument_index++)
    {
        selftest = selftest || strcmp(arguments[argument_index], "--selftest") == 0;
    }
    if (!application::init({.no_gamepads = selftest}))
    {
        log_error("%s", error());
        return 1;
    }
    if (selftest)
    {
        int32_t result = _selftest();
        application::shutdown();
        return result;
    }
    application::window_t window = application::make_window({.title = "pyco base - visibility"});
    graphics::context_t gpu = graphics::create({.debug = true});
    if (!application::is_valid(window) || !graphics::is_valid(gpu) || !graphics::claim(gpu, window, {.depth_format = graphics::texture_format_t::depth32f}))
    {
        log_error("%s", error());
        return 1;
    }
    int32_t width = 0, height = 0;
    application::pixel_size(window, &width, &height);
    counter_t counter = {};
    graphics::shader_t scene_shader = graphics::make_shader(gpu, visibility_scene_shader::description());
    graphics::pipeline_description_t scene = {};
    scene.shader = scene_shader;
    scene.vertex_buffers[0].pitch = sizeof(vertex_t);
    scene.vertex_attributes[0] = {0, 0, graphics::vertex_format_t::float3, offsetof(vertex_t, x)};
    scene.vertex_attributes[1] = {1, 0, graphics::vertex_format_t::float3, offsetof(vertex_t, nx)};
    scene.cull = graphics::cull_t::back;
    scene.depth_test = true;
    scene.depth_write = true;
    scene.label = "scene"; // its formats unset: the window's pass decides them
    graphics::pipeline_t scene_pipeline = graphics::make_pipeline(gpu, scene);
    ui::context_t panel = ui::create({.graphics = gpu, .window = window, .no_inspector_shortcut = true});
    if (!_counter_make(gpu, &counter, (uint32_t)width, (uint32_t)height) || !handle_is_valid(scene_pipeline.handle) || !ui::is_valid(panel))
    {
        log_error("%s", error());
        return 1;
    }

    uint32_t counts[ID_COUNT] = {}; // the last counts brought back
    uint64_t counted_frame = 0;     // the frame they were drawn in
    bool counted = false;
    bool paused = false;
    float32_t time = 0.0f;
    graphics::read_request_t pending = {}; // one in flight at a time: asked in a frame, taken when the GPU is done
    uint64_t pending_frame = 0;

    while (application::poll())
    {
        if (application::key_pressed(window, application::key_t::escape))
        {
            application::request_quit();
        }
        if (!paused)
        {
            time += application::delta_time();
        }

        ui::builder_t frame_panel = ui::begin(panel);
        ui::begin_box(frame_panel, {.id = "readout", .gap = ui::points(4.0f), .padding = ui::edges(12.0f, 10.0f), .position = ui::position_t::absolute});
        uint32_t seen = 0;
        for (uint32_t index = 0; index < OBJECT_COUNT; index++)
        {
            seen += counts[index + 1] > 0 ? 1 : 0;
        }
        ui::text(frame_panel, counted ? ui::format(frame_panel, "%u of %u boxes seen (frame %llu)", seen, OBJECT_COUNT, (unsigned long long)counted_frame) : "counting...");
        for (uint32_t index = 0; index < OBJECT_COUNT; index++)
        {
            ui::text(frame_panel, ui::format(frame_panel, "box %u: %u texel(s)%s", index + 1, counts[index + 1], counts[index + 1] == 0 ? " - not seen" : ""));
        }
        ui::text(frame_panel, ui::format(frame_panel, "the wall: %u, nothing: %u", counts[WALL_ID], counts[0]));
        ui::checkbox(frame_panel, "paused", &paused);
        ui::end_box(frame_panel);
        ui::end(frame_panel);

        graphics::commands_t frame = graphics::begin_frame(gpu);
        if (!handle_is_valid(frame.handle))
        {
            continue;
        }
        if (graphics::begin_window(frame, window))
        {
            application::pixel_size(window, &width, &height);
            if ((uint32_t)width != counter.width || (uint32_t)height != counter.height)
            {
                _counter_targets(gpu, &counter, (uint32_t)width, (uint32_t)height);
            }
            _counter_record(frame, counter, time, false, true);
            if (!handle_is_valid(pending.handle))
            {
                pending = graphics::request_read(frame, counter.counts); // read when the GPU is done; the frame never waits
                pending_frame = application::frame_index();
            }

            graphics::pass_description_t pass = {};
            pass.color_targets[0].clear = color(0.05f, 0.06f, 0.08f);
            pass.depth.texture = graphics::swapchain_depth(frame);
            pass.label = "scene";
            graphics::begin_pass(frame, pass);
            graphics::apply_pipeline(frame, scene_pipeline);
            graphics::bindings_t bindings = {};
            bindings.vertex_buffers[0] = counter.vertices;
            bindings.index_buffer = counter.indices;
            graphics::apply_bindings(frame, bindings);
            matrix4_t view_projection = _view_projection((uint32_t)width, (uint32_t)height);
            for (uint32_t id = 1; id <= WALL_ID; id++)
            {
                matrix4_t model = id == WALL_ID ? _wall_model() : _box_model(id - 1, time, false);
                visibility_scene_shader::object uniforms = {};
                uniforms.model_view_projection = view_projection * model;
                uniforms.model = model;
                uniforms.base_color = id == WALL_ID ? vector4_t{0.45f, 0.45f, 0.5f, 1.0f} : _box_color(id - 1);
                uniforms.light_direction = vector3_normalize({-0.4f, 0.8f, -0.6f});
                graphics::apply_uniforms(frame, graphics::shader_stage_t::vertex, visibility_scene_shader::object_SLOT, &uniforms, sizeof(uniforms));
                graphics::apply_uniforms(frame, graphics::shader_stage_t::fragment, visibility_scene_shader::object_SLOT, &uniforms, sizeof(uniforms));
                graphics::draw_indexed(frame, 0, PYCO_COUNT_OF(BOX_INDICES));
            }
            graphics::end_pass(frame);
            ui::render(panel, frame); // its own depth-less pass over the backbuffer
            graphics::end_window(frame);
        }
        graphics::end_frame(frame);

        // the counts taken, once the frame that asked for them is done on the GPU
        if (handle_is_valid(pending.handle) && graphics::read_ready(gpu, pending))
        {
            void *data = nullptr;
            uint32_t size = 0;
            if (graphics::read_take(gpu, pending, allocator_default(), &data, &size) && size == sizeof(counts))
            {
                memcpy(counts, data, sizeof(counts));
                counted_frame = pending_frame;
                counted = true;
            }
            if (data)
            {
                free(allocator_default(), data, size);
            }
            graphics::destroy(gpu, pending); // taken (a no-op), or a take refused: not asked again
            pending = {};
        }
    }

    graphics::destroy(gpu, pending);
    ui::destroy(panel);
    graphics::destroy(gpu, scene_pipeline);
    graphics::destroy(gpu, scene_shader);
    _counter_free(gpu, &counter);
    graphics::destroy(gpu);
    application::destroy(window);
    application::shutdown();
    return 0;
}
