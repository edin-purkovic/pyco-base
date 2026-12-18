// window - windowing and scaling. A custom titlebar drawn with the ui on a window that keeps
// macOS's system close / minimize / zoom buttons (borderless with our own buttons elsewhere),
// a drag / resize hit test, window state (minimize / maximize / restore / fullscreen /
// borderless / resizable / always on top / opacity / position / size), the three scales,
// the display list, cursors, a message box and the window events as they arrive. And the
// application's icon: a tile and a mark built as a figure, drawn in its own paints, set as the Dock's.
//
//   window [--screenshot out.png] [--frames N]   render N frames (default 10), save the backbuffer, quit
//   window --exercise                            toggle fullscreen / borders / maximize / the custom titlebar every 2 s, log sizes, quit
//
// The loop is application::run: the frame below is a function pyco base calls, so the window is
// redrawn while its edge is dragged - the bar and the panel follow the size the window has. And it
// is at rest until there is a reason to draw, at every level: every state this panel shows changes
// with an event of the window's, which brings its frame.

#include "pyco_base.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

using namespace pyco;

constexpr float32_t SECTION_WIDTH = 620.0f; // points: the panel is a fit column, so its content says its own width
constexpr float32_t FIELD_WIDTH = 260.0f;
constexpr float32_t PAIR_WIDTH = 120.0f;           // one half of a joined pair of integer fields
constexpr float32_t TITLEBAR_BUTTON_WIDTH = 40.0f; // where the OS draws no system buttons

constexpr float32_t RESIZE_BORDER = 6.0f; // points, when the OS draws no frame
constexpr uint32_t EVENT_LOG_LINES = 10;

struct app_t
{
    application::window_t window;
    graphics::context_t gpu;
    ui::context_t panel;       // the hit test asks it where the bar is
    float32_t titlebar_height; // points; the bar we draw at the top
    char event_log[EVENT_LOG_LINES][96];
    uint32_t event_log_next;

    const char *screenshot_path;
    uint64_t screenshot_frame;
    bool exercise;
    uint32_t exercise_step;
    float64_t exercise_time;
};

static const char *event_name(application::event_type_t type)
{
    using application::event_type_t;
    switch (type)
    {
    case event_type_t::window_resized:
        return "resized";
    case event_type_t::window_moved:
        return "moved";
    case event_type_t::window_pixel_size_changed:
        return "pixel size changed";
    case event_type_t::window_scale_changed:
        return "scale changed";
    case event_type_t::window_shown:
        return "shown";
    case event_type_t::window_hidden:
        return "hidden";
    case event_type_t::window_minimized:
        return "minimized";
    case event_type_t::window_maximized:
        return "maximized";
    case event_type_t::window_restored:
        return "restored";
    case event_type_t::window_mouse_entered:
        return "mouse entered";
    case event_type_t::window_mouse_left:
        return "mouse left";
    case event_type_t::window_fullscreen_entered:
        return "fullscreen entered";
    case event_type_t::window_fullscreen_left:
        return "fullscreen left";
    case event_type_t::window_display_changed:
        return "display changed";
    case event_type_t::window_focus_gained:
        return "focus gained";
    case event_type_t::window_focus_lost:
        return "focus lost";
    case event_type_t::display_changed:
        return "display list changed";
    case event_type_t::window_exposed:
        return "exposed";
    case event_type_t::window_occluded:
        return "occluded";
    case event_type_t::activity_changed:
        return "activity changed";
    // Not a window's, and not logged. Every kind is said and there is no default, so the next
    // one added has to be put on one side or the other.
    case event_type_t::menu_chosen:
    case event_type_t::none:
    case event_type_t::key_down:
    case event_type_t::key_up:
    case event_type_t::text_input:
    case event_type_t::text_editing:
    case event_type_t::mouse_move:
    case event_type_t::mouse_down:
    case event_type_t::mouse_up:
    case event_type_t::mouse_wheel:
    case event_type_t::finger_down:
    case event_type_t::finger_up:
    case event_type_t::finger_move:
    case event_type_t::finger_canceled:
    case event_type_t::pinch_begin:
    case event_type_t::pinch_update:
    case event_type_t::pinch_end:
    case event_type_t::window_close_requested:
    case event_type_t::file_dropped:
    case event_type_t::quit_requested:
    case event_type_t::clipboard_updated:
    case event_type_t::gamepad_added:
    case event_type_t::gamepad_removed:
    case event_type_t::gamepad_button_down:
    case event_type_t::gamepad_button_up:
    case event_type_t::drop_begin:
    case event_type_t::drop_position:
    case event_type_t::text_dropped:
    case event_type_t::drop_complete:
        return nullptr;
    }
    return nullptr;
}

