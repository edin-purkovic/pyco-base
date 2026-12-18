// ui - the ui core on pyco base: create / begin / end, then either render(panel, frame) inside
// the gpu frame or present(panel) through the software backend, wants_mouse / wants_keyboard
// to keep app input and UI input apart, the themes, the built-in fonts, and the inspector.
// The scene is a clear color the panel controls.
//
// The plot is the smallest example of an app drawing its own primitive: a box with a fixed
// size, and a polyline into that element's own render buffer in its local space. Nothing about
// it is a component - it is `element_render` plus `add_stroke`, which is the whole of what a
// component has.
//
//   ui                                          the gpu backend: the core drawn inside the frame
//   ui --software                               no graphics context at all: the shapes rasteriser presents the window
//   ui [--software] --screenshot out.png [--frames N]   save the window after N frames (default 10) and quit
//   ui --theme default|dark|light|one_dark|tiniri_dark|tiniri_light
//   ui --font inter|jetbrains_mono|karla
//   ui --inspect                                the core's inspector over the panel
//
// The only example that also builds with PYCO_GRAPHICS=OFF (PYCO_NO_GRAPHICS): then
// there is no gpu path and the software backend is the whole story.
//
// The loop is application::run: the frame is a function pyco base calls, so the window is redrawn
// while its edge is dragged - through either backend. And it is at rest until there is a reason to
// draw, at every level: a frame comes for input, and for what the core animates while it moves.

#include "pyco_base.h"
#include <string.h>
#include <stdlib.h>

using namespace pyco;

constexpr float32_t PLOT_HEIGHT = 60.0f; // points, as imgui's PlotLines was given
constexpr float32_t PLOT_INSET = 4.0f;
constexpr uint32_t MAXIMUM_PLOT_POINTS = 64;

constexpr float32_t FIELD_WIDTH = 260.0f; // points: the panel is a fit column, so its fields say their own width

// A line plot, and the smallest thing an app draws for itself: a box of a known size with a
// polyline recorded into that element's own render buffer. The buffer's space is the element's
// own, so the points are computed against the size the box was given and nothing has to read
// back a solved rectangle. This is `element_render` plus `add_stroke` - exactly what a
// component has, and nothing more.
static void _plot(ui::builder_t frame, const float32_t *values, uint32_t count)
{
    const ui::theme_t &tokens = ui::theme(frame);
    ui::element_t element = ui::box(frame, {.id = "plot",
                                            .width = ui::fixed(FIELD_WIDTH),
                                            .height = ui::fixed(PLOT_HEIGHT),
                                            .style = {.fill = ui::solid(tokens.background_recessed), .corner_radius = ui::corners(tokens.corner_radius)}});
    if (count < 2)
    {
        return;
    }
    vector2_t points[MAXIMUM_PLOT_POINTS];
    count = minimum(count, (uint32_t)PYCO_COUNT_OF(points));
    for (uint32_t index = 0; index < count; index++)
    {
        float32_t fraction = (float32_t)index / (float32_t)(count - 1);
        points[index] = {PLOT_INSET + fraction * (FIELD_WIDTH - 2.0f * PLOT_INSET), PLOT_HEIGHT - PLOT_INSET - values[index] * (PLOT_HEIGHT - 2.0f * PLOT_INSET)};
    }
    ui::add_stroke(ui::element_render(frame, element), points, count, {.width = ui::points(1.5f), .paint = ui::solid(tokens.accent)});
}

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
                          .offset = {20.0f, 20.0f},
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

static const char *THEME_NAMES[] = {"default", "dark", "light", "one_dark", "tiniri_dark", "tiniri_light"};
static const char *FONT_NAMES[] = {"inter", "jetbrains_mono", "karla"};

struct app_t
{
    application::window_t window;
    ui::context_t panel;
#if !defined(PYCO_NO_GRAPHICS)
    graphics::context_t gpu; // invalid with --software: the ui context presents the window itself
#endif
    const char *screenshot_path;
    uint64_t screenshot_frame;
    ui::theme_preset_t theme;

    color_t clear_color;
    int32_t clicks_on_scene;
    char text[128];
    float32_t values[8];
};

