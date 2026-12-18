// render_target - render a scene into an offscreen 4x multisample texture (with its own
// depth buffer, recreated on resize) that is resolved into a plain texture at the end of
// the pass, then draw that texture to the screen through a post-processing shader.
// Space toggles the wobble.
//   --screenshot out.png [--frames N]
//
// On `application::poll()`, as each example of one feature is: its picture moves with the clock, so the loop
// turns every iteration in either form, and nobody resizes it to look at anything - which is the one thing
// `application::run` would add, a frame while its edge is dragged.

#include "pyco_base.h"
#include "render_target_scene_shader.h"
#include "render_target_screen_shader.h"
#include <stdlib.h>
#include <string.h>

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
    application::window_t window = application::make_window({.title = "pyco base - render target  (space: wobble)"});
    graphics::context_t gpu = graphics::create({.debug = true});
    if (!application::is_valid(window) || !graphics::is_valid(gpu) || !graphics::claim(gpu, window, {}))
    {
        log_error("%s", error());
        return 1;
    }

    // ---- offscreen target: a color texture and a matching depth texture at the window's
    // pixel size, recreated when the window is resized
    int32_t target_width = 0, target_height = 0;
    application::pixel_size(window, &target_width, &target_height);
    const uint32_t SAMPLES = graphics::sample_count_supported(gpu, graphics::texture_format_t::rgba8, 4) ? 4 : 1;
    graphics::texture_t scene_multisample = graphics::make_texture(gpu, {.width = (uint32_t)target_width, .height = (uint32_t)target_height, .format = graphics::texture_format_t::rgba8, .usage = graphics::TEXTURE_USAGE_COLOR_TARGET, .sample_count = SAMPLES, .label = "scene 4x"});
    graphics::texture_t scene_color = graphics::make_texture(gpu, {.width = (uint32_t)target_width, .height = (uint32_t)target_height, .format = graphics::texture_format_t::rgba8, .usage = graphics::TEXTURE_USAGE_COLOR_TARGET | graphics::TEXTURE_USAGE_SAMPLED, .label = "scene color"});
    graphics::texture_t scene_depth = graphics::make_texture(gpu, {.width = (uint32_t)target_width, .height = (uint32_t)target_height, .format = graphics::texture_format_t::depth32f, .usage = graphics::TEXTURE_USAGE_DEPTH_TARGET, .sample_count = SAMPLES, .label = "scene depth"});
    graphics::sampler_t scene_sampler = graphics::make_sampler(gpu, {.wrap_u = graphics::wrap_t::clamp, .wrap_v = graphics::wrap_t::clamp});

    graphics::buffer_t vertex_buffer = graphics::make_buffer(gpu, {.usage = graphics::BUFFER_USAGE_VERTEX, .data = CUBE, .data_size = sizeof(CUBE)});
    graphics::buffer_t index_buffer = graphics::make_buffer(gpu, {.usage = graphics::BUFFER_USAGE_INDEX, .data = CUBE_INDICES, .data_size = sizeof(CUBE_INDICES)});

    graphics::shader_t scene_shader = graphics::make_shader(gpu, render_target_scene_shader::description());
    graphics::pipeline_description_t scene_pipeline_description = {};
    scene_pipeline_description.shader = scene_shader;
    scene_pipeline_description.vertex_buffers[0].pitch = sizeof(vertex_t);
    scene_pipeline_description.vertex_attributes[0] = {0, 0, graphics::vertex_format_t::float3, offsetof(vertex_t, x)};
    scene_pipeline_description.vertex_attributes[1] = {1, 0, graphics::vertex_format_t::float3, offsetof(vertex_t, nx)};
    scene_pipeline_description.cull = graphics::cull_t::back;
    scene_pipeline_description.depth_test = true;
    scene_pipeline_description.depth_write = true;
    scene_pipeline_description.color_target_formats[0] = graphics::texture_format_t::rgba8; // must match scene_multisample
    scene_pipeline_description.depth_format = graphics::texture_format_t::depth32f;
    scene_pipeline_description.sample_count = SAMPLES;
    graphics::pipeline_t scene_pipeline = graphics::make_pipeline(gpu, scene_pipeline_description);

    graphics::shader_t screen_shader = graphics::make_shader(gpu, render_target_screen_shader::description());
    graphics::pipeline_description_t screen_pipeline_description = {};
    screen_pipeline_description.shader = screen_shader; // no vertex buffers: the shader builds a triangle from vertex_id
    screen_pipeline_description.cull = graphics::cull_t::none;
    graphics::pipeline_t screen_pipeline = graphics::make_pipeline(gpu, screen_pipeline_description);
    if (!handle_is_valid(scene_pipeline.handle) || !handle_is_valid(screen_pipeline.handle) || !graphics::is_valid(gpu, scene_depth))
    {
        log_error("%s", error());
        return 1;
    }

    bool wobble = true;
    while (application::poll())
    {
        if (application::key_pressed(window, application::key_t::escape))
        {
            application::request_quit();
        }
        if (application::key_pressed(window, application::key_t::space))
        {
            wobble = !wobble;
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
                // uploads / creation are fine inside a frame, just not inside a pass
                graphics::destroy(gpu, scene_multisample);
                graphics::destroy(gpu, scene_color);
                graphics::destroy(gpu, scene_depth);
                target_width = width;
                target_height = height;
                scene_multisample = graphics::make_texture(gpu, {.width = (uint32_t)width, .height = (uint32_t)height, .format = graphics::texture_format_t::rgba8, .usage = graphics::TEXTURE_USAGE_COLOR_TARGET, .sample_count = SAMPLES, .label = "scene 4x"});
                scene_color = graphics::make_texture(gpu, {.width = (uint32_t)width, .height = (uint32_t)height, .format = graphics::texture_format_t::rgba8, .usage = graphics::TEXTURE_USAGE_COLOR_TARGET | graphics::TEXTURE_USAGE_SAMPLED, .label = "scene color"});
                scene_depth = graphics::make_texture(gpu, {.width = (uint32_t)width, .height = (uint32_t)height, .format = graphics::texture_format_t::depth32f, .usage = graphics::TEXTURE_USAGE_DEPTH_TARGET, .sample_count = SAMPLES, .label = "scene depth"});
            }

            // ---- pass 1: the scene into the offscreen texture ------------------------
            matrix4_t model = matrix4_rotate_y(time) * matrix4_rotate_x(time * 0.6f);
            matrix4_t view = matrix4_look_at({0.0f, 1.2f, -2.8f}, {0.0f, 0.0f, 0.0f}, {0.0f, 1.0f, 0.0f});
            matrix4_t projection = matrix4_perspective(radians(55.0f), (float32_t)width / (float32_t)height, 0.1f, 50.0f);
            render_target_scene_shader::scene scene_uniforms = {};
            scene_uniforms.model_view_projection = projection * view * model;
            scene_uniforms.model = model;
            scene_uniforms.light_direction = vector3_normalize({-0.4f, 1.0f, -0.6f});
            scene_uniforms.time = time;

            graphics::pass_description_t scene_pass = {};
            scene_pass.color_targets[0].texture = scene_multisample;
            scene_pass.color_targets[0].clear = color(0.05f, 0.05f, 0.1f);
            scene_pass.color_targets[0].resolve = scene_color; // the multisample result is resolved here at end_pass
            scene_pass.color_targets[0].discard = true;        // and the multisample texture itself is not kept
            scene_pass.depth.texture = scene_depth;
            scene_pass.depth.discard = true;
            scene_pass.label = "scene";
            graphics::begin_pass(frame, scene_pass);
            graphics::apply_pipeline(frame, scene_pipeline);
            graphics::bindings_t scene_bindings = {};
            scene_bindings.vertex_buffers[0] = vertex_buffer;
            scene_bindings.index_buffer = index_buffer;
            graphics::apply_bindings(frame, scene_bindings);
            graphics::apply_uniforms(frame, graphics::shader_stage_t::vertex, render_target_scene_shader::scene_SLOT, &scene_uniforms, sizeof(scene_uniforms));
            graphics::apply_uniforms(frame, graphics::shader_stage_t::fragment, render_target_scene_shader::scene_SLOT, &scene_uniforms, sizeof(scene_uniforms));
            graphics::draw_indexed(frame, 0, PYCO_COUNT_OF(CUBE_INDICES));
            graphics::end_pass(frame);

            // ---- pass 2: the texture onto the backbuffer through the post shader --------
            render_target_screen_shader::post post_uniforms = {};
            post_uniforms.time = time;
            post_uniforms.strength = wobble ? 1.0f : 0.0f;
            graphics::pass_description_t screen_pass = {};
            screen_pass.color_targets[0].clear = color(0.0f, 0.0f, 0.0f);
            screen_pass.label = "screen";
            graphics::begin_pass(frame, screen_pass);
            graphics::apply_pipeline(frame, screen_pipeline);
            graphics::bindings_t screen_bindings = {};
            screen_bindings.fragment.textures[0] = scene_color;
            screen_bindings.fragment.samplers[0] = scene_sampler;
            graphics::apply_bindings(frame, screen_bindings);
            graphics::apply_uniforms(frame, graphics::shader_stage_t::fragment, render_target_screen_shader::post_SLOT, &post_uniforms, sizeof(post_uniforms));
            graphics::draw(frame, 0, 3);
            graphics::end_pass(frame);
            graphics::end_window(frame);
        }
        graphics::end_frame(frame);
    }

    graphics::destroy(gpu, screen_pipeline);
    graphics::destroy(gpu, screen_shader);
    graphics::destroy(gpu, scene_pipeline);
    graphics::destroy(gpu, scene_shader);
    graphics::destroy(gpu, index_buffer);
    graphics::destroy(gpu, vertex_buffer);
    graphics::destroy(gpu, scene_sampler);
    graphics::destroy(gpu, scene_depth);
    graphics::destroy(gpu, scene_color);
    graphics::destroy(gpu, scene_multisample);
    graphics::destroy(gpu);
    application::destroy(window);
    application::shutdown();
    return 0;
}
