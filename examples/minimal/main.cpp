// minimal - the smallest spinning cube: a window, a depth buffer, one shader, one
// uniform. No ui, no audio. Escape quits.
//
// On `application::poll()` on purpose: the smallest program, and a form the library keeps - a loop of the
// app's own, a frame each iteration, nothing said about pacing. The cube turns every frame, so the loop turns
// whatever form it is in.

#include "pyco_base.h"
#include "minimal_shader.h"

using namespace pyco;

struct vertex_t
{
    float32_t x, y, z;
    float32_t r, g, b;
};

static const vertex_t VERTICES[8] = {
    {-0.5f, -0.5f, -0.5f, 0, 0, 0},
    {0.5f, -0.5f, -0.5f, 1, 0, 0},
    {0.5f, 0.5f, -0.5f, 1, 1, 0},
    {-0.5f, 0.5f, -0.5f, 0, 1, 0},
    {-0.5f, -0.5f, 0.5f, 0, 0, 1},
    {0.5f, -0.5f, 0.5f, 1, 0, 1},
    {0.5f, 0.5f, 0.5f, 1, 1, 1},
    {-0.5f, 0.5f, 0.5f, 0, 1, 1},
};
static const uint16_t INDICES[36] = {0, 1, 2, 0, 2, 3, 4, 6, 5, 4, 7, 6, 0, 4, 5, 0, 5, 1, 3, 2, 6, 3, 6, 7, 0, 3, 7, 0, 7, 4, 1, 5, 6, 1, 6, 2};

int main(int, char **)
{
    if (!application::init())
    {
        log_error("%s", error());
        return 1;
    }
    application::window_t window = application::make_window({.title = "pyco base - minimal"});
    graphics::context_t gpu = graphics::create({.debug = true});
    if (!application::is_valid(window) || !graphics::is_valid(gpu) || !graphics::claim(gpu, window, {.depth_format = graphics::texture_format_t::depth32f}))
    {
        log_error("%s", error());
        return 1;
    }

    graphics::buffer_t vertex_buffer = graphics::make_buffer(gpu, {.usage = graphics::BUFFER_USAGE_VERTEX, .data = VERTICES, .data_size = sizeof(VERTICES)});
    graphics::buffer_t index_buffer = graphics::make_buffer(gpu, {.usage = graphics::BUFFER_USAGE_INDEX, .data = INDICES, .data_size = sizeof(INDICES)});
    graphics::shader_t shader = graphics::make_shader(gpu, minimal_shader::description());

    graphics::pipeline_description_t pipeline_description = {};
    pipeline_description.shader = shader;
    pipeline_description.vertex_buffers[0].pitch = sizeof(vertex_t);
    pipeline_description.vertex_attributes[0] = {0, 0, graphics::vertex_format_t::float3, offsetof(vertex_t, x)};
    pipeline_description.vertex_attributes[1] = {1, 0, graphics::vertex_format_t::float3, offsetof(vertex_t, r)};
    pipeline_description.depth_test = true;
    pipeline_description.depth_write = true;
    graphics::pipeline_t pipeline = graphics::make_pipeline(gpu, pipeline_description);

    float32_t angle = 0.0f;
    while (application::poll())
    {
        if (application::key_pressed(window, application::key_t::escape))
        {
            application::request_quit();
        }
        angle += application::delta_time();

        graphics::commands_t frame = graphics::begin_frame(gpu);
        if (!handle_is_valid(frame.handle))
        {
            continue;
        }
        if (graphics::begin_window(frame, window))
        {
            int32_t width = 0, height = 0;
            application::pixel_size(window, &width, &height);
            matrix4_t projection = matrix4_perspective(radians(60.0f), (float32_t)width / (float32_t)height, 0.1f, 100.0f);
            matrix4_t view = matrix4_look_at({0.0f, 1.5f, -3.0f}, {0.0f, 0.0f, 0.0f}, {0.0f, 1.0f, 0.0f});
            matrix4_t model = matrix4_rotate_y(angle) * matrix4_rotate_x(angle * 0.7f);
            minimal_shader::uniforms uniforms = {projection * view * model};

            graphics::pass_description_t pass = {};
            pass.color_targets[0].clear = color(0.1f, 0.1f, 0.12f);
            pass.depth.texture = graphics::swapchain_depth(frame);
            graphics::begin_pass(frame, pass);
            graphics::apply_pipeline(frame, pipeline);
            graphics::bindings_t bindings = {};
            bindings.vertex_buffers[0] = vertex_buffer;
            bindings.index_buffer = index_buffer;
            graphics::apply_bindings(frame, bindings);
            graphics::apply_uniforms(frame, graphics::shader_stage_t::vertex, minimal_shader::uniforms_SLOT, &uniforms, sizeof(uniforms));
            graphics::draw_indexed(frame, 0, PYCO_COUNT_OF(INDICES));
            graphics::end_pass(frame);
            graphics::end_window(frame);
        }
        graphics::end_frame(frame);
    }

    graphics::destroy(gpu, pipeline);
    graphics::destroy(gpu, shader);
    graphics::destroy(gpu, index_buffer);
    graphics::destroy(gpu, vertex_buffer);
    graphics::destroy(gpu);
    application::destroy(window);
    application::shutdown();
    return 0;
}