// One frame. application::run calls it after every iteration of the loop - and, while the OS
// holds the loop for a resize, on every tick the OS grants.
static void frame(void *user_data)
{
    app_t *app = (app_t *)user_data;
    application::window_t window = app->window;
    ui::context_t panel = app->panel;

    // app-level input only when the UI does not want it
    if (application::key_pressed(window, application::key_t::escape) && !ui::wants_keyboard(panel))
    {
        application::request_quit();
    }
    if (application::mouse_pressed(window, application::mouse_button_t::left) && !ui::wants_mouse(panel))
    {
        app->clicks_on_scene++;
    }

    // Controls go here. The builder is the tree under construction and every call takes it -
    // there is no current context anywhere.
    ui::builder_t panel_frame = ui::begin(panel);
    _begin_readout(panel_frame, "pyco base ui");
    ui::text(panel_frame, ui::format(panel_frame, "%s backend", ui::backend(panel) == ui::backend_t::gpu ? "gpu" : "software"));
    ui::text(panel_frame, ui::format(panel_frame, "%.2f ms since the frame before", application::delta_time() * 1000.0f)); // a program at rest draws only when there is a reason, so a rate would say nothing
    ui::text(panel_frame, ui::format(panel_frame, "ui wants mouse: %s, keyboard: %s", ui::wants_mouse(panel) ? "yes" : "no", ui::wants_keyboard(panel) ? "yes" : "no"));
    ui::text(panel_frame, ui::format(panel_frame, "clicks that reached the scene: %d", app->clicks_on_scene));
    ui::color_field(panel_frame, "clear color", &app->clear_color, {.width = FIELD_WIDTH});
    ui::text_field(panel_frame, "text", app->text, sizeof(app->text), {.width = FIELD_WIDTH});
    _plot(panel_frame, app->values, PYCO_COUNT_OF(app->values));
    if (ui::button(panel_frame, "shuffle plot"))
    {
        for (uint32_t value_index = 0; value_index < PYCO_COUNT_OF(app->values); value_index++)
        {
            app->values[value_index] = (float32_t)((application::frame_index() * (value_index + 7) * 2654435761u) % 1000) / 1000.0f;
        }
    }
    uint32_t theme_index = (uint32_t)app->theme;
    if (ui::dropdown(panel_frame, "theme", THEME_NAMES, PYCO_COUNT_OF(THEME_NAMES), &theme_index, FIELD_WIDTH))
    {
        app->theme = (ui::theme_preset_t)theme_index;
        ui::set_theme(panel, app->theme); // takes effect at the next begin: a frame reads one theme
    }
    _section(panel_frame, "fonts");
    for (uint32_t font_index = 0; font_index < PYCO_COUNT_OF(FONT_NAMES); font_index++)
    {
        pyco::text::face_t face = pyco::text::builtin_face(ui::text_context(panel), (pyco::text::font_t)font_index);
        ui::text(panel_frame, ui::format(panel_frame, "%s: The quick brown fox jumps over the lazy dog 0123456789", FONT_NAMES[font_index]), {.style = {.face = face}});
    }
    ui::separator(panel_frame);
    bool inspector = ui::inspector_shown(panel);
    if (ui::checkbox(panel_frame, "inspector (F12)", &inspector))
    {
        ui::show_inspector(panel, inspector);
    }
    _end_readout(panel_frame);
    ui::end(panel_frame);

    bool take_screenshot = app->screenshot_path && application::frame_index() == app->screenshot_frame;
#if !defined(PYCO_NO_GRAPHICS)
    if (ui::backend(panel) == ui::backend_t::gpu)
    {
        graphics::commands_t commands = graphics::begin_frame(app->gpu);
        if (!handle_is_valid(commands.handle))
        {
            return;
        }
        if (graphics::begin_window(commands, window))
        {
            graphics::pass_description_t pass = {};
            pass.color_targets[0].clear = app->clear_color;
            graphics::begin_pass(commands, pass);
            // ... the scene would go here ...
            graphics::end_pass(commands);
            ui::render(panel, commands); // its own pass over the backbuffer, after the scene
            if (take_screenshot)
            {
                graphics::screenshot(app->gpu, app->screenshot_path);
            }
            graphics::end_window(commands);
        }
        graphics::end_frame(commands);
    }
    else
#endif
    {
        if (take_screenshot)
        {
            ui::screenshot(panel, app->screenshot_path); // taken by this present()
        }
        ui::present(panel, app->clear_color); // CPU rasterised straight into the window; the clear is the whole scene
    }
    if (app->screenshot_path && application::frame_index() > app->screenshot_frame)
    {
        application::request_quit();
    }
}

