// textured - a texture created from CPU pixels, two samplers (nearest / linear), and
// a shader that uses texture_size(). Space toggles the sampler, G the texel grid.
//   --screenshot out.png [--frames N]   render N frames, save the backbuffer, quit
//
// On `application::poll()`, as each example of one feature is: its picture moves with the clock, so the loop
// turns every iteration in either form, and nobody resizes it to look at anything - which is the one thing
// `application::run` would add, a frame while its edge is dragged.

#include "pyco_base.h"
#include "textured_shader.h"
#include <stdlib.h>
#include <string.h>

using namespace pyco;

struct vertex_t
{
    float32_t x, y, u, v;
};

static const vertex_t QUAD[4] = {{-0.7f, -0.7f, 0, 1}, {0.7f, -0.7f, 1, 1}, {0.7f, 0.7f, 1, 0}, {-0.7f, 0.7f, 0, 0}};
static const uint16_t QUAD_INDICES[6] = {0, 1, 2, 0, 2, 3};

// 16x16 RGBA8 checkerboard with a red/green gradient - no asset files needed.
static void fill_checkerboard(uint8_t *pixels, uint32_t size)
{
    for (uint32_t y = 0; y < size; y++)
    {
        for (uint32_t x = 0; x < size; x++)
        {
            bool dark = ((x / 2) + (y / 2)) % 2 == 0;
            uint8_t *pixel = pixels + (y * size + x) * 4;
            pixel[0] = (uint8_t)(dark ? 40 : 60 + x * 12);
            pixel[1] = (uint8_t)(dark ? 40 : 60 + y * 12);
            pixel[2] = (uint8_t)(dark ? 60 : 200);
            pixel[3] = 255;
        }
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

    if (!application::init())
    {
        log_error("%s", error());
        return 1;
    }
    application::window_t window = application::make_window({.title = "pyco base - textured  (space: sampler, G: grid, Z: zoom out for mipmaps)"});
    graphics::context_t gpu = graphics::create({.debug = true});
    if (!application::is_valid(window) || !graphics::is_valid(gpu) || !graphics::claim(gpu, window, {}))
    {
        log_error("%s", error());
        return 1;
    }

    const uint32_t TEXTURE_SIZE = 16;
    uint8_t pixels[TEXTURE_SIZE * TEXTURE_SIZE * 4];
    fill_checkerboard(pixels, TEXTURE_SIZE);
    // Level 0 comes from the pixels; generate_mipmaps fills the other four (16 -> 8 -> 4 -> 2 -> 1),
    // which needs the texture to be a color target as well. Zoom out (Z) to see the
    // difference between the nearest sampler (no mipmaps: shimmering) and the trilinear one.
    graphics::texture_t texture = graphics::make_texture(gpu, {.width = TEXTURE_SIZE, .height = TEXTURE_SIZE, .usage = graphics::TEXTURE_USAGE_SAMPLED | graphics::TEXTURE_USAGE_COLOR_TARGET, .mipmap_levels = 5, .data = pixels, .data_size = sizeof(pixels), .label = "checkerboard"});
    if (!graphics::generate_mipmaps(gpu, texture))
    {
        log_warn("textured: %s", error());
    }
    graphics::sampler_t nearest = graphics::make_sampler(gpu, {.minification_filter = graphics::filter_t::nearest, .magnification_filter = graphics::filter_t::nearest, .wrap_u = graphics::wrap_t::clamp, .wrap_v = graphics::wrap_t::clamp, .label = "nearest"});
    graphics::sampler_t linear = graphics::make_sampler(gpu, {.mipmap_filter = graphics::filter_t::linear, .wrap_u = graphics::wrap_t::clamp, .wrap_v = graphics::wrap_t::clamp, .maximum_anisotropy = 8.0f, .label = "trilinear"});

    graphics::buffer_t vertex_buffer = graphics::make_buffer(gpu, {.usage = graphics::BUFFER_USAGE_VERTEX, .data = QUAD, .data_size = sizeof(QUAD)});
    graphics::buffer_t index_buffer = graphics::make_buffer(gpu, {.usage = graphics::BUFFER_USAGE_INDEX, .data = QUAD_INDICES, .data_size = sizeof(QUAD_INDICES)});
    graphics::shader_t shader = graphics::make_shader(gpu, textured_shader::description());
    graphics::pipeline_description_t pipeline_description = {};
    pipeline_description.shader = shader;
    pipeline_description.vertex_buffers[0].pitch = sizeof(vertex_t);
    pipeline_description.vertex_attributes[0] = {0, 0, graphics::vertex_format_t::float2, offsetof(vertex_t, x)};
    pipeline_description.vertex_attributes[1] = {1, 0, graphics::vertex_format_t::float2, offsetof(vertex_t, u)};
    pipeline_description.cull = graphics::cull_t::none;
    graphics::pipeline_t pipeline = graphics::make_pipeline(gpu, pipeline_description);
    if (!handle_is_valid(pipeline.handle) || !graphics::is_valid(gpu, texture))
    {
        log_error("%s", error());
        return 1;
    }

    bool use_nearest = true;
    bool show_grid = true;
    bool zoomed_out = false;
    while (application::poll())
    {
        if (application::key_pressed(window, application::key_t::escape))
        {
            application::request_quit();
        }
        if (application::key_pressed(window, application::key_t::space))
        {
            use_nearest = !use_nearest;
        }
        if (application::key_pressed(window, application::key_t::g))
        {
            show_grid = !show_grid;
        }
        if (application::key_pressed(window, application::key_t::z))
        {
            zoomed_out = !zoomed_out;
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
            int32_t width = 0, height = 0;
            application::pixel_size(window, &width, &height);
            textured_shader::uniforms uniforms = {};
            float32_t zoom = zoomed_out ? 0.12f : 1.0f; // small on screen: the 16x16 texture is minified and mipmaps kick in
            uniforms.scale = {(float32_t)height / (float32_t)width * zoom, zoom};
            uniforms.time = (float32_t)application::time();
            uniforms.show_grid = show_grid ? 1u : 0u;

            graphics::pass_description_t pass = {};
            pass.color_targets[0].clear = color(0.12f, 0.12f, 0.14f);
            graphics::begin_pass(frame, pass);
            graphics::apply_pipeline(frame, pipeline);
            graphics::bindings_t bindings = {};
            bindings.vertex_buffers[0] = vertex_buffer;
            bindings.index_buffer = index_buffer;
            bindings.fragment.textures[0] = texture;
            bindings.fragment.samplers[0] = use_nearest ? nearest : linear;
            graphics::apply_bindings(frame, bindings);
            graphics::apply_uniforms(frame, graphics::shader_stage_t::vertex, textured_shader::uniforms_SLOT, &uniforms, sizeof(uniforms));
            graphics::apply_uniforms(frame, graphics::shader_stage_t::fragment, textured_shader::uniforms_SLOT, &uniforms, sizeof(uniforms));
            graphics::draw_indexed(frame, 0, 6);
            graphics::end_pass(frame);
            graphics::end_window(frame);
        }
        graphics::end_frame(frame);
    }

    graphics::destroy(gpu, pipeline);
    graphics::destroy(gpu, shader);
    graphics::destroy(gpu, index_buffer);
    graphics::destroy(gpu, vertex_buffer);
    graphics::destroy(gpu, linear);
    graphics::destroy(gpu, nearest);
    graphics::destroy(gpu, texture);
    graphics::destroy(gpu);
    application::destroy(window);
    application::shutdown();
    return 0;
}
