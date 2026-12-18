// texture_types - three cubes textured by a 2D array (layers cycle over time), a cube map
// (sampled by the surface normal) and a 3D texture (the depth plane sweeps over time).
// All three are filled from CPU pixels in one make_texture call each, with mipmaps
// generated for the array. Escape quits.
//   --screenshot out.png [--frames N]
//
// On `application::poll()`, as each example of one feature is: its picture moves with the clock, so the loop
// turns every iteration in either form, and nobody resizes it to look at anything - which is the one thing
// `application::run` would add, a frame while its edge is dragged.

#include "pyco_base.h"
#include "texture_types_shader.h"
#include <stdlib.h>
#include <string.h>

using namespace pyco;

struct vertex_t
{
    float32_t x, y, z;
    float32_t nx, ny, nz;
    float32_t u, v;
};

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
            CUBE[face * 4 + corner] = {position.x, position.y, position.z, normal.x, normal.y, normal.z, u + 0.5f, 0.5f - v};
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

constexpr uint32_t SIZE = 16; // every texture is 16 x 16 (x 4 layers / faces / planes)

// 2D array: four layers, each a checkerboard in its own hue
static void fill_layers(uint8_t *pixels)
{
    const uint8_t HUES[4][3] = {{230, 80, 80}, {80, 230, 120}, {90, 130, 240}, {240, 210, 70}};
    for (uint32_t layer = 0; layer < 4; layer++)
    {
        for (uint32_t y = 0; y < SIZE; y++)
        {
            for (uint32_t x = 0; x < SIZE; x++)
            {
                uint8_t *pixel = pixels + ((layer * SIZE + y) * SIZE + x) * 4;
                bool dark = ((x / 4) + (y / 4)) & 1;
                for (uint32_t channel = 0; channel < 3; channel++)
                {
                    pixel[channel] = (uint8_t)(HUES[layer][channel] * (dark ? 0.55f : 1.0f));
                }
                pixel[3] = 255;
            }
        }
    }
}

// cube: six flat faces (+x -x +y -y +z -z) with a bright rim so the edges read
static void fill_faces(uint8_t *pixels)
{
    const uint8_t COLORS[6][3] = {{220, 60, 60}, {120, 30, 30}, {60, 220, 60}, {30, 120, 30}, {60, 60, 220}, {30, 30, 120}};
    for (uint32_t face = 0; face < 6; face++)
    {
        for (uint32_t y = 0; y < SIZE; y++)
        {
            for (uint32_t x = 0; x < SIZE; x++)
            {
                uint8_t *pixel = pixels + ((face * SIZE + y) * SIZE + x) * 4;
                bool rim = x == 0 || y == 0 || x == SIZE - 1 || y == SIZE - 1;
                for (uint32_t channel = 0; channel < 3; channel++)
                {
                    pixel[channel] = rim ? 250 : COLORS[face][channel];
                }
                pixel[3] = 255;
            }
        }
    }
}

