// files - the filesystem module: well-known directories, a directory browser built on
// filesystem::list, reading a file, native open / save / folder dialogs (delivered on
// the main thread inside the loop's pump) and the clipboard. The listing is the ui core's
// table view: two columns, a selection and a double-click that opens a directory.
// --screenshot out.png --frames N saves frame N and quits. --rest leaves it alone on a hidden
// window until it asks for nothing, and exits 1 if it does not.
//
// A tool on `application::run`, at rest until there is a reason to draw: what it shows moves only
// with input, a dialog's answer or the clipboard changing, and each of those brings its frame.

#include "pyco_base.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

using namespace pyco;

// The listing's two columns, by stable id: a table's column ids are the caller's and are
// never indices. A row id is the entry's index plus one, since 0 means "no row".
constexpr uint64_t COLUMN_NAME = 1;
constexpr uint64_t COLUMN_SIZE = 2;

// Text options this example reuses, so the calls stay one line each.
static const ui::text_options_t WRAPPED = {.wrap = text::wrap_t::word};

struct browser_t
{
    allocator_t *allocator;
    char directory[filesystem::MAXIMUM_PATH];
    list_t<filesystem::entry_t> entries;
    char selected[filesystem::MAXIMUM_PATH];
    filesystem::path_info_t selected_info;
    char preview[512];
    char dialog_result[1024];
    uint32_t clipboard_updates;
    char pasted[512];
};

// The cell pull: the table asks only for the rows it is about to draw, so nothing is copied
// or stored and the listing costs a screenful however long it is.
static void entry_cell(void *user_data, uint32_t row_index, uint64_t row_id, uint64_t column_id, ui::table_cell_t *out_cell)
{
    PYCO_UNUSED(row_id);
    const browser_t *browser = (const browser_t *)user_data;
    if (row_index >= browser->entries.length)
    {
        return;
    }
    const filesystem::entry_t *entry = &browser->entries.data[row_index];
    bool is_directory = entry->kind == filesystem::path_kind_t::directory;
    if (column_id == COLUMN_NAME)
    {
        out_cell->text = string_format(allocator_temporary(), "%.*s%s", (int)entry->name.length, entry->name.data, is_directory ? "/" : "");
    }
    else if (!is_directory)
    {
        out_cell->text = string_format(allocator_temporary(), "%llu bytes", (unsigned long long)entry->size);
        out_cell->dimmed = true;
    }
}

static char *entry_path(const browser_t *browser, uint64_t row_id)
{
    return filesystem::path_join(allocator_temporary(), string(browser->directory), browser->entries.data[row_id - 1].name);
}

static void free_entries(browser_t *browser)
{
    filesystem::free_entries(browser->allocator, &browser->entries);
}

static void browse(browser_t *browser, const char *directory)
{
    char *normalized = filesystem::path_normalize(allocator_temporary(), string(directory));
    snprintf(browser->directory, sizeof(browser->directory), "%s", normalized);
    free_entries(browser);
    if (!filesystem::list(browser->allocator, browser->directory, &browser->entries))
    {
        snprintf(browser->dialog_result, sizeof(browser->dialog_result), "%s", error());
    }
}

static void select_file(browser_t *browser, const char *path)
{
    snprintf(browser->selected, sizeof(browser->selected), "%s", path);
    browser->preview[0] = 0;
    if (!filesystem::info(path, &browser->selected_info))
    {
        return;
    }
    if (browser->selected_info.kind != filesystem::path_kind_t::file)
    {
        return;
    }
    void *data = nullptr;
    size_t size = 0;
    if (filesystem::read(allocator_temporary(), path, &data, &size)) // whole file, one allocation, 0-terminated
    {
        size_t shown = size < sizeof(browser->preview) - 1 ? size : sizeof(browser->preview) - 1;
        memcpy(browser->preview, data, shown);
        browser->preview[shown] = 0;
        for (size_t byte_index = 0; byte_index < shown; byte_index++) // keep the preview printable
        {
            if ((uint8_t)browser->preview[byte_index] < 32 && browser->preview[byte_index] != '\n' && browser->preview[byte_index] != '\t')
            {
                browser->preview[byte_index] = '.';
            }
        }
    }
}

