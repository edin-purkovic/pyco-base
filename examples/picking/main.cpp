// picking - GPU picking with an integer render target. A 5x5 grid of cubes is drawn
// twice: lit into the backbuffer, and as uint object IDs into an r32u texture. Clicking
// asks for the ID under the cursor without waiting (graphics::request_read, recorded into
// the frame right after the ID pass) and takes it when the GPU is done, and a
// full-screen pass load()s the ID buffer as texture2d_t<uint4> to outline the picked
// cube. The centre cube is picked automatically on the first frame.
//   --screenshot out.png [--frames N]   render N frames, save the backbuffer, quit
//
// On `application::poll()`, as each example of one feature is: its picture moves with the clock, so the loop
// turns every iteration in either form, and nobody resizes it to look at anything - which is the one thing
// `application::run` would add, a frame while its edge is dragged.

#include "pyco_base.h"
#include "picking_scene_shader.h"
#include "picking_id_shader.h"
#include "picking_outline_shader.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

using namespace pyco;

struct vertex_t
{
    float32_t x, y, z;
    float32_t nx, ny, nz;
};

// 24 vertices so every face has its own normal
static vertex_t CUBE[24];
static uint16_t CUBE_INDICES[36];

static void build_cube()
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
            CUBE[face * 4 + corner] = {position.x, position.y, position.z, normal.x, normal.y, normal.z};
        }
        uint16_t base = (uint16_t)(face * 4);
        uint16_t *index = CUBE_INDICES + face * 6;
        index[0] = base;
        index[1] = base + 1;
        index[2] = base + 2;
        index[3] = base;
        index[4] = base + 2;
        index[5] = base + 3;
    }
}

constexpr uint32_t GRID = 5;
constexpr uint32_t CUBE_COUNT = GRID * GRID; // ids 1..25; 0 = nothing

// Where cube `index` sits this frame. Both passes go through this: the ID pass and the
// scene pass must place every cube identically or the picked ID names the wrong cube.
static matrix4_t cube_model(uint32_t cube_index, float32_t time)
{
    uint32_t column = cube_index % GRID;
    uint32_t row = cube_index / GRID;
    float32_t x = ((float32_t)column - (float32_t)(GRID - 1) * 0.5f) * 1.7f;
    float32_t z = ((float32_t)row - (float32_t)(GRID - 1) * 0.5f) * 1.7f;
    return matrix4_translate({x, 0.0f, z}) * matrix4_rotate_y(time * 0.4f + (float32_t)cube_index * 0.35f);
}

// A saturated color per id, spread around the hue circle.
static vector4_t id_color(uint32_t id)
{
    float32_t hue = (float32_t)(id - 1) / (float32_t)CUBE_COUNT * 6.0f;
    float32_t sector = hue - (float32_t)(int32_t)hue;
    float32_t r = 0.2f, g = 0.2f, b = 0.2f;
    switch ((int32_t)hue)
    {
    case 0:
        r = 0.9f;
        g = 0.2f + 0.7f * sector;
        break;
    case 1:
        r = 0.9f - 0.7f * sector;
        g = 0.9f;
        break;
    case 2:
        g = 0.9f;
        b = 0.2f + 0.7f * sector;
        break;
    case 3:
        g = 0.9f - 0.7f * sector;
        b = 0.9f;
        break;
    case 4:
        r = 0.2f + 0.7f * sector;
        b = 0.9f;
        break;
    default:
        r = 0.9f;
        b = 0.9f - 0.7f * sector;
        break;
    }
    return {r, g, b, 1.0f};
}

