// variants - one .psl compiled for every combination of its features (PALETTE with
// three values, GRID on or off: six programs) on a jobs context, then a pipeline per
// variant and a panel to switch between them. Keys: P cycles the palette, G toggles the
// grid, Escape quits. --screenshot out.png saves frame 10 and quits.
//
// On `application::poll()`, as each example of one feature is: its picture moves with the clock, so the loop
// turns every iteration in either form, and nobody resizes it to look at anything - which is the one thing
// `application::run` would add, a frame while its edge is dragged.

#include "pyco_base.h"
#include "pyco_shaders.h"
#include <stdio.h>

using namespace pyco;

struct frame_uniforms_t
{
    float32_t time;
    float32_t aspect;
    float32_t padding[2];
};

enum class feature_index_t : uint32_t
{
    palette = 0,
    grid,
};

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
                          .offset = {10.0f, 10.0f},
                          .style = {.fill = ui::solid(tokens.background_raised),
                                    .border = ui::solid(tokens.border),
                                    .border_width = ui::pixels(1.0f),
                                    .corner_radius = ui::corners(tokens.corner_radius_large)}});
}

static void _end_readout(ui::builder_t frame)
{
    ui::end_box(frame);
}

int main(int argument_count, char **arguments)
{
    const char *screenshot_path = argument_count >= 3 && strcmp(arguments[1], "--screenshot") == 0 ? arguments[2] : nullptr;
    if (!application::init())
    {
        log_error("%s", error());
        return 1;
    }
    application::window_t window = application::make_window({.title = "pyco base - variants  (P: palette, G: grid)", .width = 960, .height = 600});
    graphics::context_t gpu = graphics::create({.debug = true});
    if (!application::is_valid(window) || !graphics::is_valid(gpu) || !graphics::claim(gpu, window, {}))
    {
        log_error("%s", error());
        return 1;
    }
    ui::context_t panel = ui::create({.graphics = gpu, .window = window});
    jobs::context_t compute = jobs::create({.name = "compute"});

    // Compile the set: every combination, one job per variant.
    char *source = filesystem::read_text(allocator_temporary(), VARIANTS_SHADER_PATH);
    shaders::target_t target = shaders::target_t::msl;
    if (!source || !shaders::device_target(gpu, &target))
    {
        log_error("variants: %s", error());
        return 1;
    }
    shaders::feature_t features[2] = {{"PALETTE", 3}, {"GRID", 0}};
    shaders::variant_set_description_t description = {};
    description.program = {.source = source, .name = "variants.psl", .label = "variants"};
    description.features = features;
    description.feature_count = PYCO_COUNT_OF(features);
    float64_t started = now();
    shaders::variant_set_t set = shaders::compile_variants(target, description, compute);
    float64_t compile_milliseconds = (now() - started) * 1000.0;
    if (!set.ok)
    {
        log_error("variants: %s", set.messages);
        return 1;
    }
    log_info("variants: %u variant(s) compiled in %.1f ms on %u worker(s) + main", set.compiled_count, compile_milliseconds, jobs::worker_count(compute));

    // A shader and pipeline per variant; the programs are not needed after that.
    graphics::shader_t shaders_by_variant[6] = {};
    graphics::pipeline_t pipelines[6] = {};
    for (uint32_t index = 0; index < set.variant_count; index++)
    {
        shaders_by_variant[index] = shaders::make_shader(gpu, set.programs[index]);
        pipelines[index] = graphics::make_pipeline(gpu, {.shader = shaders_by_variant[index], .label = set.programs[index].label});
        if (!handle_is_valid(pipelines[index].handle))
        {
            log_error("variants: %s", error());
            return 1;
        }
    }
    shaders::free(&set);

    uint32_t values[2] = {1, 0}; // PALETTE = 1, GRID off
    while (application::poll())
    {
        if (application::key_pressed(window, application::key_t::escape))
        {
            application::request_quit();
        }
        if (application::chord_pressed(window, application::key_t::p) && !ui::wants_keyboard(panel)) // shortcuts, by their letters
        {
            values[(uint32_t)feature_index_t::palette] = (values[(uint32_t)feature_index_t::palette] + 1) % 3;
        }
        if (application::chord_pressed(window, application::key_t::g) && !ui::wants_keyboard(panel))
        {
            values[(uint32_t)feature_index_t::grid] ^= 1;
        }
        if (screenshot_path && application::frame_index() == 10)
        {
            graphics::screenshot(gpu, screenshot_path);
        }
        if (screenshot_path && application::frame_index() > 10)
        {
            application::request_quit();
        }

        ui::builder_t panel_frame = ui::begin(panel);
        _begin_readout(panel_frame, "variants");
        ui::text(panel_frame, ui::format(panel_frame, "%u variants compiled in %.1f ms", PYCO_COUNT_OF(pipelines), compile_milliseconds));
        static const char *PALETTES[] = {"0 grey", "1 warm", "2 cool"};
        ui::dropdown(panel_frame, "PALETTE", PALETTES, PYCO_COUNT_OF(PALETTES), &values[(uint32_t)feature_index_t::palette]);
        bool grid = values[(uint32_t)feature_index_t::grid] != 0;
        if (ui::checkbox(panel_frame, "GRID", &grid))
        {
            values[(uint32_t)feature_index_t::grid] = grid ? 1u : 0u;
        }
        uint32_t current = shaders::variant_index(features, PYCO_COUNT_OF(features), values);
        ui::text(panel_frame, ui::format(panel_frame, "variant %u of %u", current, PYCO_COUNT_OF(pipelines)));
        _end_readout(panel_frame);
        ui::end(panel_frame);

        graphics::commands_t frame = graphics::begin_frame(gpu);
        if (!handle_is_valid(frame.handle))
        {
            continue;
        }
        if (graphics::begin_window(frame, window))
        {
            int32_t width = 0, height = 0;
            application::pixel_size(window, &width, &height);
            frame_uniforms_t uniforms = {(float32_t)application::time(), height ? (float32_t)width / (float32_t)height : 1.0f, {0, 0}};
            graphics::pass_description_t pass = {};
            pass.color_targets[0].clear = color(0, 0, 0);
            graphics::begin_pass(frame, pass);
            graphics::apply_pipeline(frame, pipelines[current]);
            graphics::apply_uniforms(frame, graphics::shader_stage_t::fragment, 0, &uniforms, sizeof(uniforms));
            graphics::draw(frame, 0, 3);
            graphics::end_pass(frame);
            ui::render(panel, frame);
            graphics::end_window(frame);
        }
        graphics::end_frame(frame);
    }

    for (uint32_t index = 0; index < PYCO_COUNT_OF(pipelines); index++)
    {
        graphics::destroy(gpu, pipelines[index]);
        graphics::destroy(gpu, shaders_by_variant[index]);
    }
    jobs::destroy(compute);
    ui::destroy(panel);
    graphics::destroy(gpu);
    application::destroy(window);
    application::shutdown();
    return 0;
}
