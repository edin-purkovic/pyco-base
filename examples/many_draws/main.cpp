// many_draws - per-draw records: a field of cubes, each with its own transform and color,
// from one graphics::append per frame. Every cube is one draw_indexed naming its record
// with first_instance (the shader's @record_index), or with --instanced a single draw of
// N instances whose records follow each other. No push per object, one upload per frame.
//
//   many_draws --count N            cubes (default 10000)
//   many_draws --instanced          one instanced draw instead of one draw per cube
//   many_draws --screenshot out.png --frames 30
//   many_draws --close-after N      quit after N frames (exit 0)
//   many_draws --track-memory       every context on the tracking allocator; exit 1 on leaks
//
// On `application::poll()`, as each example of one feature is: its picture moves with the clock, so the loop
// turns every iteration in either form, and nobody resizes it to look at anything - which is the one thing
// `application::run` would add, a frame while its edge is dragged.

#include "pyco_base.h"
#include "many_draws_shader.h"
#include <stdlib.h>
#include <string.h>
#include <math.h>

using namespace pyco;

struct vertex_t
{
    float32_t x, y, z;
    float32_t nx, ny, nz;
};

// one normal per face
static const vertex_t VERTICES[24] = {
    {-0.5f, -0.5f, -0.5f, 0, 0, -1}, {0.5f, -0.5f, -0.5f, 0, 0, -1}, {0.5f, 0.5f, -0.5f, 0, 0, -1}, {-0.5f, 0.5f, -0.5f, 0, 0, -1}, // -z
    {-0.5f, -0.5f, 0.5f, 0, 0, 1},
    {0.5f, -0.5f, 0.5f, 0, 0, 1},
    {0.5f, 0.5f, 0.5f, 0, 0, 1},
    {-0.5f, 0.5f, 0.5f, 0, 0, 1}, // +z
    {-0.5f, -0.5f, -0.5f, 0, -1, 0},
    {0.5f, -0.5f, -0.5f, 0, -1, 0},
    {0.5f, -0.5f, 0.5f, 0, -1, 0},
    {-0.5f, -0.5f, 0.5f, 0, -1, 0}, // -y
    {-0.5f, 0.5f, -0.5f, 0, 1, 0},
    {0.5f, 0.5f, -0.5f, 0, 1, 0},
    {0.5f, 0.5f, 0.5f, 0, 1, 0},
    {-0.5f, 0.5f, 0.5f, 0, 1, 0}, // +y
    {-0.5f, -0.5f, -0.5f, -1, 0, 0},
    {-0.5f, 0.5f, -0.5f, -1, 0, 0},
    {-0.5f, 0.5f, 0.5f, -1, 0, 0},
    {-0.5f, -0.5f, 0.5f, -1, 0, 0}, // -x
    {0.5f, -0.5f, -0.5f, 1, 0, 0},
    {0.5f, 0.5f, -0.5f, 1, 0, 0},
    {0.5f, 0.5f, 0.5f, 1, 0, 0},
    {0.5f, -0.5f, 0.5f, 1, 0, 0}, // +x
};