static void log_window_events(app_t *app)
{
    const application::event_t *events = application::events();
    for (uint32_t event_index = 0; event_index < application::event_count(); event_index++)
    {
        const application::event_t &event = events[event_index];
        const char *name = event_name(event.type);
        if (!name)
        {
            continue;
        }
        char *line = app->event_log[app->event_log_next % EVENT_LOG_LINES];
        app->event_log_next++;
        switch (event.type)
        {
        case application::event_type_t::window_resized:
        case application::event_type_t::window_pixel_size_changed:
            snprintf(line, sizeof(app->event_log[0]), "%llu  %s %dx%d", (unsigned long long)application::frame_index(), name, event.width, event.height);
            break;
        case application::event_type_t::window_moved:
            snprintf(line, sizeof(app->event_log[0]), "%llu  %s %.0f, %.0f", (unsigned long long)application::frame_index(), name, event.x, event.y);
            break;
        case application::event_type_t::window_scale_changed:
            snprintf(line, sizeof(app->event_log[0]), "%llu  %s %.2f", (unsigned long long)application::frame_index(), name, event.scale);
            break;
        default:
            snprintf(line, sizeof(app->event_log[0]), "%llu  %s", (unsigned long long)application::frame_index(), name);
            break;
        }
    }
}

// Runs inside the loop's pump whenever SDL needs to know what a point of the window is:
// the bar drags the window and the outer RESIZE_BORDER points resize it when the OS draws no
// frame. "Is this point on the bar" is `titlebar_drag_at` - the strip's rectangle minus its
// controls', recorded as the bar was drawn. It must never be a hover test: SDL's macOS backend
// drops the mouse events over any region the hit test called draggable, so the drag would
// starve the very hover that was meant to end it.
static application::hit_test_t hit_test(application::window_t window, vector2_t point, void *user_data)
{
    using application::hit_test_t;
    app_t *app = (app_t *)user_data;
    int32_t width = 0, height = 0;
    application::window_size(window, &width, &height);
    if (application::is_borderless(window) && !application::is_fullscreen(window) && !application::is_maximized(window))
    {
        bool left = point.x < RESIZE_BORDER;
        bool right = point.x >= (float32_t)width - RESIZE_BORDER;
        bool top = point.y < RESIZE_BORDER;
        bool bottom = point.y >= (float32_t)height - RESIZE_BORDER;
        if (top && left)
        {
            return hit_test_t::resize_top_left;
        }
        if (top && right)
        {
            return hit_test_t::resize_top_right;
        }
        if (bottom && left)
        {
            return hit_test_t::resize_bottom_left;
        }
        if (bottom && right)
        {
            return hit_test_t::resize_bottom_right;
        }
        if (top)
        {
            return hit_test_t::resize_top;
        }
        if (bottom)
        {
            return hit_test_t::resize_bottom;
        }
        if (left)
        {
            return hit_test_t::resize_left;
        }
        if (right)
        {
            return hit_test_t::resize_right;
        }
    }
    if (ui::titlebar_drag_at(app->panel, point.x, point.y))
    {
        return hit_test_t::draggable;
    }
    return hit_test_t::normal;
}

// The bar. On the core it is `begin_titlebar`: the strip reads application::titlebar_metrics
// itself, so the indent past the macOS system buttons and the height are already right, and it
// declares itself as the window's drag region - which is what the hit test below answers from.
// Where the OS draws no buttons the app draws its own in the trailing group.
static void draw_titlebar(app_t *app, ui::builder_t frame, int32_t width)
{
    PYCO_UNUSED(width);
    application::window_t window = app->window;
    application::titlebar_metrics_t metrics = application::titlebar_metrics(window);
    app->titlebar_height = application::is_fullscreen(window) ? 0.0f : ui::titlebar_height(frame);
    if (application::is_fullscreen(window))
    {
        return;
    }
    ui::begin_titlebar(frame);
    ui::text(frame, "pyco base - window   (drag here)");
    if (!metrics.system_buttons)
    {
        ui::titlebar_right(frame);
        if (ui::button(frame, "_", ui::button_kind_t::ghost, TITLEBAR_BUTTON_WIDTH))
        {
            application::minimize(window);
        }
        if (ui::button(frame, application::is_maximized(window) ? "=" : "[]", ui::button_kind_t::ghost, TITLEBAR_BUTTON_WIDTH))
        {
            if (application::is_maximized(window))
            {
                application::restore(window);
            }
            else
            {
                application::maximize(window);
            }
        }
        if (ui::button(frame, "x", ui::button_kind_t::danger, TITLEBAR_BUTTON_WIDTH))
        {
            application::request_quit();
        }
    }
    ui::end_titlebar(frame);
}

