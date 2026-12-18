// menu_bar - an app's own menu bar: a File, an Edit, a Window and a Help menu described every frame, a note
// field Edit's roles reach as its own keys do, and what was chosen said under it. On macOS the bar is the system's own;
// elsewhere none is shown yet.
//   File > New Note (Cmd N)         the field emptied
//   File > Shout (Shift Cmd U)      the note in capitals - disabled while the note is empty
//   File > Show Count (Cmd K)       a checkmark: the note's length shown or not
//   File > Settings... (Cmd ,)      the settings role: placed in the app menu, said here
//   Edit > Undo ... Select All      the roles: handed to the focused field as its own keys
//   Window, Help                    the system's menus; Help > About menu_bar the about role
// A shortcut the bar holds is answered once: the field never also hears Cmd N.
//
//   menu_bar                        the window (the software backend: no graphics device)
//   menu_bar --selftest             hidden: the bar set every frame, an item's state moved and given back, a label
//                                   changed and given back, nothing chosen, nothing leaked, and at rest after; exit 0
//                                   on pass. What only a person can do - choose by the pointer, press a shortcut, copy
//                                   from the note - is checked by hand.

#include "pyco_base.h"
#include <stdio.h>
#include <string.h>

using namespace pyco;

constexpr float32_t FIELD_WIDTH = 320.0f; // points

// The items' ids, the app's own, never 0: what menu_chosen says.
enum : uint64_t
{
    NEW_NOTE = 1,
    SHOUT,
    SHOW_COUNT,
    SETTINGS,
    QUIT,
    UNDO,
    REDO,
    CUT,
    COPY,
    PASTE,
    SELECT_ALL,
    ABOUT,
};

struct app_t
{
    application::window_t window;
    ui::context_t panel;
    char note[256];
    bool show_count;
    const char *new_note_label; // the selftest changes it, as a shape change, and gives it back
    char chosen[128];           // what was chosen last, said under the note
    uint32_t chosen_count;      // ... and how many choices came: the selftest chooses nothing
    // --selftest
    bool selftest;
    bool failed;
    application::rest_t rest;
    bool resting;
};

static const char *_role_name(application::menu_role_t role)
{
    switch (role)
    {
    case application::menu_role_t::none:
        return "an item of the app's";
    case application::menu_role_t::undo:
    case application::menu_role_t::redo:
    case application::menu_role_t::cut:
    case application::menu_role_t::copy:
    case application::menu_role_t::paste:
    case application::menu_role_t::select_all:
        return "Edit's role, handed to the note as its key";
    case application::menu_role_t::about:
    case application::menu_role_t::settings:
    case application::menu_role_t::quit:
        return "the app menu's place";
    case application::menu_role_t::window:
    case application::menu_role_t::help:
        return "a system menu";
    }
    return "";
}

// The bar, described in full every frame: the description is compared, and the OS's bar touched only where it moved.
static void _menu_bar(app_t *app)
{
    const application::menu_item_t file[] = {
        {.id = NEW_NOTE, .label = app->new_note_label, .key = application::key_t::n, .modifiers = application::MODIFIER_SUPER},
        {.id = SHOUT, .label = "Shout", .key = application::key_t::u, .modifiers = application::MODIFIER_SHIFT | application::MODIFIER_SUPER, .disabled = app->note[0] == 0},
        {.id = SHOW_COUNT, .label = "Show Count", .key = application::key_t::k, .modifiers = application::MODIFIER_SUPER, .checked = app->show_count},
        {.separator = true},
        {.id = SETTINGS, .label = "Settings...", .key = application::key_t::comma, .modifiers = application::MODIFIER_SUPER, .role = application::menu_role_t::settings},
        {.id = QUIT, .label = "Quit menu_bar", .key = application::key_t::q, .modifiers = application::MODIFIER_SUPER, .role = application::menu_role_t::quit},
    };
    const application::menu_item_t edit[] = {
        {.id = UNDO, .label = "Undo", .key = application::key_t::z, .modifiers = application::MODIFIER_SUPER, .role = application::menu_role_t::undo},
        {.id = REDO, .label = "Redo", .key = application::key_t::z, .modifiers = application::MODIFIER_SHIFT | application::MODIFIER_SUPER, .role = application::menu_role_t::redo},
        {.separator = true},
        {.id = CUT, .label = "Cut", .key = application::key_t::x, .modifiers = application::MODIFIER_SUPER, .role = application::menu_role_t::cut},
        {.id = COPY, .label = "Copy", .key = application::key_t::c, .modifiers = application::MODIFIER_SUPER, .role = application::menu_role_t::copy},
        {.id = PASTE, .label = "Paste", .key = application::key_t::v, .modifiers = application::MODIFIER_SUPER, .role = application::menu_role_t::paste},
        {.id = SELECT_ALL, .label = "Select All", .key = application::key_t::a, .modifiers = application::MODIFIER_SUPER, .role = application::menu_role_t::select_all},
    };
    const application::menu_item_t help[] = {{.id = ABOUT, .label = "About menu_bar", .role = application::menu_role_t::about}};
    const application::menu_t menus[] = {
        {.title = "File", .items = file, .item_count = PYCO_COUNT_OF(file)},
        {.title = "Edit", .items = edit, .item_count = PYCO_COUNT_OF(edit)},
        {.title = "Window", .role = application::menu_role_t::window},
        {.title = "Help", .items = help, .item_count = PYCO_COUNT_OF(help), .role = application::menu_role_t::help},
    };
    application::set_menu_bar({.menus = menus, .menu_count = PYCO_COUNT_OF(menus)});
}

