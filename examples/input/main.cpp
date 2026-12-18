// input - keyboard state, mouse state, the event stream and file drops.
//   WASD / arrows move the quad, mouse drag moves it too, wheel scales it, click
//   flashes it, R toggles relative mouse mode (delta only), drop a file to log it.
//   The first controller's left stick moves the quad, its triggers scale it and its
//   bottom face button flashes it and rumbles; plug one in or out while it runs.
//   A trackpad pinch scales the quad too, and every wheel event is logged with what made it
//   (`wheel_source_t`: a mouse's wheel is notched, a trackpad's swipe and a Magic Mouse
//   continuous - never unknown on macOS, and after an SDL bump this is the check), with how far
//   the OS said it goes where it says so in points (a trackpad's swipe: its own travel, where
//   the delta beside it is SDL's tenth of it) and with the fingers resting on the pad, which is
//   the one thing a wheel event cannot say about itself anywhere else. And where in a swipe it is:
// the fingers or the glide after them, and the swipe's number - one for
//   a swipe and its glide, the next swipe the next - with a line of its own wherever the swipe
//   moves and no wheel event says so: the fingers resting on the pad before any travel, their
//   lift, and the glide's end. A mouse's notch is no swipe's.
//   A small menu in the corner is the **pad's own by-hand check**: the d-pad
//   and the left stick walk it, south chooses, east leaves, north on the third row reports
//   through `pad_buttons`, and every one of those is logged with what `last_input` says. A pad is
//   a device on the desk, so this is the half no headless case can drive - the rules themselves
//   are checked in pyco-base-tests.
//   A file or some text **dragged in from another application** is logged twice over.
//   As `application`'s events tell it: drop_begin, drop_position - a run of them one
//   line, since a hand moves a drag a hundred times a second - file_dropped once a file or
//   text_dropped once, and drop_complete, each with the window it names; a drop on the
//   application's icon names none. And as the ui shows it: a zone over the whole window that is
//   declared **only while `ui::drag_payload` answers an external drag** - which is every frame
//   from the first that sees it through the one that reports its drop, so the zone is there to
//   read what was dropped on it. Where the platform lets a drag be read ahead (macOS) the zone
//   appears as the drag comes over the window; elsewhere what is dragged is known only at the
//   drop, the line in the menu says so, and the zone appears for the two frames of the drop.
//   A mouse_move is logged while such a drag is over the window and at no other time: whether
//   one arrives there at all is the platform's to say.
//   Every event of a frame is logged to stdout.
//
// On `application::poll()` on purpose: this is the pad's and the trackpad's by-hand check, and a loop that
// turns every iteration - the stick polled, every event logged as it lands - is what they are watched
// through. A loop at rest would be the wrong instrument.

#include "pyco_base.h"
#include "input_shader.h"
#include <math.h>
#include <string.h>

using namespace pyco;