int main(int argument_count, char **arguments)
{
    uint32_t count = 10000;
    bool instanced = false;
    const char *screenshot_path = nullptr;
    uint64_t screenshot_frame = 10;
    uint64_t close_after_frame = 0;
    bool track_memory = false;
    for (int argument_index = 1; argument_index < argument_count; argument_index++)
    {
        if (strcmp(arguments[argument_index], "--count") == 0 && argument_index + 1 < argument_count)
        {
            count = (uint32_t)atoi(arguments[++argument_index]);
        }
        else if (strcmp(arguments[argument_index], "--instanced") == 0)
        {
            instanced = true;
        }
        else if (strcmp(arguments[argument_index], "--screenshot") == 0 && argument_index + 1 < argument_count)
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
        else if (strcmp(arguments[argument_index], "--track-memory") == 0)
        {
            track_memory = true;
        }
    }
    if (count == 0)
    {
        count = 1;
    }

    tracking_allocator_t tracking = {};
    allocator_t tracking_adapter = {};
    allocator_t *allocator = nullptr;
    if (track_memory)
    {
        tracking_init(&tracking);
        tracking_adapter = tracking_allocator(&tracking);
        allocator = &tracking_adapter;
        tracking_set_scope(&tracking, "application");
    }
    if (!application::init({.allocator = allocator}))
    {
        log_error("%s", error());
        return 1;
    }
    application::window_t window = application::make_window({.title = "pyco base - many_draws", .width = 1280, .height = 720});
    if (track_memory)
    {
        tracking_set_scope(&tracking, "graphics");
    }
    graphics::context_t gpu = graphics::create({.debug = true, .allocator = allocator});
    if (!application::is_valid(window) || !graphics::is_valid(gpu) || !graphics::claim(gpu, window, {.depth_format = graphics::texture_format_t::depth32f}))
    {
        log_error("%s", error());
        return 1;
    }

    uint16_t indices[36];
    for (uint16_t face = 0; face < 6; face++)
    {
        uint16_t base = (uint16_t)(face * 4);
        uint16_t face_indices[6] = {base, (uint16_t)(base + 1), (uint16_t)(base + 2), base, (uint16_t)(base + 2), (uint16_t)(base + 3)};
        memcpy(indices + face * 6, face_indices, sizeof(face_indices));
    }
    graphics::buffer_t vertex_buffer = graphics::make_buffer(gpu, {.usage = graphics::BUFFER_USAGE_VERTEX, .data = VERTICES, .data_size = sizeof(VERTICES), .label = "cube vertices"});
    graphics::buffer_t index_buffer = graphics::make_buffer(gpu, {.usage = graphics::BUFFER_USAGE_INDEX, .data = indices, .data_size = sizeof(indices), .label = "cube indices"});
    graphics::shader_t shader = graphics::make_shader(gpu, many_draws_shader::description()); // description().vertex.record_index: the shader reads @record_index
    graphics::records_t records = graphics::make_records(gpu, {.stride = sizeof(many_draws_shader::record_t), .capacity = count, .label = "cube records"});

    graphics::pipeline_description_t pipeline_description = {};
    pipeline_description.shader = shader;
    pipeline_description.vertex_buffers[0].pitch = sizeof(vertex_t);
    pipeline_description.vertex_attributes[0] = {0, 0, graphics::vertex_format_t::float3, offsetof(vertex_t, x)};
    pipeline_description.vertex_attributes[1] = {1, 0, graphics::vertex_format_t::float3, offsetof(vertex_t, nx)};
    pipeline_description.depth_test = true;
    pipeline_description.depth_write = true;
    pipeline_description.label = "cubes";
    graphics::pipeline_t pipeline = graphics::make_pipeline(gpu, pipeline_description); // adds the record index attribute
    if (!graphics::is_valid(gpu, vertex_buffer) || !graphics::is_valid(gpu, index_buffer) || !handle_is_valid(shader.handle) || !graphics::is_valid(gpu, records) || !handle_is_valid(pipeline.handle))
    {
        log_error("%s", error());
        return 1;
    }
    log_info("many_draws: %u cubes, %s, %u bytes of records appended per frame", count, instanced ? "one instanced draw" : "one draw each", (uint32_t)(count * sizeof(many_draws_shader::record_t)));

    uint32_t side = (uint32_t)ceilf(sqrtf((float32_t)count));
    float32_t time = 0.0f;
    float64_t title_timer = 0.0; // fps in the title, averaged over half-second windows
    uint64_t title_frames = 0;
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
        if (application::key_pressed(window, application::key_t::space))
        {
            instanced = !instanced;
            log_info("many_draws: %s", instanced ? "one instanced draw" : "one draw each");
        }
        if (close_after_frame && application::frame_index() == close_after_frame)
        {
            application::request_quit();
        }
        float32_t delta_time = application::delta_time();
        time += delta_time;
        title_timer += delta_time;
        title_frames++;
        if (title_timer > 0.5)
        {
            float64_t average = title_timer / (float64_t)title_frames; // seconds per frame over the window
            application::set_title(window, string_format(allocator_temporary(), "pyco base - many_draws  |  %u cubes, %s  |  %.2f ms / %.0f fps", count, instanced ? "one instanced draw" : "one draw each", average * 1000.0, average > 0.0 ? 1.0 / average : 0.0));
            title_timer = 0.0;
            title_frames = 0;
        }

        // this frame's records: every cube's transform and color, appended in one go (between frames is fine too)
        many_draws_shader::record_t *cubes = allocate_array<many_draws_shader::record_t>(allocator_temporary(), count);
        for (uint32_t cube_index = 0; cube_index < count; cube_index++)
        {
            float32_t x = ((float32_t)(cube_index % side) - (float32_t)side * 0.5f) * 1.5f;
            float32_t z = ((float32_t)(cube_index / side) - (float32_t)side * 0.5f) * 1.5f;
            float32_t y = sinf(time * 1.5f + x * 0.15f + z * 0.1f) * 0.5f;
            cubes[cube_index].model = matrix4_translate({x, y, z}) * matrix4_rotate_y(time + (float32_t)cube_index * 0.01f);
            float32_t hue = (float32_t)cube_index * 0.01f;
            cubes[cube_index].color = {0.55f + 0.45f * sinf(hue), 0.55f + 0.45f * sinf(hue + 2.1f), 0.55f + 0.45f * sinf(hue + 4.2f), 1.0f};
        }
        uint32_t first = graphics::append(gpu, records, cubes, count * sizeof(many_draws_shader::record_t));

        graphics::commands_t frame = graphics::begin_frame(gpu);
        if (!handle_is_valid(frame.handle))
        {
            continue;
        }
        if (graphics::begin_window(frame, window))
        {
            int32_t width = 0, height = 0;
            application::pixel_size(window, &width, &height);
            float32_t extent = (float32_t)side * 0.75f;
            matrix4_t projection = matrix4_perspective(radians(50.0f), (float32_t)width / (float32_t)height, 0.5f, extent * 6.0f + 50.0f);
            matrix4_t view = matrix4_look_at({0.0f, extent * 0.9f + 4.0f, -extent * 1.9f - 6.0f}, {0.0f, 0.0f, 0.0f}, {0.0f, 1.0f, 0.0f});
            many_draws_shader::scene scene = {};
            scene.view_projection = projection * view;
            scene.light_direction = {0.4f, 1.0f, -0.6f};
            scene.ambient = 0.25f;

            graphics::pass_description_t pass = {};
            pass.color_targets[0].clear = color(0.1f, 0.11f, 0.13f);
            pass.depth.texture = graphics::swapchain_depth(frame);
            graphics::begin_pass(frame, pass); // the records go up here, before the pass
            graphics::apply_pipeline(frame, pipeline);
            graphics::bindings_t bindings = {};
            bindings.vertex_buffers[0] = vertex_buffer;
            bindings.index_buffer = index_buffer;
            bindings.vertex.storage_buffers[0] = graphics::records_buffer(gpu, records);
            graphics::apply_bindings(frame, bindings);
            graphics::apply_uniforms(frame, graphics::shader_stage_t::vertex, many_draws_shader::scene_SLOT, &scene, sizeof(scene));
            graphics::apply_uniforms(frame, graphics::shader_stage_t::fragment, many_draws_shader::scene_SLOT, &scene, sizeof(scene));
            if (instanced)
            {
                graphics::draw_indexed(frame, 0, 36, 0, count, first);
            }
            else
            {
                for (uint32_t cube_index = 0; cube_index < count; cube_index++)
                {
                    graphics::draw_indexed(frame, 0, 36, 0, 1, first + cube_index);
                }
            }
            graphics::end_pass(frame);
            graphics::end_window(frame);
        }
        if (screenshot_path && application::frame_index() == screenshot_frame)
        {
            graphics::screenshot(gpu, screenshot_path);
        }
        graphics::end_frame(frame);
        if (screenshot_path && application::frame_index() > screenshot_frame)
        {
            application::request_quit();
        }
    }

    graphics::destroy(gpu, pipeline);
    graphics::destroy(gpu, records);
    graphics::destroy(gpu, shader);
    graphics::destroy(gpu, index_buffer);
    graphics::destroy(gpu, vertex_buffer);
    graphics::destroy(gpu);
    application::destroy(window);
    application::shutdown();
    int exit_code = 0;
    if (track_memory)
    {
        tracking_stats_t stats = tracking_stats(&tracking);
        tracking_report(&tracking, stats.live_count ? log_level_t::error : log_level_t::info);
        exit_code = stats.live_count || stats.canary_failures ? 1 : 0;
        tracking_free(&tracking);
    }
    return exit_code;
}