int main(int argument_count, char **arguments)
{
    const char *screenshot_path = nullptr;
    uint64_t screenshot_frame = 10;
    for (int argument_index = 1; argument_index + 1 < argument_count; argument_index++)
    {
        if (strcmp(arguments[argument_index], "--screenshot") == 0)
        {
            screenshot_path = arguments[++argument_index];
        }
        else if (strcmp(arguments[argument_index], "--frames") == 0)
        {
            screenshot_frame = (uint64_t)atoi(arguments[++argument_index]);
        }
    }
    build_cube();

    if (!application::init())
    {
        log_error("%s", error());
        return 1;
    }
    application::window_t window = application::make_window({.title = "pyco base - picking  (click a cube)"});
    graphics::context_t gpu = graphics::create({.debug = true});
    if (!application::is_valid(window) || !graphics::is_valid(gpu) || !graphics::claim(gpu, window, {.depth_format = graphics::texture_format_t::depth32f}))
    {
        log_error("%s", error());
        return 1;
    }
    if (!graphics::texture_format_supported(gpu, graphics::texture_format_t::r32u, graphics::TEXTURE_USAGE_COLOR_TARGET | graphics::TEXTURE_USAGE_SAMPLED))
    {
        log_error("picking: r32u is not a color target on this device");
        return 1;
    }

    // ---- the ID buffer: an r32u texture and a matching depth texture at the window's
    // pixel size, recreated when the window is resized
    int32_t target_width = 0, target_height = 0;
    application::pixel_size(window, &target_width, &target_height);
    graphics::texture_t id_target = graphics::make_texture(gpu, {.width = (uint32_t)target_width, .height = (uint32_t)target_height, .format = graphics::texture_format_t::r32u, .usage = graphics::TEXTURE_USAGE_COLOR_TARGET | graphics::TEXTURE_USAGE_SAMPLED, .label = "id buffer"});
    graphics::texture_t id_depth = graphics::make_texture(gpu, {.width = (uint32_t)target_width, .height = (uint32_t)target_height, .format = graphics::texture_format_t::depth32f, .usage = graphics::TEXTURE_USAGE_DEPTH_TARGET, .label = "id depth"});

    graphics::buffer_t vertex_buffer = graphics::make_buffer(gpu, {.usage = graphics::BUFFER_USAGE_VERTEX, .data = CUBE, .data_size = sizeof(CUBE)});
    graphics::buffer_t index_buffer = graphics::make_buffer(gpu, {.usage = graphics::BUFFER_USAGE_INDEX, .data = CUBE_INDICES, .data_size = sizeof(CUBE_INDICES)});

    graphics::shader_t scene_shader = graphics::make_shader(gpu, picking_scene_shader::description());
    graphics::pipeline_description_t scene_pipeline_description = {};
    scene_pipeline_description.shader = scene_shader;
    scene_pipeline_description.vertex_buffers[0].pitch = sizeof(vertex_t);
    scene_pipeline_description.vertex_attributes[0] = {0, 0, graphics::vertex_format_t::float3, offsetof(vertex_t, x)};
    scene_pipeline_description.vertex_attributes[1] = {1, 0, graphics::vertex_format_t::float3, offsetof(vertex_t, nx)};
    scene_pipeline_description.cull = graphics::cull_t::back;
    scene_pipeline_description.depth_test = true;
    scene_pipeline_description.depth_write = true;
    scene_pipeline_description.label = "scene";
    graphics::pipeline_t scene_pipeline = graphics::make_pipeline(gpu, scene_pipeline_description);

    graphics::shader_t id_shader = graphics::make_shader(gpu, picking_id_shader::description());
    graphics::pipeline_description_t id_pipeline_description = scene_pipeline_description;
    id_pipeline_description.shader = id_shader;
    id_pipeline_description.color_target_formats[0] = graphics::texture_format_t::r32u; // no blending here - integer targets refuse it
    id_pipeline_description.depth_format = graphics::texture_format_t::depth32f;
    id_pipeline_description.label = "ids";
    graphics::pipeline_t id_pipeline = graphics::make_pipeline(gpu, id_pipeline_description);

    graphics::shader_t outline_shader = graphics::make_shader(gpu, picking_outline_shader::description());
    graphics::pipeline_description_t outline_pipeline_description = {};
    outline_pipeline_description.shader = outline_shader; // no vertex buffers: the shader builds a triangle from vertex_id
    outline_pipeline_description.cull = graphics::cull_t::none;
    outline_pipeline_description.label = "outline";
    graphics::pipeline_t outline_pipeline = graphics::make_pipeline(gpu, outline_pipeline_description);
    if (!handle_is_valid(scene_pipeline.handle) || !handle_is_valid(id_pipeline.handle) || !handle_is_valid(outline_pipeline.handle) || !graphics::is_valid(gpu, id_target))
    {
        log_error("%s", error());
        return 1;
    }

    uint32_t picked_id = 0;
    bool pick_pending = false;
    bool initial_pick_done = false;
    int32_t pick_x = 0, pick_y = 0;
    graphics::read_request_t pick = {}; // the ID asked, collected when ready; a new click replaces one not yet in

    while (application::poll())
    {
        if (application::key_pressed(window, application::key_t::escape))
        {
            application::request_quit();
        }
        if (application::mouse_pressed(window, application::mouse_button_t::left))
        {
            // the window API speaks points, the ID buffer is pixels
            vector2_t mouse = application::mouse_position(window);
            float32_t density = application::pixel_density(window);
            pick_x = (int32_t)(mouse.x * density);
            pick_y = (int32_t)(mouse.y * density);
            pick_pending = true;
        }
        if (screenshot_path && application::frame_index() == screenshot_frame)
        {
            graphics::screenshot(gpu, screenshot_path);
        }
        if (screenshot_path && application::frame_index() > screenshot_frame)
        {
            application::request_quit();
        }

        graphics::commands_t frame = graphics::begin_frame(gpu);
        if (!handle_is_valid(frame.handle))
        {
            continue;
        }
        if (graphics::begin_window(frame, window))
        {
            float32_t time = (float32_t)application::time();

            int32_t width = 0, height = 0;
            application::pixel_size(window, &width, &height);
            if (width != target_width || height != target_height)
            {
                graphics::destroy(gpu, id_target);
                graphics::destroy(gpu, id_depth);
                target_width = width;
                target_height = height;
                id_target = graphics::make_texture(gpu, {.width = (uint32_t)width, .height = (uint32_t)height, .format = graphics::texture_format_t::r32u, .usage = graphics::TEXTURE_USAGE_COLOR_TARGET | graphics::TEXTURE_USAGE_SAMPLED, .label = "id buffer"});
                id_depth = graphics::make_texture(gpu, {.width = (uint32_t)width, .height = (uint32_t)height, .format = graphics::texture_format_t::depth32f, .usage = graphics::TEXTURE_USAGE_DEPTH_TARGET, .label = "id depth"});
            }

            matrix4_t view = matrix4_look_at({0.0f, 7.0f, -9.0f}, {0.0f, 0.0f, 0.0f}, {0.0f, 1.0f, 0.0f});
            matrix4_t projection = matrix4_perspective(radians(50.0f), (float32_t)width / (float32_t)height, 0.1f, 100.0f);
            matrix4_t view_projection = projection * view;
            vector3_t light_direction = vector3_normalize({-0.4f, 1.0f, -0.6f});

            graphics::bindings_t cube_bindings = {};
            cube_bindings.vertex_buffers[0] = vertex_buffer;
            cube_bindings.index_buffer = index_buffer;

            // ---- pass 1: object IDs into the r32u buffer (cleared to 0 = nothing) ----
            graphics::pass_description_t id_pass = {};
            id_pass.color_targets[0].texture = id_target;
            id_pass.depth.texture = id_depth;
            id_pass.depth.discard = true;
            id_pass.label = "ids";
            graphics::begin_pass(frame, id_pass);
            graphics::apply_pipeline(frame, id_pipeline);
            graphics::apply_bindings(frame, cube_bindings);
            for (uint32_t cube_index = 0; cube_index < CUBE_COUNT; cube_index++)
            {
                picking_id_shader::object id_uniforms = {};
                id_uniforms.model_view_projection = view_projection * cube_model(cube_index, time);
                id_uniforms.object_id = cube_index + 1;
                graphics::apply_uniforms(frame, graphics::shader_stage_t::vertex, picking_id_shader::object_SLOT, &id_uniforms, sizeof(id_uniforms));
                graphics::apply_uniforms(frame, graphics::shader_stage_t::fragment, picking_id_shader::object_SLOT, &id_uniforms, sizeof(id_uniforms));
                graphics::draw_indexed(frame, 0, PYCO_COUNT_OF(CUBE_INDICES));
            }
            graphics::end_pass(frame);

            // ---- the pick asked: one texel of the ID buffer, recorded into this frame right after the pass that wrote
            // it, read when the GPU is done - a frame or two later, and the frame never waits for it. The centre cube
            // is asked on the first frame.
            if (!initial_pick_done)
            {
                initial_pick_done = true;
                pick_x = target_width / 2;
                pick_y = target_height / 2;
                pick_pending = true;
            }
            if (pick_pending)
            {
                pick_pending = false;
                if (pick_x >= 0 && pick_x < target_width && pick_y >= 0 && pick_y < target_height)
                {
                    graphics::destroy(gpu, pick); // the latest click wins
                    // one texel, not the whole buffer: the region is what makes picking cheap
                    pick = graphics::request_read(frame, id_target, {.x = (uint32_t)pick_x, .y = (uint32_t)pick_y, .width = 1, .height = 1});
                }
            }

            // ---- pass 2: the lit scene onto the backbuffer ---------------------------
            graphics::pass_description_t scene_pass = {};
            scene_pass.color_targets[0].clear = color(0.06f, 0.07f, 0.09f);
            scene_pass.depth.texture = graphics::swapchain_depth(frame);
            scene_pass.label = "scene";
            graphics::begin_pass(frame, scene_pass);
            graphics::apply_pipeline(frame, scene_pipeline);
            graphics::apply_bindings(frame, cube_bindings);
            for (uint32_t cube_index = 0; cube_index < CUBE_COUNT; cube_index++)
            {
                matrix4_t model = cube_model(cube_index, time);
                picking_scene_shader::object scene_uniforms = {};
                scene_uniforms.model_view_projection = view_projection * model;
                scene_uniforms.model = model;
                scene_uniforms.base_color = id_color(cube_index + 1);
                scene_uniforms.light_direction = light_direction;
                scene_uniforms.highlight = picked_id == cube_index + 1 ? 1.0f : 0.0f;
                graphics::apply_uniforms(frame, graphics::shader_stage_t::vertex, picking_scene_shader::object_SLOT, &scene_uniforms, sizeof(scene_uniforms));
                graphics::apply_uniforms(frame, graphics::shader_stage_t::fragment, picking_scene_shader::object_SLOT, &scene_uniforms, sizeof(scene_uniforms));
                graphics::draw_indexed(frame, 0, PYCO_COUNT_OF(CUBE_INDICES));
            }
            graphics::end_pass(frame);

            // ---- pass 3: the selection outline, read from the ID buffer with load() --
            if (picked_id != 0)
            {
                picking_outline_shader::outline outline_uniforms = {};
                outline_uniforms.picked_id = picked_id;
                graphics::pass_description_t outline_pass = {};
                outline_pass.color_targets[0].load = graphics::load_action_t::load; // over the finished scene
                outline_pass.label = "outline";
                graphics::begin_pass(frame, outline_pass);
                graphics::apply_pipeline(frame, outline_pipeline);
                graphics::bindings_t outline_bindings = {};
                outline_bindings.fragment.textures[0] = id_target; // load() only: the pair's sampler stays unset and defaults
                graphics::apply_bindings(frame, outline_bindings);
                graphics::apply_uniforms(frame, graphics::shader_stage_t::fragment, picking_outline_shader::outline_SLOT, &outline_uniforms, sizeof(outline_uniforms));
                graphics::draw(frame, 0, 3);
                graphics::end_pass(frame);
            }
            graphics::end_window(frame);
        }
        graphics::end_frame(frame);

        // ---- the pick collected: the ID, once the frame that asked for it is done on the GPU
        if (handle_is_valid(pick.handle) && graphics::read_ready(gpu, pick))
        {
            void *data = nullptr;
            uint32_t size = 0;
            if (graphics::read_take(gpu, pick, allocator_default(), &data, &size) && size == sizeof(uint32_t))
            {
                picked_id = *(const uint32_t *)data;
                free(allocator_default(), data, size);
                char title[128];
                if (picked_id != 0)
                {
                    snprintf(title, sizeof(title), "pyco base - picking  (cube %u)", picked_id);
                    log_info("picking: cube %u at (%d, %d)", picked_id, pick_x, pick_y);
                }
                else
                {
                    snprintf(title, sizeof(title), "pyco base - picking  (click a cube)");
                    log_info("picking: nothing at (%d, %d)", pick_x, pick_y);
                }
                application::set_title(window, title);
            }
            graphics::destroy(gpu, pick); // taken (a no-op), or a take refused: not asked again
            pick = {};
        }
    }

    graphics::destroy(gpu, pick);
    graphics::destroy(gpu, outline_pipeline);
    graphics::destroy(gpu, outline_shader);
    graphics::destroy(gpu, id_pipeline);
    graphics::destroy(gpu, id_shader);
    graphics::destroy(gpu, scene_pipeline);
    graphics::destroy(gpu, scene_shader);
    graphics::destroy(gpu, index_buffer);
    graphics::destroy(gpu, vertex_buffer);
    graphics::destroy(gpu, id_depth);
    graphics::destroy(gpu, id_target);
    graphics::destroy(gpu);
    application::destroy(window);
    application::shutdown();
    return 0;
}