// Every kind by name, and no `default:` - so the compiler refuses the next kind added until it has
// one here, where a default read each new kind as "none" in a log that says it logs every event.
static const char *_event_name(application::event_type_t type)
{
    switch (type)
    {
    case application::event_type_t::none:
        return "none";
    case application::event_type_t::key_down:
        return "key_down";
    case application::event_type_t::key_up:
        return "key_up";
    case application::event_type_t::text_input:
        return "text_input";
    case application::event_type_t::text_editing:
        return "text_editing";
    case application::event_type_t::mouse_move:
        return "mouse_move";
    case application::event_type_t::mouse_down:
        return "mouse_down";
    case application::event_type_t::mouse_up:
        return "mouse_up";
    case application::event_type_t::mouse_wheel:
        return "mouse_wheel";
    case application::event_type_t::finger_down:
        return "finger_down";
    case application::event_type_t::finger_up:
        return "finger_up";
    case application::event_type_t::finger_move:
        return "finger_move";
    case application::event_type_t::finger_canceled:
        return "finger_canceled";
    case application::event_type_t::pinch_begin:
        return "pinch_begin";
    case application::event_type_t::pinch_update:
        return "pinch_update";
    case application::event_type_t::pinch_end:
        return "pinch_end";
    case application::event_type_t::window_resized:
        return "window_resized";
    case application::event_type_t::window_focus_gained:
        return "focus_gained";
    case application::event_type_t::window_focus_lost:
        return "focus_lost";
    case application::event_type_t::window_close_requested:
        return "window_close_requested";
    case application::event_type_t::file_dropped:
        return "file_dropped";
    case application::event_type_t::quit_requested:
        return "quit_requested";
    case application::event_type_t::clipboard_updated:
        return "clipboard_updated";
    case application::event_type_t::window_moved:
        return "window_moved";
    case application::event_type_t::window_pixel_size_changed:
        return "window_pixel_size_changed";
    case application::event_type_t::window_scale_changed:
        return "window_scale_changed";
    case application::event_type_t::window_shown:
        return "window_shown";
    case application::event_type_t::window_hidden:
        return "window_hidden";
    case application::event_type_t::window_minimized:
        return "window_minimized";
    case application::event_type_t::window_maximized:
        return "window_maximized";
    case application::event_type_t::window_restored:
        return "window_restored";
    case application::event_type_t::window_mouse_entered:
        return "window_mouse_entered";
    case application::event_type_t::window_mouse_left:
        return "window_mouse_left";
    case application::event_type_t::window_fullscreen_entered:
        return "window_fullscreen_entered";
    case application::event_type_t::window_fullscreen_left:
        return "window_fullscreen_left";
    case application::event_type_t::window_display_changed:
        return "window_display_changed";
    case application::event_type_t::window_exposed:
        return "window_exposed";
    case application::event_type_t::window_occluded:
        return "window_occluded";
    case application::event_type_t::display_changed:
        return "display_changed";
    case application::event_type_t::gamepad_added:
        return "gamepad_added";
    case application::event_type_t::gamepad_removed:
        return "gamepad_removed";
    case application::event_type_t::gamepad_button_down:
        return "gamepad_button_down";
    case application::event_type_t::gamepad_button_up:
        return "gamepad_button_up";
    case application::event_type_t::drop_begin:
        return "drop_begin";
    case application::event_type_t::drop_position:
        return "drop_position";
    case application::event_type_t::text_dropped:
        return "text_dropped";
    case application::event_type_t::drop_complete:
        return "drop_complete";
    case application::event_type_t::activity_changed:
        return "activity_changed";
    case application::event_type_t::menu_chosen:
        return "menu_chosen";
    }
    return "none"; // a value outside the enum
}

static const char *_wheel_source_name(application::wheel_source_t source)
{
    switch (source)
    {
    case application::wheel_source_t::notched:
        return "notched";
    case application::wheel_source_t::continuous:
        return "continuous";
    case application::wheel_source_t::unknown:
        return "unknown";
    }
    return "unknown";
}

static const char *_wheel_phase_name(application::wheel_phase_t phase)
{
    switch (phase)
    {
    case application::wheel_phase_t::fingers:
        return "fingers";
    case application::wheel_phase_t::glide:
        return "glide";
    case application::wheel_phase_t::unknown:
        return "no swipe";
    }
    return "no swipe";
}

// A run of drop_position events as one line: how many there were, and where the last of them was.
static void _log_drop_positions(uint32_t *count, vector2_t at)
{
    if (*count)
    {
        log_info("drop_position %.0f, %.0f (%u since the last line)", at.x, at.y, *count);
        *count = 0;
    }
}

// What a drag from another application carries, as the ui hands it over: its files' paths, or its text.
static void _log_carried(const char *what, const char *format, const void *data, size_t size)
{
    if (strcmp(format, application::FORMAT_FILES) == 0)
    {
        char **paths = nullptr;
        uint32_t count = filesystem::uri_list_paths(allocator_temporary(), data, size, &paths);
        log_info("ui: %s %u file(s)", what, count);
        for (uint32_t index = 0; index < count; index++)
        {
            log_info("ui:    '%s'", paths[index]);
        }
    }
    else
    {
        log_info("ui: %s %zu byte(s) of %s: '%.*s'", what, size, format, (int)size, (const char *)data);
    }
}

