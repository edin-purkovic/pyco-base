// compute - a GPU-driven particle fountain: a compute pass integrates the particles in a
// storage buffer, compacts the live ones into a list with atomics and writes the vertex
// count of an indirect draw; the render pass draws that command, pulling vertices from
// the buffers without a vertex buffer. Additive blending, no depth.
//   --screenshot out.png [--frames N]   also reads the draw arguments back and logs how many particles were drawn
//
// On `application::poll()`, as each example of one feature is: its picture moves with the clock, so the loop
// turns every iteration in either form, and nobody resizes it to look at anything - which is the one thing
// `application::run` would add, a frame while its edge is dragged.

#include "pyco_base.h"
#include "compute_particles_shader.h"
#include <stdlib.h>
#include <string.h>

using namespace pyco;

constexpr uint32_t PARTICLE_COUNT = 16384;

int main(int argument_count, char **arguments)
{
    const char *screenshot_path = nullptr;
    uint64_t screenshot_frame = 300;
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
    application::window_t window = application::make_window({.title = "pyco base - compute particles"});
    graphics::context_t gpu = graphics::create({.debug = true});
    if (!application::is_valid(window) || !graphics::is_valid(gpu) || !graphics::claim(gpu, window, {}))
    {
        log_error("%s", error());
        return 1;
    }

    // Particles start invisible (alpha 0) with staggered lifetimes, so they expire one
    // after another over the first seconds and the compute shader respawns them into a
    // continuous fountain.
    compute_particles_shader::particle_t *initial = allocate_array<compute_particles_shader::particle_t>(allocator_default(), PARTICLE_COUNT);
    for (uint32_t particle_index = 0; particle_index < PARTICLE_COUNT; particle_index++)
    {
        initial[particle_index] = {};
        initial[particle_index].position = {0.0f, 0.0f, 0.0f, 0.0f};
        initial[particle_index].velocity = {0.0f, 0.0f, 0.0f, 4.0f * (float32_t)particle_index / (float32_t)PARTICLE_COUNT};
    }
    graphics::buffer_t particles = graphics::make_buffer(gpu, {
                                                                  .usage = graphics::BUFFER_USAGE_STORAGE | graphics::BUFFER_USAGE_STORAGE_WRITE,
                                                                  .data = initial,
                                                                  .data_size = PARTICLE_COUNT * sizeof(compute_particles_shader::particle_t),
                                                                  .label = "particles",
                                                              });
    free(allocator_default(), initial);
    // the compaction output: indices of the live particles, and the indirect draw the compute shader fills
    graphics::buffer_t live = graphics::make_buffer(gpu, {.usage = graphics::BUFFER_USAGE_STORAGE | graphics::BUFFER_USAGE_STORAGE_WRITE, .size = PARTICLE_COUNT * sizeof(uint32_t), .label = "live"});
    graphics::buffer_t draw_arguments = graphics::make_buffer(gpu, {.usage = graphics::BUFFER_USAGE_INDIRECT | graphics::BUFFER_USAGE_STORAGE | graphics::BUFFER_USAGE_STORAGE_WRITE, .size = sizeof(graphics::indirect_draw_t), .label = "draw arguments"});

    graphics::compute_pipeline_t simulate = graphics::make_compute_pipeline(gpu, compute_particles_shader::compute_description());
    graphics::shader_t shader = graphics::make_shader(gpu, compute_particles_shader::description());
    graphics::pipeline_description_t pipeline_description = {};
    pipeline_description.shader = shader;
    pipeline_description.cull = graphics::cull_t::none;
    pipeline_description.blend[0].enabled = true; // premultiplied additive
    pipeline_description.blend[0].source_color = graphics::blend_factor_t::one;
    pipeline_description.blend[0].destination_color = graphics::blend_factor_t::one;
    pipeline_description.blend[0].source_alpha = graphics::blend_factor_t::one;
    pipeline_description.blend[0].destination_alpha = graphics::blend_factor_t::one;
    graphics::pipeline_t pipeline = graphics::make_pipeline(gpu, pipeline_description);
    if (!handle_is_valid(simulate.handle) || !handle_is_valid(pipeline.handle) || !graphics::is_valid(gpu, particles) || !graphics::is_valid(gpu, live) || !graphics::is_valid(gpu, draw_arguments))
    {
        log_error("%s", error());
        return 1;
    }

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
            // the draw arguments are the compute shader's live count, six vertices per particle
            void *data = nullptr;
            uint32_t size = 0;
            if (graphics::read_buffer(gpu, draw_arguments, allocator_temporary(), &data, &size) && size == sizeof(graphics::indirect_draw_t))
            {
                log_info("compute: %u of %u particles drawn last frame", ((const graphics::indirect_draw_t *)data)->vertex_count / 6, PARTICLE_COUNT);
            }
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
            float32_t time = (float32_t)application::time();
            matrix4_t projection = matrix4_perspective(radians(50.0f), (float32_t)width / (float32_t)height, 0.1f, 100.0f);
            matrix4_t view = matrix4_look_at({sinf(time * 0.3f) * 9.0f, 4.0f, cosf(time * 0.3f) * 9.0f}, {0.0f, 2.2f, 0.0f}, {0.0f, 1.0f, 0.0f});
            compute_particles_shader::simulation uniforms = {};
            uniforms.view_projection = projection * view;
            uniforms.delta_time = application::delta_time() < 0.05f ? application::delta_time() : 0.05f;
            uniforms.time = time;
            uniforms.particle_count = PARTICLE_COUNT;
            uniforms.size = 0.02f;

            // ---- reset the indirect draw, then compute: integrate + compact ----------------
            const graphics::indirect_draw_t empty_draw = {0, 1, 0, 0}; // vertex_count grows by 6 per live particle
            graphics::update(gpu, draw_arguments, &empty_draw, sizeof(empty_draw));
            graphics::compute_pass_description_t compute_pass = {};
            compute_pass.readwrite_buffers[0].buffer = particles;
            compute_pass.readwrite_buffers[1].buffer = live;
            compute_pass.readwrite_buffers[2].buffer = draw_arguments;
            compute_pass.label = "simulate";
            graphics::begin_compute_pass(frame, compute_pass);
            graphics::apply_compute_pipeline(frame, simulate);
            graphics::apply_uniforms(frame, graphics::shader_stage_t::compute, compute_particles_shader::simulation_SLOT, &uniforms, sizeof(uniforms));
            graphics::dispatch(frame, (PARTICLE_COUNT + 63) / 64);
            graphics::end_compute_pass(frame);

            // ---- render pass: the GPU decided how much to draw ------------------------------
            graphics::pass_description_t pass = {};
            pass.color_targets[0].clear = color(0.02f, 0.02f, 0.05f);
            graphics::begin_pass(frame, pass);
            graphics::apply_pipeline(frame, pipeline);
            graphics::bindings_t bindings = {};
            bindings.vertex.storage_buffers[0] = particles;
            bindings.vertex.storage_buffers[1] = live;
            graphics::apply_bindings(frame, bindings);
            graphics::apply_uniforms(frame, graphics::shader_stage_t::vertex, compute_particles_shader::simulation_SLOT, &uniforms, sizeof(uniforms));
            graphics::draw_indirect(frame, draw_arguments);
            graphics::end_pass(frame);
            graphics::end_window(frame);
        }
        graphics::end_frame(frame);
    }

    graphics::destroy(gpu, pipeline);
    graphics::destroy(gpu, shader);
    graphics::destroy(gpu, simulate);
    graphics::destroy(gpu, draw_arguments);
    graphics::destroy(gpu, live);
    graphics::destroy(gpu, particles);
    graphics::destroy(gpu);
    application::destroy(window);
    application::shutdown();
    return 0;
}