// A collapsible section. The core has no such component - a header that opens a group belongs
// to the property grid, and this panel is not one - so the example builds one out of a button
// and a flag of its own, which is what "built on the public core" means in practice.
static bool _section(ui::builder_t frame, const char *title, bool *open)
{
    if (ui::button(frame, ui::format(frame, "%s  %s", *open ? "v" : ">", title), ui::button_kind_t::ghost))
    {
        *open = !*open;
    }
    return *open;
}

static void _begin_row(ui::builder_t frame, const char *id)
{
    ui::begin_box(frame, {.id = id, .direction = ui::direction_t::row, .gap = ui::points(6.0f), .align_y = ui::alignment_t::center});
}

static void _end_row(ui::builder_t frame)
{
    ui::end_box(frame);
}

static void draw_panel(app_t *app, ui::builder_t frame, int32_t width, int32_t height)
{
    application::window_t window = app->window;
    const ui::theme_t &tokens = ui::theme(frame);
    ui::begin_box(frame, {.id = "panel",
                          .width = ui::fixed(SECTION_WIDTH + 24.0f),
                          .gap = ui::points(4.0f),
                          .padding = ui::edges(12.0f, 10.0f),
                          .position = ui::position_t::absolute,
                          .offset = {16.0f, app->titlebar_height + 16.0f},
                          .style = {.fill = ui::solid(tokens.background_raised),
                                    .border = ui::solid(tokens.border),
                                    .border_width = ui::pixels(1.0f),
                                    .corner_radius = ui::corners(tokens.corner_radius_large)}});

    static bool state_open = true;
    if (_section(frame, "state", &state_open))
    {
        _begin_row(frame, "state buttons");
        if (ui::button(frame, "minimize"))
        {
            application::minimize(window);
        }
        if (ui::button(frame, "maximize"))
        {
            application::maximize(window);
        }
        if (ui::button(frame, "restore"))
        {
            application::restore(window);
        }
        if (ui::button(frame, "center"))
        {
            application::center(window);
        }
        if (ui::button(frame, "flash"))
        {
            application::flash(window);
        }
        _end_row(frame);

        // the checks read the real state every frame, so the zoom button and the OS stay in sync with them
        _begin_row(frame, "state checks");
        bool fullscreen = application::is_fullscreen(window);
        if (ui::checkbox(frame, "fullscreen", &fullscreen))
        {
            application::set_fullscreen(window, fullscreen);
        }
        bool bordered = !application::is_borderless(window);
        if (ui::checkbox(frame, "bordered", &bordered))
        {
            application::set_bordered(window, bordered);
        }
        static bool resizable = true;
        if (ui::checkbox(frame, "resizable", &resizable))
        {
            application::set_resizable(window, resizable);
        }
        _end_row(frame);
        _begin_row(frame, "state checks 2");
        static bool always_on_top = false;
        if (ui::checkbox(frame, "always on top", &always_on_top))
        {
            application::set_always_on_top(window, always_on_top);
        }
        static bool custom_titlebar = true;
        if (ui::checkbox(frame, "custom titlebar", &custom_titlebar))
        {
            application::set_custom_titlebar(window, custom_titlebar);
        }
        _end_row(frame);
        static float32_t opacity = 1.0f;
        if (ui::slider(frame, "opacity", &opacity, {.minimum = 0.2, .maximum = 1.0, .width = FIELD_WIDTH, .show_value = true}).changed)
        {
            application::set_opacity(window, opacity);
        }

        // Two integer fields joined into one run: `joined` is the core's word for "these are
        // segments of one shape", which is what InputInt2 drew.
        int32_t position[2] = {};
        application::window_position(window, &position[0], &position[1]);
        _begin_row(frame, "position row");
        ui::begin_input_group(frame, {.id = "position", .width = 2.0f * PAIR_WIDTH}); // a run grows by default, and a grow child of a `fit` row measures as nothing
        bool moved = ui::number_field(frame, "x##position", &position[0], {.step = 1.0, .width = PAIR_WIDTH}).committed;
        moved = ui::number_field(frame, "y##position", &position[1], {.step = 1.0, .width = PAIR_WIDTH}).committed || moved;
        ui::end_input_group(frame);
        ui::text(frame, "position");
        _end_row(frame);
        if (moved)
        {
            application::set_position(window, position[0], position[1]);
        }
        int32_t size[2] = {width, height};
        _begin_row(frame, "size row");
        ui::begin_input_group(frame, {.id = "size", .width = 2.0f * PAIR_WIDTH});
        bool resized = ui::number_field(frame, "w##size", &size[0], {.step = 1.0, .width = PAIR_WIDTH}).committed;
        resized = ui::number_field(frame, "h##size", &size[1], {.step = 1.0, .width = PAIR_WIDTH}).committed || resized;
        ui::end_input_group(frame);
        ui::text(frame, "size (points)");
        _end_row(frame);
        if (resized)
        {
            application::set_size(window, size[0], size[1]);
        }
        ui::text(frame, ui::format(frame, "visible %d  minimized %d  maximized %d  fullscreen %d  borderless %d", application::is_visible(window), application::is_minimized(window), application::is_maximized(window), application::is_fullscreen(window), application::is_borderless(window)));
        ui::text(frame, ui::format(frame, "focus %d  mouse inside %d  mouse %.0f, %.0f", application::has_focus(window), application::mouse_inside(window), application::mouse_position(window).x, application::mouse_position(window).y));
        application::titlebar_metrics_t metrics = application::titlebar_metrics(window);
        ui::text(frame, ui::format(frame, "titlebar: height %.0f  left inset %.0f  system buttons %d", metrics.height, metrics.left_inset, metrics.system_buttons));
    }

    static bool scale_open = true;
    if (_section(frame, "scale", &scale_open))
    {
        int32_t pixel_width = 0, pixel_height = 0;
        application::pixel_size(window, &pixel_width, &pixel_height);
        ui::text(frame, ui::format(frame, "window %dx%d points, %dx%d pixels, on display %u", width, height, pixel_width, pixel_height, application::window_display(window)));
        ui::text(frame, ui::format(frame, "pixel density %.2f   content scale %.2f   dpi scale %.2f", application::pixel_density(window), application::content_scale(window), application::dpi_scale(window)));
        ui::text(frame, "points -> pixels: pixel density.  sizes in points (layout): content scale.  sizes in pixels: dpi scale.", {.wrap = text::wrap_t::word, .width = ui::fixed(SECTION_WIDTH), .style = {.text = ui::solid(tokens.text_muted)}});
    }

    static bool displays_open = true;
    if (_section(frame, "displays", &displays_open))
    {
        for (uint32_t display_index = 0; display_index < application::display_count(); display_index++)
        {
            application::display_t info = application::display(display_index);
            ui::text(frame, ui::format(frame, "%u: %s%s", display_index, info.name, info.primary ? " (primary)" : ""));
            ui::text(frame, ui::format(frame, "   %.0fx%.0f points at %.0f, %.0f  (usable %.0fx%.0f)  %dx%d pixels", info.bounds.width, info.bounds.height, info.bounds.x, info.bounds.y, info.usable_bounds.width, info.usable_bounds.height, info.pixel_width, info.pixel_height));
            ui::text(frame, ui::format(frame, "   pixel density %.2f  content scale %.2f  %.0f Hz", info.pixel_density, info.content_scale, info.refresh_rate));
        }
    }

    static bool cursor_open = false;
    if (_section(frame, "cursor and message box", &cursor_open))
    {
        static const char *cursor_names[application::CURSOR_COUNT] = {"arrow", "text", "wait", "crosshair", "progress", "resize nwse", "resize nesw", "resize ew", "resize ns", "move", "not allowed", "pointer", "resize nw", "resize n", "resize ne", "resize e", "resize se", "resize s", "resize sw", "resize w"};
        static uint32_t cursor_index = 0;
        if (ui::dropdown(frame, "cursor", cursor_names, application::CURSOR_COUNT, &cursor_index, FIELD_WIDTH))
        {
            application::set_cursor((application::cursor_t)cursor_index);
        }
        bool cursor_visible = application::cursor_visible();
        if (ui::checkbox(frame, "cursor visible", &cursor_visible))
        {
            application::show_cursor(cursor_visible);
        }
        if (ui::button(frame, "message box"))
        {
            application::show_message_box(window, application::message_box_t::information, "pyco base", "A modal message box. The frame loop waits until it is closed.");
        }
    }

    static bool events_open = true;
    if (_section(frame, "events", &events_open))
    {
        for (uint32_t line_index = 0; line_index < EVENT_LOG_LINES; line_index++)
        {
            const char *line = app->event_log[(app->event_log_next + line_index) % EVENT_LOG_LINES];
            if (line[0])
            {
                ui::text(frame, line, {.key = line_index + 1, .style = {.text = ui::solid(tokens.text_muted)}});
            }
        }
    }
    ui::end_box(frame);
}