int main(int, char **)
{
    if (!application::init())
    {
        log_error("%s", error());
        return 1;
    }
    application::window_t window = application::make_window({.title = "pyco base - input  (WASD, drag, wheel, pinch, R; drag a file or text in from another application; a pad walks the menu)"});
    graphics::context_t gpu = graphics::create({.debug = true});
    if (!application::is_valid(window) || !graphics::is_valid(gpu) || !graphics::claim(gpu, window, {}))
    {
        log_error("%s", error());
        return 1;
    }
    graphics::shader_t shader = graphics::make_shader(gpu, input_shader::description());
    graphics::pipeline_description_t pipeline_description = {};
    pipeline_description.shader = shader;
    pipeline_description.cull = graphics::cull_t::none;
    graphics::pipeline_t pipeline = graphics::make_pipeline(gpu, pipeline_description);

    vector2_t position = {0.0f, 0.0f}; // clip space
    float32_t size = 0.15f;
    float32_t flash = 0.0f;
    bool relative = false;

    // The pad's menu. `gamepad_navigation` is the whole of what the app says about a controller:
    // the d-pad and the left stick move focus, south activates and east dismisses, and none of
    // the four buttons below knows a pad exists - they are ordinary ui::button calls.
    ui::context_t panel = ui::create({.graphics = gpu, .window = window, .gamepad_navigation = true});
    static const application::gamepad_button_t MARK_BUTTONS[] = {application::gamepad_button_t::north};
    ui::input_source_t source_before = ui::last_input(panel);
    bool outside_drag = false;                    // a drag from another application is over the window, as the events say it: from a drop_begin that names it to the drop_complete
    application::wheel_gesture_t swipe_said = {}; // the swipe as the log last said it

    while (application::poll())
    {
        float32_t delta_time = application::delta_time();
        using application::key_t;

        // ---- polled state ---------------------------------------------------------------
        if (application::key_pressed(window, key_t::escape))
        {
            application::request_quit();
        }
        vector2_t direction = {};
        if (application::key_down(window, key_t::a) || application::key_down(window, key_t::left))
        {
            direction.x -= 1.0f;
        }
        if (application::key_down(window, key_t::d) || application::key_down(window, key_t::right))
        {
            direction.x += 1.0f;
        }
        if (application::key_down(window, key_t::w) || application::key_down(window, key_t::up))
        {
            direction.y += 1.0f;
        }
        if (application::key_down(window, key_t::s) || application::key_down(window, key_t::down))
        {
            direction.y -= 1.0f;
        }
        // The first controller drives the same quad. The stick is device-natural (+y down)
        // and the value is the driver's, so the dead zone is the app's to pick - pyco base never
        // has an opinion about how a game should feel.
        application::gamepad_t pad = application::gamepad_at(0);
        if (application::gamepad_connected(pad))
        {
            vector2_t stick = {application::gamepad_axis(pad, application::gamepad_axis_t::left_stick_x),
                               -application::gamepad_axis(pad, application::gamepad_axis_t::left_stick_y)};
            float32_t magnitude = sqrtf(stick.x * stick.x + stick.y * stick.y);
            if (magnitude > 0.2f) // a plain radial dead zone; a real game wants an inner and an outer one
            {
                direction = direction + stick;
            }
            if (application::gamepad_button_pressed(pad, application::gamepad_button_t::south))
            {
                flash = 1.0f;
                application::gamepad_rumble(pad, 0.4f, 0.8f, 120);
            }
            size = size * (1.0f + (application::gamepad_axis(pad, application::gamepad_axis_t::right_trigger) -
                                   application::gamepad_axis(pad, application::gamepad_axis_t::left_trigger)) *
                                      delta_time);
        }
        float32_t speed = (application::modifiers() & application::MODIFIER_SHIFT) ? 2.0f : 0.8f;
        position = position + direction * (speed * delta_time);

        int32_t width = 0, height = 0;
        application::window_size(window, &width, &height);
        if (application::mouse_down(window, application::mouse_button_t::left))
        {
            vector2_t delta = application::mouse_delta(window); // points; y down
            position.x += delta.x * 2.0f / (float32_t)width;
            position.y -= delta.y * 2.0f / (float32_t)height;
        }
        size = size * (1.0f + application::mouse_wheel(window).y * 0.1f);
        // A pinch is relative: the scale is what it changed by since the last frame, and a frame
        // with no gesture in it reports 1 - so this multiplies unconditionally and needs no test
        // for whether one is running. `pinching(window)` is for a view that snaps or commits on
        // release, which this quad has no reason to do.
        size = size * application::pinch_scale(window);
        size = size < 0.02f ? 0.02f : size > 0.9f ? 0.9f
                                                  : size;
        if (application::mouse_pressed(window, application::mouse_button_t::right))
        {
            flash = 1.0f;
        }
        if (application::key_pressed(window, key_t::r))
        {
            relative = !relative;
            application::set_mouse_relative(window, relative);
        }
        position.x = position.x < -1.0f ? -1.0f : position.x > 1.0f ? 1.0f
                                                                    : position.x;
        position.y = position.y < -1.0f ? -1.0f : position.y > 1.0f ? 1.0f
                                                                    : position.y;
        flash = flash > delta_time * 3.0f ? flash - delta_time * 3.0f : 0.0f;

        // ---- the event stream: everything that happened since the last poll ------------
        const application::event_t *events = application::events();
        uint32_t drop_moves = 0; // drop_position events not yet logged ...
        vector2_t drop_at = {};  // ... and where the last of them was
        for (uint32_t event_index = 0; event_index < application::event_count(); event_index++)
        {
            const application::event_t &event = events[event_index];
            if (event.type != application::event_type_t::drop_position)
            {
                _log_drop_positions(&drop_moves, drop_at); // before whatever comes next: the log keeps the events' order
            }
            switch (event.type)
            {
            case application::event_type_t::mouse_move:
                // Too chatty for a log - but while a drag from another application is over the
                // window it is the question: drop_position is the only event that is promised
                // to say where such a drag is, and whether a mouse_move arrives beside it is
                // the platform's to say. On macOS none should.
                if (outside_drag)
                {
                    log_info("mouse_move %.0f, %.0f - with a drag from another application over the window", event.x, event.y);
                }
                break;
            case application::event_type_t::finger_move:
                break; // too chatty for a log
            // A drag from another application, as the events tell it. What it carries they say
            // only at the drop - file_dropped once a file, or text_dropped once with the whole
            // text - and a drag that leaves, or that the OS cancels, is a drop_complete with
            // nothing dropped before it. Window 0 is no window: a drop on the application's icon.
            case application::event_type_t::drop_begin:
                outside_drag = application::is_valid(event.window);
                log_info("drop_begin (window %u)%s", handle_index(event.window.handle), outside_drag ? "" : " - no window: on the application's icon, or a file opened with it");
                break;
            case application::event_type_t::drop_position:
                drop_moves++;
                drop_at = {event.x, event.y};
                break;
            case application::event_type_t::file_dropped:
                log_info("file_dropped '%s' (window %u)", event.text, handle_index(event.window.handle)); // temporary-allocated, valid this frame
                break;
            case application::event_type_t::text_dropped:
                log_info("text_dropped %zu byte(s) (window %u): '%s'", strlen(event.text), handle_index(event.window.handle), event.text);
                break;
            case application::event_type_t::drop_complete:
                outside_drag = false;
                log_info("drop_complete (window %u)", handle_index(event.window.handle));
                break;
            case application::event_type_t::mouse_wheel:
                // What the count is for: the same event arrives from a mouse and from two fingers
                // on a pad, and only the pad has fingers on it to say which. The source is the
                // platform's own answer where it gives one (macOS): a mouse's wheel says notched,
                // a trackpad's swipe and a Magic Mouse say continuous - and after an SDL bump,
                // `unknown` here from either is the sign the watch no longer recognises SDL's wheel
                // event (application/events.cpp, _sdl_wheel_deltas). And how far: a swipe's line
                // says the points the OS asked for, which is what a scroll container moves by -
                // ten times the delta beside them, give or take a float's last place, and never
                // made of it. A mouse's notch says none: a notch is the ui's own forty-eight.
                // And where in a swipe: the fingers or the glide, and which swipe - a mouse's
                // notch says no swipe, and so does every event on a platform that does not say.
                if (event.wheel_has_points)
                {
                    log_info("mouse_wheel %.2f, %.2f %s, %.1f, %.1f points, %s of swipe %llu (%u finger(s) on the trackpad)", event.delta_x, event.delta_y, _wheel_source_name(event.wheel_source),
                             event.wheel_points_x, event.wheel_points_y, _wheel_phase_name(event.wheel_phase), (unsigned long long)event.wheel_gesture,
                             application::finger_count(application::touch_device_t::indirect_absolute));
                }
                else
                {
                    log_info("mouse_wheel %.2f, %.2f %s, no points said, %s of swipe %llu (%u finger(s) on the trackpad)", event.delta_x, event.delta_y, _wheel_source_name(event.wheel_source),
                             _wheel_phase_name(event.wheel_phase), (unsigned long long)event.wheel_gesture, application::finger_count(application::touch_device_t::indirect_absolute));
                }
                break;
            case application::event_type_t::pinch_update:
                log_info("pinch_update x%.3f (net this frame x%.3f)", event.pinch_scale, application::pinch_scale(window));
                break;
            case application::event_type_t::finger_down:
            case application::event_type_t::finger_up:
                log_info("%s finger %llu at %.3f, %.3f pressure %.2f (%u down)", _event_name(event.type),
                         (unsigned long long)event.finger_id, event.x, event.y, event.pressure, application::finger_count());
                break;
            case application::event_type_t::key_down:
            case application::event_type_t::key_up:
                log_info("%s key %u modifiers 0x%x%s (window %u)", _event_name(event.type), (uint32_t)event.key, event.modifiers, event.repeat ? " (repeat)" : "", handle_index(event.window.handle));
                break;
            case application::event_type_t::text_input:
                log_info("%s '%s'", _event_name(event.type), event.text); // temporary-allocated, valid this frame
                break;
            case application::event_type_t::mouse_down:
            case application::event_type_t::mouse_up:
                log_info("%s button %u at %.0f, %.0f (%u clicks)", _event_name(event.type), (uint32_t)event.button, event.x, event.y, event.clicks);
                break;
            case application::event_type_t::window_resized:
                log_info("window_resized %d x %d", event.width, event.height);
                break;
            case application::event_type_t::activity_changed:
                log_info("activity_changed: %s", event.activity == application::activity_t::foreground ? "foreground" : event.activity == application::activity_t::background ? "background"
                                                                                                                                                                              : "unseen");
                break;
            default:
                log_info("%s", _event_name(event.type));
                break;
            }
        }
        _log_drop_positions(&drop_moves, drop_at);
        // The swipe as it is now, said where it moved: the touch before any wheel event, the lift
        // and the glide's end after the last - none of which is a wheel event, SDL dropping a
        // scroll that travels nowhere. Asked once a frame, so a touch and a lift inside one frame
        // are one line, the number moved and the fingers already off.
        application::wheel_gesture_t swipe_now = application::wheel_gesture();
        if (swipe_now.serial != swipe_said.serial || swipe_now.phase != swipe_said.phase)
        {
            log_info("swipe %llu: %s", (unsigned long long)swipe_now.serial, swipe_now.phase == application::wheel_phase_t::fingers ? "fingers on the pad" : swipe_now.phase == application::wheel_phase_t::glide ? "gliding"
                                                                                                                                                                                                                  : "over");
            swipe_said = swipe_now;
        }

        // ---- the menu a pad walks ---------------------------------------------------------
        ui::builder_t panel_frame = ui::begin(panel);
        ui::begin_box(panel_frame, {.width = ui::grow(), .height = ui::grow(), .direction = ui::direction_t::column, .padding = ui::edges(16.0f)});
        ui::begin_box(panel_frame, {.id = "menu", .width = ui::fixed(220.0f), .gap = ui::points(6.0f), .padding = ui::edges(12.0f), .style = {.fill = ui::solid({0.0f, 0.0f, 0.0f, 0.55f}), .corner_radius = ui::corners(8.0f)}});
        ui::text(panel_frame, "Pad menu");
        static const char *const ROWS[] = {"New game", "Continue", "Options", "Quit"};
        for (uint32_t row = 0; row < PYCO_COUNT_OF(ROWS); row++)
        {
            if (ui::button(panel_frame, ROWS[row], {.width = 190.0f}))
            {
                log_info("menu: '%s' chosen (last input: %s)", ROWS[row], ui::last_input(panel) == ui::input_source_t::gamepad ? "gamepad" : "keyboard or pointer");
            }
        }
        // A row that takes a button of its own. `pad_buttons` is the one door a component gets,
        // and it needs an item to be declared on - which is why this row is an item rather than a
        // ui::button: the library's own controls take no pad button, and the game family
        // declares its own items exactly like this. South and east are never in such a list: they
        // are the core's, and declaring either is a frame diagnostic.
        ui::item_t marked = ui::item(panel_frame, {.id = "Marked row", .width = ui::grow(), .height = ui::fixed(28.0f), .align_x = ui::alignment_t::center, .align_y = ui::alignment_t::center, .style = {.fill = ui::solid({1.0f, 1.0f, 1.0f, 0.10f}), .corner_radius = ui::corners(4.0f)}},
                                     {.tab_stop = true, .pad_buttons = MARK_BUTTONS, .pad_button_count = (uint32_t)PYCO_COUNT_OF(MARK_BUTTONS)});
        ui::text(panel_frame, marked.focused ? "Marked row  (press north)" : "Marked row");
        if (marked.pad_pressed)
        {
            log_info("menu: north on the marked row, through pad_buttons");
        }
        // ---- a drag from another application, as the ui shows it ---------------------------
        // `ui::drag_payload` answers such a drag as it answers one of the app's own: from the
        // first frame that sees it (`began`) through the frame it ends in (`ended`), which is
        // the frame that reports its drop. So a zone declared only while it answers is declared
        // in the frame of its own drop, and reads it - the first thing an app writes with this.
        const ui::drag_payload_t *payload = ui::drag_payload(panel_frame);
        bool outside = payload && payload->external;
        ui::text_muted(panel_frame, outside ? (payload->ended ? "From outside: ended" : "From outside: in view") : (outside_drag ? "From outside: over the window, not known until it is dropped" : "From outside: nothing"),
                       {.wrap = pyco::text::wrap_t::word, .width = ui::grow()});
        ui::end_box(panel_frame);
        if (outside)
        {
            if (payload->began)
            {
                log_info("ui: a drag from another application is in view - %u thing(s), %u format(s), the first '%s', allowing 0x%x", payload->count, payload->format_count,
                         payload->format_count ? payload->formats[0] : "", payload->operations);
                const void *carried = nullptr;
                size_t carried_size = 0;
                if (payload->format_count && ui::drag_data(panel_frame, payload->formats[0], &carried, &carried_size))
                {
                    _log_carried("it carries", payload->formats[0], carried, carried_size);
                }
            }
            static const char *const TAKES[] = {application::FORMAT_FILES, application::FORMAT_TEXT};
            static const ui::drop_target_t takes = {TAKES, (uint32_t)PYCO_COUNT_OF(TAKES), application::DROP_COPY};
            ui::item_t zone = ui::begin_item(panel_frame,
                                             {.id = "drop zone", .width = ui::percent(1.0f), .height = ui::percent(1.0f), .position = ui::position_t::absolute, .align_x = ui::alignment_t::center, .align_y = ui::alignment_t::center, .style = {.fill = ui::solid({0.2f, 0.5f, 1.0f, 0.12f})}},
                                             {.drop_target = &takes});
            ui::text(panel_frame, zone.drag_over ? "Let go to drop it here" : "Drop files or text here");
            ui::end_box(panel_frame);
            if (zone.dropped)
            {
                _log_carried(zone.drop.operation == application::DROP_LINK ? "the zone took, as a link," : "the zone took, as a copy,", zone.drop.format, zone.drop.data, zone.drop.size);
            }
            if (payload->ended)
            {
                log_info("ui: it ended - %s", payload->operation ? "taken" : "nothing took it: it left the window, or the OS cancelled it");
            }
        }
        ui::end_box(panel_frame);
        ui::end(panel_frame);
        if (ui::last_input(panel) != source_before)
        {
            static const char *const SOURCES[] = {"none", "pointer", "keyboard", "gamepad"};
            source_before = ui::last_input(panel);
            log_info("last_input -> %s", SOURCES[(uint32_t)source_before]);
        }

        graphics::commands_t frame = graphics::begin_frame(gpu);
        if (!handle_is_valid(frame.handle))
        {
            continue;
        }
        if (graphics::begin_window(frame, window))
        {
            input_shader::quad uniforms = {};
            uniforms.position = position;
            uniforms.size = {size * (float32_t)height / (float32_t)width, size};
            uniforms.color = {0.3f + flash, 0.7f, 1.0f - flash * 0.5f, 1.0f};
            graphics::pass_description_t pass = {};
            pass.color_targets[0].clear = relative ? color(0.2f, 0.1f, 0.1f) : color(0.1f, 0.1f, 0.12f);
            graphics::begin_pass(frame, pass);
            graphics::apply_pipeline(frame, pipeline);
            graphics::apply_bindings(frame, {});
            graphics::apply_uniforms(frame, graphics::shader_stage_t::vertex, input_shader::quad_SLOT, &uniforms, sizeof(uniforms));
            graphics::apply_uniforms(frame, graphics::shader_stage_t::fragment, input_shader::quad_SLOT, &uniforms, sizeof(uniforms));
            graphics::draw(frame, 0, 6);
            graphics::end_pass(frame);
            ui::render(panel, frame); // its own pass over the backbuffer, after the scene
            graphics::end_window(frame);
        }
        graphics::end_frame(frame);
    }

    ui::destroy(panel);
    graphics::destroy(gpu, pipeline);
    graphics::destroy(gpu, shader);
    graphics::destroy(gpu);
    application::destroy(window);
    application::shutdown();
    return 0;
}