// Dialog results arrive here on the main thread; paths are valid during the callback only.
static void on_dialog(void *user_data, const char *const *paths, uint32_t path_count)
{
    browser_t *browser = (browser_t *)user_data;
    if (path_count == 0)
    {
        snprintf(browser->dialog_result, sizeof(browser->dialog_result), "dialog cancelled");
        return;
    }
    snprintf(browser->dialog_result, sizeof(browser->dialog_result), "%u path(s): %s%s", path_count, paths[0], path_count > 1 ? " ..." : "");
    filesystem::path_info_t path_info;
    if (filesystem::info(paths[0], &path_info) && path_info.kind == filesystem::path_kind_t::directory)
    {
        browse(browser, paths[0]);
    }
    else if (path_info.kind == filesystem::path_kind_t::file)
    {
        select_file(browser, paths[0]);
        browse(browser, string_format(allocator_temporary(), "%.*s", (int)filesystem::path_directory(string(paths[0])).length, paths[0]));
    }
    else
    {
        log_info("files: dialog chose '%s' (does not exist yet)", paths[0]);
    }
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
                          .width = ui::fixed(620.0f),
                          .height = ui::fixed(600.0f),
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

// A row of controls, which is what ImGui::SameLine made of the two calls either side of it.
static void _begin_row(ui::builder_t frame, const char *id)
{
    ui::begin_box(frame, {.id = id, .direction = ui::direction_t::row, .gap = ui::points(6.0f)});
}

static void _end_row(ui::builder_t frame)
{
    ui::end_box(frame);
}

static const filesystem::dialog_filter_t FILTERS[] = {{"Images", "png;bmp"}, {"Shaders", "psl"}, {"Everything", "*"}};

// --rest: the program left alone, which is the check that a tool at rest asks for nothing.
// Its window is hidden and every level held to sixty a second, so its frames come whatever
// it asks; `application::rest_judge` says when it is at rest - a frame with nothing for the
// app, and nothing asked within REST_WINDOW by its context or by the loop, a time further off a
// deadline - and still asking after REST_WINDOW it says what asked and what it was showing, and
// exits 1. Which ui asker asked is the inspector's Timing pane's to say (--inspect, on a shown window).

struct rest_walk_t
{
    bool active;
    bool failed;
    application::rest_t state; // the state judged: one, the program left alone
};

// One frame of the walk, after the frame was drawn: at rest, still asking past the window, or
// neither yet. `showing` is the tool's own word for what it has on screen.
static void _rest_step(rest_walk_t *rest, ui::context_t panel, const char *showing)
{
    if (!rest->active)
    {
        return;
    }
    application::rest_verdict_t verdict = application::rest_judge(&rest->state, ui::next_frame(panel));
    if (verdict == application::rest_verdict_t::waiting)
    {
        return;
    }
    const char *said = application::rest_describe(rest->state, allocator_temporary());
    if (verdict == application::rest_verdict_t::at_rest)
    {
        printf("files --rest: at rest, %.3f s - %s\n", rest->state.held, said);
    }
    else
    {
        printf("files --rest: NOT AT REST - still asking after %.1f s: %s, showing %s; --inspect says who asks\n", rest->state.held, said, showing);
        rest->failed = true;
    }
    rest->active = false;
    application::request_quit();
}

// What the frame reads: the frame is a function `run` calls, so what was `main`'s is a struct's.
struct app_t
{
    application::window_t window;
    graphics::context_t gpu;
    ui::context_t panel;
    browser_t browser;
    char *preferences;
    char *current;
    // The table's own state (selection, the cursor, column widths) and the row ids it is given.
    // Rows are the caller's array in display order; the table never copies or sorts them.
    ui::table_t listing_table;
    list_t<uint64_t> rows;
    const char *screenshot_path;
    uint32_t screenshot_frame;
    rest_walk_t rest;
};

static void _frame(void *user_data)
{
    app_t *app = (app_t *)user_data;
    application::window_t window = app->window;
    graphics::context_t gpu = app->gpu;
    ui::context_t panel = app->panel;
    browser_t &browser = app->browser;
    if (application::key_pressed(window, application::key_t::escape) && !ui::wants_keyboard(panel))
    {
        application::request_quit();
    }
    for (uint32_t event_index = 0; event_index < application::event_count(); event_index++)
    {
        if (application::events()[event_index].type == application::event_type_t::clipboard_updated)
        {
            browser.clipboard_updates++;
        }
    }

    graphics::commands_t frame = graphics::begin_frame(gpu);
    if (!handle_is_valid(frame.handle))
    {
        return;
    }
    if (graphics::begin_window(frame, window))
    {
        ui::builder_t panel_frame = ui::begin(panel);
        _begin_readout(panel_frame, "files");
        ui::text(panel_frame, ui::format(panel_frame, "base path:        %s", filesystem::base_path()), {.style = {.text = ui::solid(ui::theme(panel_frame).text_muted)}});
        ui::text(panel_frame, ui::format(panel_frame, "preferences path: %s", app->preferences ? app->preferences : "?"), {.style = {.text = ui::solid(ui::theme(panel_frame).text_muted)}});
        ui::text(panel_frame, ui::format(panel_frame, "current directory: %s", app->current ? app->current : "?"), {.style = {.text = ui::solid(ui::theme(panel_frame).text_muted)}});
        ui::separator(panel_frame);

        // ---- dialogs and clipboard ----
        _begin_row(panel_frame, "dialogs");
        if (ui::button(panel_frame, "Open file..."))
        {
            filesystem::show_open_file_dialog({.window = window, .default_path = browser.directory, .filters = FILTERS, .filter_count = PYCO_COUNT_OF(FILTERS)}, on_dialog, &browser);
        }
        if (ui::button(panel_frame, "Open many..."))
        {
            filesystem::show_open_file_dialog({.window = window, .default_path = browser.directory, .allow_many = true}, on_dialog, &browser);
        }
        if (ui::button(panel_frame, "Save as..."))
        {
            filesystem::show_save_file_dialog({.window = window, .default_path = browser.directory, .filters = FILTERS, .filter_count = 1}, on_dialog, &browser);
        }
        if (ui::button(panel_frame, "Open folder..."))
        {
            filesystem::show_open_folder_dialog({.window = window, .default_path = browser.directory}, on_dialog, &browser);
        }
        _end_row(panel_frame);
        ui::text(panel_frame, ui::format(panel_frame, "last dialog: %s", browser.dialog_result[0] ? browser.dialog_result : "-"), WRAPPED);

        _begin_row(panel_frame, "clipboard");
        if (ui::button(panel_frame, "Copy selected path"))
        {
            application::set_clipboard_text(browser.selected[0] ? browser.selected : browser.directory);
        }
        if (ui::button(panel_frame, "Paste"))
        {
            snprintf(browser.pasted, sizeof(browser.pasted), "%s", application::clipboard_text()); // temporary copy, valid this frame
        }
        ui::text(panel_frame, ui::format(panel_frame, "clipboard has text: %s, updates seen: %u", application::has_clipboard_text() ? "yes" : "no", browser.clipboard_updates));
        _end_row(panel_frame);
        ui::text(panel_frame, ui::format(panel_frame, "pasted: %s", browser.pasted[0] ? browser.pasted : "-"), WRAPPED);
        ui::separator(panel_frame);

        // ---- browser ----
        // The listing is a table, which is what the imgui version drew by hand out of a
        // Selectable and a SameLine at 360: two columns, a selection and a double-click.
        // This row grows, unlike the button rows: a field asks to grow into the room it is
        // given, and a grow child of a `fit` box measures as its minimum - which is nothing.
        ui::begin_box(panel_frame, {.id = "directory", .width = ui::grow(), .direction = ui::direction_t::row, .gap = ui::points(6.0f)});
        if (ui::text_field(panel_frame, "##directory", browser.directory, sizeof(browser.directory)).committed)
        {
            browse(&browser, browser.directory);
        }
        if (ui::button(panel_frame, "Up"))
        {
            string_t parent = filesystem::path_directory(string(browser.directory));
            if (parent.length)
            {
                browse(&browser, string_format(allocator_temporary(), "%.*s", (int)parent.length, parent.data));
            }
        }
        ui::end_box(panel_frame);
        static const ui::table_column_t COLUMNS[] = {
            {.id = COLUMN_NAME, .label = "name"},
            {.id = COLUMN_SIZE, .label = "size", .width = 130.0f, .right_aligned = true},
        };
        app->rows.length = 0;
        for (uint32_t entry_index = 0; entry_index < browser.entries.length; entry_index++)
        {
            list_push(&app->rows, (uint64_t)entry_index + 1); // a row id is 1-based: 0 is "no row"
        }
        ui::table_event_t listing = ui::table_view(panel_frame, &app->listing_table, COLUMNS, PYCO_COUNT_OF(COLUMNS), app->rows.data, app->rows.length,
                                                   {.height = 260.0f, .striped = true, .cell = entry_cell, .user_data = &browser});
        if (listing.selection_changed && app->listing_table.active)
        {
            select_file(&browser, entry_path(&browser, app->listing_table.active));
        }
        if (listing.activated)
        {
            const filesystem::entry_t *entry = &browser.entries.data[listing.activated - 1];
            char *full = entry_path(&browser, listing.activated);
            if (entry->kind == filesystem::path_kind_t::directory)
            {
                browse(&browser, full); // replaces the list, so nothing below reads it again
                ui::clear_table(&app->listing_table);
            }
            else
            {
                select_file(&browser, full);
            }
        }
        if (browser.selected[0])
        {
            string_t name = filesystem::path_file_name(string(browser.selected));
            string_t extension = filesystem::path_extension(string(browser.selected));
            ui::text(panel_frame, ui::format(panel_frame, "selected: %.*s  (extension '%.*s', %llu bytes)", (int)name.length, name.data, (int)extension.length, extension.data, (unsigned long long)browser.selected_info.size));
            ui::begin_box(panel_frame, {.id = "preview",
                                        .width = ui::grow(),
                                        .height = ui::grow(),
                                        .padding = ui::edges(8.0f, 6.0f),
                                        .overflow = ui::overflow_t::scroll,
                                        .scrollbars = true,
                                        .style = {.border = ui::solid(ui::theme(panel_frame).border), .border_width = ui::pixels(1.0f), .corner_radius = ui::corners(ui::theme(panel_frame).corner_radius)}});
            ui::text(panel_frame, browser.preview);
            ui::end_box(panel_frame);
        }
        _end_readout(panel_frame);
        ui::end(panel_frame);

        graphics::pass_description_t pass = {};
        pass.color_targets[0].clear = color(0.12f, 0.13f, 0.16f);
        graphics::begin_pass(frame, pass);
        graphics::end_pass(frame);
        ui::render(panel, frame);
        if (app->screenshot_path && application::frame_index() + 1 >= app->screenshot_frame)
        {
            graphics::screenshot(gpu, app->screenshot_path);
        }
        graphics::end_window(frame);
    }
    graphics::end_frame(frame);
    if (app->screenshot_path && application::frame_index() + 1 >= app->screenshot_frame)
    {
        application::request_quit();
    }
    _rest_step(&app->rest, panel, app->rest.active ? string_format(allocator_temporary(), "the directory %s", browser.directory) : "");
}

int main(int argument_count, char **arguments)
{
    static app_t app = {};
    app.screenshot_frame = 12;
    for (int index = 1; index < argument_count; index++)
    {
        if (strcmp(arguments[index], "--screenshot") == 0 && index + 1 < argument_count)
        {
            app.screenshot_path = arguments[++index];
        }
        else if (strcmp(arguments[index], "--frames") == 0 && index + 1 < argument_count)
        {
            app.screenshot_frame = (uint32_t)atoi(arguments[++index]);
        }
        else if (strcmp(arguments[index], "--rest") == 0)
        {
            app.rest.active = true;
        }
    }
    if (!application::init({.no_gamepads = true})) // a tool takes no gamepad (decision 8)
    {
        log_error("%s", error());
        return 1;
    }
    app.window = application::make_window({.title = "pyco base - files", .width = 960, .height = 640, .hidden = app.rest.active});
    app.gpu = graphics::create({.debug = true});
    if (!application::is_valid(app.window) || !graphics::is_valid(app.gpu) || !graphics::claim(app.gpu, app.window, {}))
    {
        log_error("%s", error());
        return 1;
    }
    app.panel = ui::create({.graphics = app.gpu, .window = app.window});
    if (!ui::is_valid(app.panel))
    {
        log_error("%s", error());
        return 1;
    }

    app.browser.allocator = application::allocator();
    list_init(&app.browser.entries, app.browser.allocator);
    app.preferences = filesystem::preferences_path(app.browser.allocator, "pyco", "files");
    app.current = filesystem::current_directory(app.browser.allocator);
    browse(&app.browser, filesystem::base_path());
    app.listing_table = {.allocator = app.browser.allocator};
    list_init(&app.rows, app.browser.allocator);

    // At rest until there is a reason to draw, at every level. A run that counts
    // frames states none of its own and runs continuously (decision 9); --rest holds every level
    // to sixty a second, so its frames come whatever the program asks and its clock moves.
    if (app.rest.active)
    {
        application::set_pacing({.foreground = application::pacing_capped(60.0f), .background = application::pacing_capped(60.0f), .unseen = application::pacing_capped(60.0f)});
        application::rest_begin(&app.rest.state);
    }
    else if (!app.screenshot_path)
    {
        application::set_pacing({.foreground = application::pacing_on_demand(), .background = application::pacing_on_demand(), .unseen = application::pacing_on_demand()});
    }
    application::run(_frame, &app);

    free_entries(&app.browser);
    list_free(&app.browser.entries);
    free(app.browser.allocator, app.preferences);
    free(app.browser.allocator, app.current);
    list_free(&app.rows);
    ui::clear_table(&app.listing_table);
    ui::destroy(app.panel);
    graphics::destroy(app.gpu);
    application::destroy(app.window);
    application::shutdown();
    return app.rest.failed ? 1 : 0;
}