// --exercise: one state change every 2 seconds (macOS animates fullscreen), sizes logged
// before each so the log shows every transition landing back on 1100x700.
static const char *EXERCISE_STEPS[] = {"fullscreen on", "fullscreen off", "borders off", "borders on", "maximize", "restore", "custom titlebar off", "custom titlebar on", "set_size 900x600", "quit"};

// One frame. application::run calls it after every iteration of the loop, and while the OS
// holds the loop - the window's edge dragged - on every tick the OS grants, each with the size
// the window has by then: nothing here knows which of the two it is.
static void frame(void *user_data)
{
    app_t *app = (app_t *)user_data;
    if (application::key_pressed(app->window, application::key_t::escape) && !ui::wants_keyboard(app->panel))
    {
        application::request_quit();
    }
    if (app->exercise && application::time() >= app->exercise_time)
    {
        int32_t width = 0, height = 0, pixel_width = 0, pixel_height = 0;
        application::window_size(app->window, &width, &height);
        application::pixel_size(app->window, &pixel_width, &pixel_height);
        application::titlebar_metrics_t metrics = application::titlebar_metrics(app->window);
        log_info("exercise: %dx%d points, %dx%d pixels, fullscreen %d borderless %d maximized %d, titlebar height %.0f inset %.0f -> %s", width, height, pixel_width, pixel_height, application::is_fullscreen(app->window), application::is_borderless(app->window), application::is_maximized(app->window), metrics.height, metrics.left_inset, app->exercise_step < PYCO_COUNT_OF(EXERCISE_STEPS) ? EXERCISE_STEPS[app->exercise_step] : "");
        switch (app->exercise_step++)
        {
        case 0:
            application::set_fullscreen(app->window, true);
            break;
        case 1:
            application::set_fullscreen(app->window, false);
            break;
        case 2:
            application::set_bordered(app->window, false);
            break;
        case 3:
            application::set_bordered(app->window, true);
            break;
        case 4:
            application::maximize(app->window);
            break;
        case 5:
            application::restore(app->window);
            break;
        case 6:
            application::set_custom_titlebar(app->window, false);
            break;
        case 7:
            application::set_custom_titlebar(app->window, true);
            break;
        case 8:
            application::set_size(app->window, 900, 600);
            break;
        default:
            application::request_quit();
            break;
        }
        app->exercise_time = application::time() + 2.0;
    }
    if (app->screenshot_path && application::frame_index() == app->screenshot_frame)
    {
        graphics::screenshot(app->gpu, app->screenshot_path);
    }
    if (app->screenshot_path && application::frame_index() > app->screenshot_frame)
    {
        application::request_quit();
    }
    log_window_events(app);

    graphics::commands_t commands = graphics::begin_frame(app->gpu);
    if (!handle_is_valid(commands.handle))
    {
        return;
    }
    if (graphics::begin_window(commands, app->window))
    {
        int32_t width = 0, height = 0;
        application::window_size(app->window, &width, &height);
        ui::builder_t panel_frame = ui::begin(app->panel);
        draw_titlebar(app, panel_frame, width);
        draw_panel(app, panel_frame, width, height);
        ui::end(panel_frame);

        graphics::pass_description_t pass = {};
        pass.color_targets[0].clear = color(0.09f, 0.10f, 0.12f);
        graphics::begin_pass(commands, pass);
        graphics::end_pass(commands);
        ui::render(app->panel, commands);
        graphics::end_window(commands);
    }
    graphics::end_frame(commands);
}