// What was chosen: the app's own items acted on here; Edit's roles the ui's, which has handed them to the note already.
static void _chosen(app_t *app, const application::event_t &event)
{
    switch (event.menu_item)
    {
    case NEW_NOTE:
        app->note[0] = 0;
        break;
    case SHOUT:
        for (char *at = app->note; *at; at++)
        {
            *at = (*at >= 'a' && *at <= 'z') ? (char)(*at - 'a' + 'A') : *at;
        }
        break;
    case SHOW_COUNT:
        app->show_count = !app->show_count;
        break;
    default:
        break;
    }
    snprintf(app->chosen, sizeof(app->chosen), "chosen: item %llu - %s", (unsigned long long)event.menu_item, _role_name(event.menu_role));
    app->chosen_count++;
}

// --selftest: the script by frame - an item's state moved and given back, its label changed and given back - then the
// program left alone until it is at rest, or still asking past the rest window.
static void _selftest_step(app_t *app)
{
    uint64_t frame = application::frame_index();
    if (frame == 5 || frame == 10)
    {
        app->show_count = frame == 5; // the state alone: the item where it stands
    }
    if (frame == 15 || frame == 20)
    {
        app->new_note_label = frame == 15 ? "New Empty Note" : "New Note"; // the shape: the bar made again
    }
    if (frame == 25)
    {
        application::rest_begin(&app->rest);
        app->resting = true;
    }
}

static void _selftest_judge(app_t *app)
{
    if (!app->resting)
    {
        return;
    }
    application::rest_verdict_t verdict = application::rest_judge(&app->rest, ui::next_frame(app->panel));
    if (verdict == application::rest_verdict_t::waiting)
    {
        return;
    }
    const char *said = application::rest_describe(app->rest, allocator_temporary());
    if (verdict == application::rest_verdict_t::not_at_rest)
    {
        log_error("menu_bar selftest: NOT AT REST - still asking after %.1f s: %s", app->rest.held, said);
        app->failed = true;
    }
    else
    {
        log_info("menu_bar selftest: at rest, %.3f s - %s", app->rest.held, said);
    }
    if (app->chosen_count != 0 || app->show_count || strcmp(app->new_note_label, "New Note") != 0)
    {
        log_error("menu_bar selftest: an item was chosen with nobody to choose it, or the script's changes were not given back");
        app->failed = true;
    }
    app->resting = false;
    application::request_quit();
}

static void frame(void *user_data)
{
    app_t *app = (app_t *)user_data;
    if (app->selftest)
    {
        _selftest_step(app);
    }
    for (uint32_t index = 0; index < application::event_count(); index++)
    {
        const application::event_t &event = application::events()[index];
        if (event.type == application::event_type_t::menu_chosen)
        {
            _chosen(app, event);
        }
    }
    _menu_bar(app);

    ui::builder_t panel = ui::begin(app->panel);
    ui::begin_box(panel, {.width = ui::grow(), .height = ui::grow(), .padding = ui::edges(16.0f), .gap = ui::points(8.0f)});
    ui::text(panel, "The note - Edit's items and their shortcuts reach it as its own keys do:");
    ui::text_field(panel, "##note", app->note, sizeof(app->note), {.width = FIELD_WIDTH, .auto_focus = true});
    if (app->show_count)
    {
        ui::text_muted(panel, ui::format(panel, "%u character(s)", (uint32_t)strlen(app->note)));
    }
    ui::text_muted(panel, app->chosen[0] ? app->chosen : "nothing chosen yet");
    ui::end_box(panel);
    color_t ground = ui::theme(panel).background;
    ui::end(panel);
    ui::present(app->panel, ground);

    if (app->selftest)
    {
        _selftest_judge(app);
    }
}

int main(int argument_count, char **arguments)
{
    app_t app = {};
    app.new_note_label = "New Note";
    for (int index = 1; index < argument_count; index++)
    {
        app.selftest = app.selftest || strcmp(arguments[index], "--selftest") == 0;
    }
    // Every allocation on a tracking allocator in a selftest: the bar's table and the ui's given back at the end.
    tracking_allocator_t tracking = {};
    allocator_t tracked = {};
    allocator_t *allocator = nullptr;
    if (app.selftest)
    {
        tracking_init(&tracking);
        tracked = tracking_allocator(&tracking);
        allocator = &tracked;
    }
    if (!application::init({.allocator = allocator, .no_gamepads = true})) // a tool takes no gamepad (decision 8)
    {
        log_error("%s", error());
        return 1;
    }
    app.window = application::make_window({.title = "pyco base - menu_bar", .width = 560, .height = 240, .hidden = app.selftest});
    app.panel = ui::create({.allocator = allocator, .window = app.window}); // no graphics context: the software backend presents the window
    if (!application::is_valid(app.window) || !ui::is_valid(app.panel))
    {
        log_error("%s", error());
        return 1;
    }
    if (app.selftest)
    {
        // every level held to a cap, so the frames come whatever the program asks and the rest is judged on them
        application::set_pacing({.foreground = application::pacing_capped(60.0f), .background = application::pacing_capped(60.0f), .unseen = application::pacing_capped(60.0f)});
    }
    else
    {
        application::set_pacing({.foreground = application::pacing_on_demand(), .background = application::pacing_on_demand(), .unseen = application::pacing_on_demand()});
    }
    application::run(frame, &app);

    ui::destroy(app.panel);
    application::destroy(app.window);
    application::shutdown(); // the platform's own bar given back
    if (app.selftest)
    {
        tracking_stats_t stats = tracking_stats(&tracking);
        bool clean = tracking_check(&tracking) && stats.live_count == 0;
        if (!clean)
        {
            tracking_report(&tracking, log_level_t::error);
        }
        tracking_free(&tracking);
        app.failed = app.failed || !clean;
        printf("menu_bar selftest: %s\n", app.failed ? "FAIL" : "pass");
    }
    return app.failed ? 1 : 0;
}