// 3D: a color ramp along depth with a sphere of a different color in the middle
static void fill_volume(uint8_t *pixels)
{
    for (uint32_t z = 0; z < 4; z++)
    {
        for (uint32_t y = 0; y < SIZE; y++)
        {
            for (uint32_t x = 0; x < SIZE; x++)
            {
                uint8_t *pixel = pixels + ((z * SIZE + y) * SIZE + x) * 4;
                float32_t dx = (x + 0.5f) / SIZE - 0.5f, dy = (y + 0.5f) / SIZE - 0.5f, dz = (z + 0.5f) / 4.0f - 0.5f;
                bool inside = dx * dx + dy * dy + dz * dz < 0.12f;
                pixel[0] = inside ? 255 : (uint8_t)(40 + 50 * z);
                pixel[1] = inside ? 230 : (uint8_t)(200 - 40 * z);
                pixel[2] = inside ? 40 : (uint8_t)(60 + 60 * z);
                pixel[3] = 255;
            }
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
    build_cube();

    if (!application::init())
    {
        log_error("%s", error());
        return 1;
    }
    application::window_t window = application::make_window({.title = "pyco base - texture types: 2D array, cube map, 3D"});
    graphics::context_t gpu = graphics::create({.debug = true});
    if (!application::is_valid(window) || !graphics::is_valid(gpu) || !graphics::claim(gpu, window, {.depth_format = graphics::texture_format_t::depth32f, .sample_count = 4}))
    {
        log_error("%s", error());
        return 1;
    }

    uint8_t *pixels = allocate_array<uint8_t>(allocator_default(), 6 * SIZE * SIZE * 4);
    fill_layers(pixels);
    graphics::texture_t atlas = graphics::make_texture(gpu, {.width = SIZE, .height = SIZE, .type = graphics::texture_type_t::two_d_array, .layers = 4, .usage = graphics::TEXTURE_USAGE_SAMPLED | graphics::TEXTURE_USAGE_COLOR_TARGET, .mipmap_levels = 5, .data = pixels, .data_size = 4 * SIZE * SIZE * 4, .label = "atlas"});
    graphics::generate_mipmaps(gpu, atlas); // every layer
    fill_faces(pixels);
    graphics::texture_t sky = graphics::make_texture(gpu, {.width = SIZE, .height = SIZE, .type = graphics::texture_type_t::cube, .data = pixels, .data_size = 6 * SIZE * SIZE * 4, .label = "sky"});
    fill_volume(pixels);
    graphics::texture_t volume = graphics::make_texture(gpu, {.width = SIZE, .height = SIZE, .type = graphics::texture_type_t::three_d, .layers = 4, .data = pixels, .data_size = 4 * SIZE * SIZE * 4, .label = "volume"});
    free(allocator_default(), pixels);
    graphics::sampler_t trilinear = graphics::make_sampler(gpu, {.mipmap_filter = graphics::filter_t::linear, .wrap_u = graphics::wrap_t::clamp, .wrap_v = graphics::wrap_t::clamp, .wrap_w = graphics::wrap_t::clamp, .label = "trilinear"});

    graphics::buffer_t vertex_buffer = graphics::make_buffer(gpu, {.usage = graphics::BUFFER_USAGE_VERTEX, .data = CUBE, .data_size = sizeof(CUBE)});
    graphics::buffer_t index_buffer = graphics::make_buffer(gpu, {.usage = graphics::BUFFER_USAGE_INDEX, .data = CUBE_INDICES, .data_size = sizeof(CUBE_INDICES)});
    graphics::shader_t shader = graphics::make_shader(gpu, texture_types_shader::description());
    graphics::pipeline_description_t pipeline_description = {};
    pipeline_description.shader = shader;
    pipeline_description.vertex_buffers[0].pitch = sizeof(vertex_t);
    pipeline_description.vertex_attributes[0] = {0, 0, graphics::vertex_format_t::float3, offsetof(vertex_t, x)};
    pipeline_description.vertex_attributes[1] = {1, 0, graphics::vertex_format_t::float3, offsetof(vertex_t, nx)};
    pipeline_description.vertex_attributes[2] = {2, 0, graphics::vertex_format_t::float2, offsetof(vertex_t, u)};
    pipeline_description.cull = graphics::cull_t::back;
    pipeline_description.depth_test = true;
    pipeline_description.depth_write = true; // sample count follows the window (4x)
    graphics::pipeline_t pipeline = graphics::make_pipeline(gpu, pipeline_description);
    if (!handle_is_valid(pipeline.handle) || !graphics::is_valid(gpu, atlas) || !graphics::is_valid(gpu, sky) || !graphics::is_valid(gpu, volume))
    {
        log_error("%s", error());
        return 1;
    }
    graphics::texture_info_t info = {};
    graphics::texture_info(gpu, atlas, &info);
    log_info("texture_types: atlas %ux%u, %u layers, %u levels; cube and volume alongside", info.width, info.height, info.layers, info.mipmap_levels);

    while (application::poll())
    {
        if (application::key_pressed(window, application::key_t::escape))
        {
            application::request_quit();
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
            matrix4_t view = matrix4_look_at({0.0f, 1.6f, -4.2f}, {0.0f, 0.0f, 0.0f}, {0.0f, 1.0f, 0.0f});
            matrix4_t projection = matrix4_perspective(radians(50.0f), (float32_t)width / (float32_t)height, 0.1f, 50.0f);

            graphics::pass_description_t pass = {};
            pass.color_targets[0].clear = color(0.08f, 0.08f, 0.1f);
            pass.depth.texture = graphics::swapchain_depth(frame);
            pass.label = "cubes";
            graphics::begin_pass(frame, pass);
            graphics::apply_pipeline(frame, pipeline);
            graphics::bindings_t bindings = {};
            bindings.vertex_buffers[0] = vertex_buffer;
            bindings.index_buffer = index_buffer;
            bindings.fragment.textures[0] = atlas;
            bindings.fragment.samplers[0] = trilinear;
            bindings.fragment.textures[1] = sky;
            bindings.fragment.samplers[1] = trilinear;
            bindings.fragment.textures[2] = volume;
            bindings.fragment.samplers[2] = trilinear;
            graphics::apply_bindings(frame, bindings);
            for (uint32_t mode = 0; mode < 3; mode++)
            {
                matrix4_t model = matrix4_translate({(float32_t)mode * 1.6f - 1.6f, 0.0f, 0.0f}) * matrix4_rotate_y(time * 0.5f + mode) * matrix4_rotate_x(time * 0.3f);
                texture_types_shader::view uniforms = {};
                uniforms.model_view_projection = projection * view * model;
                uniforms.model = model;
                uniforms.layer = fmodf(time * 0.7f, 4.0f);
                uniforms.slice = 0.5f + 0.5f * sinf(time * 0.8f);
                uniforms.mode = mode;
                graphics::apply_uniforms(frame, graphics::shader_stage_t::vertex, texture_types_shader::view_SLOT, &uniforms, sizeof(uniforms));
                graphics::apply_uniforms(frame, graphics::shader_stage_t::fragment, texture_types_shader::view_SLOT, &uniforms, sizeof(uniforms));
                graphics::draw_indexed(frame, 0, PYCO_COUNT_OF(CUBE_INDICES));
            }
            graphics::end_pass(frame);
            graphics::end_window(frame);
        }
        graphics::end_frame(frame);
    }

    graphics::destroy(gpu, pipeline);
    graphics::destroy(gpu, shader);
    graphics::destroy(gpu, index_buffer);
    graphics::destroy(gpu, vertex_buffer);
    graphics::destroy(gpu, trilinear);
    graphics::destroy(gpu, volume);
    graphics::destroy(gpu, sky);
    graphics::destroy(gpu, atlas);
    graphics::destroy(gpu);
    application::destroy(window);
    application::shutdown();
    return 0;
}