// The application's icon: the Dock's tile on macOS, every window's own elsewhere. A
// figure in its own paints - a teal tile, and on it a window, its frame stroked and its titlebar
// filled - drawn with shapes::draw and handed over as an image: a surface's pixels are an image's.
// Drawn on the grid of the platform's icons, the tile 824 units of a 1024 canvas, so that it stands
// in the Dock as large as its neighbours and no larger; 512 pixels is the Dock of a 2x display.
static void set_window_icon()
{
    constexpr uint32_t ICON_PIXELS = 512;
    const color_t TILE = color(0.06f, 0.40f, 0.42f);
    const color_t MARK = color(0.94f, 0.97f, 0.96f);
    shapes::figure_t figure = {};
    shapes::figure_init(&figure, allocator_default());
    figure.size = {1024.0f, 1024.0f};
    shapes::add_rounded_rectangle(shapes::figure_add(&figure, {.kind = shapes::paint_kind_t::fill, .color = TILE}), {100.0f, 100.0f}, {924.0f, 924.0f}, 185.0f);
    shapes::add_rounded_rectangle(shapes::figure_add(&figure, {.kind = shapes::paint_kind_t::stroke, .stroke = {.width = 40.0f}, .color = MARK}), {262.0f, 302.0f}, {762.0f, 722.0f}, 48.0f);
    shapes::add_rectangle(shapes::figure_add(&figure, {.kind = shapes::paint_kind_t::fill, .color = MARK}), {262.0f, 302.0f}, {762.0f, 410.0f});
    shapes::surface_t surface = {};
    if (shapes::surface_init(&surface, allocator_default(), ICON_PIXELS, ICON_PIXELS) && shapes::draw(&surface, figure, shapes::fit(figure, ICON_PIXELS, ICON_PIXELS)))
    {
        image_t image = {surface.width, surface.height, surface.pixels, surface.allocator}; // the surface as an image, its pixels shared
        if (!application::set_icon(image))
        {
            log_warn("%s", error());
        }
    }
    shapes::surface_free(&surface);
    shapes::figure_free(&figure);
}