int main(int argument_count, char **arguments)
{
    bool software = false;
    bool inspect = false; // a headless run has no keyboard for F12 and no pointer for the check box
    const char *screenshot_path = nullptr;
    uint64_t screenshot_frame = 10;
    ui::theme_preset_t theme = ui::theme_preset_t::default_theme;
    ui::font_t font = ui::font_t::inter;
    for (int argument_index = 1; argument_index < argument_count; argument_index++)
    {
        if (strcmp(arguments[argument_index], "--software") == 0)
        {
            software = true;
        }
        else if (strcmp(arguments[argument_index], "--theme") == 0 && argument_index + 1 < argument_count)
        {
            const char *name = arguments[++argument_index];
            for (uint32_t theme_index = 0; theme_index < PYCO_COUNT_OF(THEME_NAMES); theme_index++)
            {
                if (strcmp(name, THEME_NAMES[theme_index]) == 0)
                {
                    theme = (ui::theme_preset_t)theme_index;
                }
            }
        }
        else if (strcmp(arguments[argument_index], "--font") == 0 && argument_index + 1 < argument_count)
        {
            const char *name = arguments[++argument_index];
            for (uint32_t font_index = 0; font_index < PYCO_COUNT_OF(FONT_NAMES); font_index++)
            {
                if (strcmp(name, FONT_NAMES[font_index]) == 0)
                {
                    font = (ui::font_t)font_index;
                }
            }
        }
        else if (strcmp(arguments[argument_index], "--inspect") == 0)
        {
            inspect = true;
        }
        else if (strcmp(arguments[argument_index], "--screenshot") == 0 && argument_index + 1 < argument_count)
        {
            screenshot_path = arguments[++argument_index];
        }
        else if (strcmp(arguments[argument_index], "--frames") == 0 && argument_index + 1 < argument_count)
        {
            screenshot_frame = (uint64_t)atoi(arguments[++argument_index]);
        }
    }

    if (!application::init({.no_gamepads = true})) // a tool takes no gamepad (decision 8)
    {
        log_error("%s", error());
        return 1;
    }
    application::window_t window = application::make_window({.title = software ? "pyco base - ui (software)" : "pyco base - ui"});
    if (!application::is_valid(window))
    {
        log_error("%s", error());
        return 1;
    }

    // With --software there is no graphics context: the ui context owns the window and presents
    // it itself. Otherwise the window is claimed by the device and the UI is drawn in the frame.
#if defined(PYCO_NO_GRAPHICS)
    if (!software)
    {
        log_info("ui example: built without the graphics module, using the software backend");
        software = true;
    }
    ui::context_t panel = ui::create({.window = window, .theme = theme, .font = font}); // software: the only backend in this build
#else
    graphics::context_t gpu = {};
    if (!software)
    {
        gpu = graphics::create({.debug = true});
        if (!graphics::is_valid(gpu) || !graphics::claim(gpu, window, {}))
        {
            log_error("%s", error());
            return 1;
        }
    }
    ui::context_t panel = ui::create({.graphics = gpu, .window = window, .theme = theme, .font = font}); // backend automatic: gpu when the context is valid, else software
#endif
    if (!ui::is_valid(panel))
    {
        log_error("%s", error());
        return 1;
    }
    log_info("ui example: %s backend", ui::backend(panel) == ui::backend_t::gpu ? "gpu" : "software");
    ui::show_inspector(panel, inspect);

    app_t app = {};
    app.window = window;
    app.panel = panel;
#if !defined(PYCO_NO_GRAPHICS)
    app.gpu = gpu;
#endif
    app.screenshot_path = screenshot_path;
    app.screenshot_frame = screenshot_frame;
    app.theme = theme;
    app.clear_color = color(0.16f, 0.18f, 0.22f);
    memcpy(app.text, "type here", sizeof("type here"));
    static const float32_t VALUES[8] = {0.2f, 0.5f, 0.3f, 0.8f, 0.6f, 0.9f, 0.4f, 0.7f};
    memcpy(app.values, VALUES, sizeof(VALUES));

    // At rest until there is a reason to draw, at every level; a screenshot
    // counts frames and says no pacing of its own (decision 9).
    if (!screenshot_path)
    {
        application::set_pacing({.foreground = application::pacing_on_demand(), .background = application::pacing_on_demand(), .unseen = application::pacing_on_demand()});
    }
    application::run(frame, &app);

    ui::destroy(panel);
#if !defined(PYCO_NO_GRAPHICS)
    if (graphics::is_valid(gpu))
    {
        graphics::destroy(gpu);
    }
#endif
    application::destroy(window);
    application::shutdown();
    return 0;
}