int main(int argument_count, char **arguments)
{
    const char *screenshot_path = nullptr;
    uint64_t screenshot_frame = 10;
    bool exercise = false;
    for (int32_t argument_index = 1; argument_index < argument_count; argument_index++)
    {
        if (strcmp(arguments[argument_index], "--screenshot") == 0 && argument_index + 1 < argument_count)
        {
            screenshot_path = arguments[++argument_index];
        }
        else if (strcmp(arguments[argument_index], "--frames") == 0 && argument_index + 1 < argument_count)
        {
            screenshot_frame = (uint64_t)atoi(arguments[++argument_index]);
        }
        else if (strcmp(arguments[argument_index], "--exercise") == 0)
        {
            exercise = true;
        }
    }

    if (!application::init({.no_gamepads = true})) // a tool takes no gamepad (decision 8)
    {
        log_error("%s", error());
        return 1;
    }
    set_window_icon(); // before the first window: the process's, whichever windows it has
    app_t app = {};
    app.window = application::make_window({
        .title = "pyco base - window",
        .width = 1100,
        .height = 700,
        .custom_titlebar = true,
        .minimum_width = 480,
        .minimum_height = 320,
    });
    app.screenshot_path = screenshot_path;
    app.screenshot_frame = screenshot_frame;
    app.exercise = exercise;
    app.gpu = graphics::create({.debug = true});
    if (!application::is_valid(app.window) || !graphics::is_valid(app.gpu) || !graphics::claim(app.gpu, app.window, {}))
    {
        log_error("%s", error());
        return 1;
    }
    // no_cursor_changes: the cursor picker below owns the cursor instead of the ui
    app.panel = ui::create({.graphics = app.gpu, .window = app.window, .no_cursor_changes = true});
    if (!ui::is_valid(app.panel))
    {
        log_error("%s", error());
        return 1;
    }
    application::set_hit_test(app.window, hit_test, &app);

    // At rest until there is a reason to draw, at every level. A screenshot
    // counts frames and --exercise moves by the clock: both say no pacing of their own (decision 9).
    if (!screenshot_path && !exercise)
    {
        application::set_pacing({.foreground = application::pacing_on_demand(), .background = application::pacing_on_demand(), .unseen = application::pacing_on_demand()});
    }
    application::run(frame, &app);

    ui::destroy(app.panel);
    graphics::destroy(app.gpu);
    application::destroy(app.window);
    application::shutdown();
    return 0;
}
