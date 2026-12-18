// diagnostics - the tooling side of core: a tracking allocator under every pyco base
// context (live / peak / per-frame counters, leak report, canaries), log sinks (a ring
// buffer feeding an in-app console and a file in the preferences directory), a custom
// assert handler, and a seedable random generator. Escape quits; the exit code is 1 if
// anything leaked. --screenshot out.png --frames N saves frame N and quits. --rest leaves it
// alone on a hidden window until it asks for nothing, and exits 1 if it does not.
//
// A tool on `application::run`, at rest until there is a reason to draw - and a line logged by
// another thread is one: the console's own sink wakes the loop, and a worker that logs every half
// second (a toggle on the console, off at start) is what shows it with nobody touching the window.

#include "pyco_base.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

using namespace pyco;

struct block_t
{
    void *pointer;
    size_t size;
};

static void on_assert(void *user_data, const char *expression, const char *file, int32_t line)
{
    uint32_t *count = (uint32_t *)user_data;
    (*count)++;
    log_error("assert #%u: %s (%s:%d) - handled, continuing", *count, expression, file, line);
}

// A log level in the theme's own colors, so the console follows the preset like everything
// else on the panel.
static color_t level_color(ui::builder_t frame, log_level_t level)
{
    const ui::theme_t &tokens = ui::theme(frame);
    switch (level)
    {
    case log_level_t::debug:
        return tokens.text_muted;
    case log_level_t::warn:
        return tokens.warning;
    case log_level_t::error:
        return tokens.error;
    case log_level_t::info:
    default:
        return tokens.text;
    }
}

constexpr float32_t HISTOGRAM_HEIGHT = 90.0f; // points, as imgui's PlotHistogram was given
constexpr float32_t SCATTER_RADIUS = 70.0f;

// A titled card: what ImGui::Begin with a fixed position and size gave. Absolute, so the three
// of them are placed where the imgui windows were and neither moves the others.
static void _begin_card(ui::builder_t frame, const char *title, vector2_t at, vector2_t size)
{
    const ui::theme_t &tokens = ui::theme(frame);
    ui::begin_box(frame, {.id = title,
                          .width = ui::fixed(size.x),
                          .height = ui::fixed(size.y),
                          .gap = ui::points(4.0f),
                          .padding = ui::edges(12.0f, 10.0f),
                          .position = ui::position_t::absolute,
                          .offset = at,
                          .style = {.fill = ui::solid(tokens.background_raised),
                                    .border = ui::solid(tokens.border),
                                    .border_width = ui::pixels(1.0f),
                                    .corner_radius = ui::corners(tokens.corner_radius_large)}});
    ui::text(frame, title, {.style = {.text = ui::solid(tokens.text_muted)}});
    ui::separator(frame);
}

static void _end_card(ui::builder_t frame)
{
    ui::end_box(frame);
}

// A row of controls, which is what ImGui::SameLine made of the two calls either side of it.
static void _begin_row(ui::builder_t frame, const char *id)
{
    ui::begin_box(frame, {.id = id, .direction = ui::direction_t::row, .gap = ui::points(6.0f), .align_y = ui::alignment_t::center});
}

static void _end_row(ui::builder_t frame)
{
    ui::end_box(frame);
}

static ui::text_options_t _muted(ui::builder_t frame)
{
    return {.style = {.text = ui::solid(ui::theme(frame).text_muted)}};
}

// A histogram is a row of bars, so here it is a row of boxes: nothing is drawn and nothing is
// measured, the solver does both. `ceiling` is the value a full-height bar stands for.
static void _histogram(ui::builder_t frame, const char *id, const float32_t *values, uint32_t count, float32_t ceiling)
{
    const ui::theme_t &tokens = ui::theme(frame);
    ui::begin_box(frame, {.id = id,
                          .width = ui::grow(),
                          .height = ui::fixed(HISTOGRAM_HEIGHT),
                          .direction = ui::direction_t::row,
                          .gap = ui::points(2.0f),
                          .align_y = ui::alignment_t::end,
                          .style = {.fill = ui::solid(tokens.background_recessed), .corner_radius = ui::corners(tokens.corner_radius)}});
    for (uint32_t index = 0; index < count; index++)
    {
        float32_t bar = ceiling > 0.0f ? minimum(values[index] / ceiling, 1.0f) * HISTOGRAM_HEIGHT : 0.0f;
        ui::box(frame, {.key = index + 1, .width = ui::grow(), .height = ui::fixed(maximum(1.0f, bar)), .style = {.fill = ui::solid(tokens.accent)}});
    }
    ui::end_box(frame);
}

// Points in a disc, drawn by the app: one box of a known size, and the dots recorded into that
// element's own render buffer in its local space. A square with `pill()` corners is a circle,
// which is the whole of what a scatter plot needs from a renderer.
static void _scatter(ui::builder_t frame, const vector2_t *points, uint32_t count)
{
    const ui::theme_t &tokens = ui::theme(frame);
    float32_t extent = SCATTER_RADIUS * 2.0f + 10.0f;
    ui::element_t element = ui::box(frame, {.id = "scatter",
                                            .width = ui::fixed(extent),
                                            .height = ui::fixed(extent),
                                            .style = {.border = ui::solid(tokens.border), .border_width = ui::pixels(1.0f), .corner_radius = ui::pill()}});
    ui::render_buffer_t buffer = ui::element_render(frame, element);
    ui::style_t dot = {.fill = ui::solid(tokens.accent), .corner_radius = ui::pill()};
    for (uint32_t index = 0; index < count; index++)
    {
        vector2_t center = {extent * 0.5f + points[index].x * SCATTER_RADIUS, extent * 0.5f + points[index].y * SCATTER_RADIUS};
        ui::add_rect(buffer, {center.x - 2.0f, center.y - 2.0f, 4.0f, 4.0f}, dot);
    }
}

// ---- the console's own sink ----
// The ring takes a line from any thread - the worker below, or one of SDL's own - and a snapshot of
// it reads them all in one go under its lock. What the ring cannot do is wake the loop, the log
// being core's: so the sink the log calls is the ring's own write and then the wake, which is
// what brings a frame for a line nobody's hand made, the program being at rest until there is a
// reason to draw. A sink runs under the log's lock and must not log; the wake logs nothing.
static void _console_write(void *user_data, log_level_t level, const char *message)
{
    log_sink_t ring = log_ring_sink((log_ring_t *)user_data);
    ring.write(ring.user_data, level, message);
    application::wake();
}

// ---- a worker that logs ----
// A line every half second for as long as the toggle is on: a line nobody's hand made, which is
// what the console's wake is for. Off at start, so the program at rest is at rest.
struct talker_t
{
    atomic_int32_t running;
    thread_t thread;
};

static int32_t _talk(void *user_data)
{
    talker_t *talker = (talker_t *)user_data;
    uint32_t said = 0;
    while (atomic_load(&talker->running))
    {
        log_info("a line from a worker, #%u", ++said);
        for (uint32_t slept = 0; slept < 500 && atomic_load(&talker->running); slept += 50)
        {
            thread_sleep(50);
        }
    }
    return 0;
}

static void _talker_set(talker_t *talker, bool on)
{
    if (on && !is_valid(talker->thread))
    {
        atomic_store(&talker->running, 1);
        talker->thread = thread_create(_talk, talker, "diagnostics worker");
    }
    else if (!on && is_valid(talker->thread))
    {
        atomic_store(&talker->running, 0);
        thread_join(talker->thread);
        talker->thread = {};
    }
}

// --rest: the program left alone, which is the check that a tool at rest asks for nothing.
// Its window is hidden and every level held to sixty a second, so its frames come whatever
// it asks; `application::rest_judge` says when it is at rest - a frame with nothing for the
// app, and nothing asked within REST_WINDOW by its context or by the loop, a time further off a
// deadline - and still asking after REST_WINDOW it says what asked and what it was showing, and
// exits 1. Which ui asker asked is the inspector's Timing pane's to say (on a shown window).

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
        printf("diagnostics --rest: at rest, %.3f s - %s\n", rest->state.held, said);
    }
    else
    {
        printf("diagnostics --rest: NOT AT REST - still asking after %.1f s: %s, showing %s; --inspect says who asks\n", rest->state.held, said, showing);
        rest->failed = true;
    }
    rest->active = false;
    application::request_quit();
}

// What the frame reads: the frame is a function `run` calls, so what was `main`'s is a struct's.
struct app_t
{
    tracking_allocator_t *tracking;
    allocator_t *allocator;
    application::window_t window;
    graphics::context_t gpu;
    ui::context_t panel;
    log_ring_t ring;
    talker_t talker;
    bool talking;
    const char *log_path;
    random_t random;
    int32_t seed;
    float32_t histogram[6];
    uint32_t rolls;
    vector2_t scatter[256];
    uint32_t scatter_count;
    list_t<block_t> blocks;
    log_level_t console_minimum;
    bool console_follow;
    uint64_t last_sequence;
    char message[128];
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
    tracking_allocator_t &tracking = *app->tracking;
    allocator_t &allocator = *app->allocator;
    log_ring_t &ring = app->ring;
    random_t &random = app->random;
    int32_t &seed = app->seed;
    float32_t *histogram = app->histogram;
    uint32_t &rolls = app->rolls;
    vector2_t *scatter = app->scatter;
    uint32_t &scatter_count = app->scatter_count;
    list_t<block_t> &blocks = app->blocks;
    log_level_t &console_minimum = app->console_minimum;
    bool &console_follow = app->console_follow;
    uint64_t &last_sequence = app->last_sequence;
    char *message = app->message;
    const char *log_path = app->log_path;

    tracking_next_frame(&tracking); // _frame* counters cover this frame only
    if (application::key_pressed(window, application::key_t::escape) && !ui::wants_keyboard(panel))
    {
        application::request_quit();
    }

    graphics::commands_t frame = graphics::begin_frame(gpu);
    if (!handle_is_valid(frame.handle))
    {
        return;
    }
    if (graphics::begin_window(frame, window))
    {
        ui::builder_t panel_frame = ui::begin(panel);

        // ---- memory panel ----
        _begin_card(panel_frame, "memory (tracking allocator)", {20.0f, 20.0f}, {460.0f, 400.0f});
        tracking_stats_t stats = tracking_stats(&tracking);
        ui::text(panel_frame, ui::format(panel_frame, "live     %llu blocks, %llu bytes", (unsigned long long)stats.live_count, (unsigned long long)stats.live_bytes));
        ui::text(panel_frame, ui::format(panel_frame, "peak     %llu blocks, %llu bytes", (unsigned long long)stats.peak_count, (unsigned long long)stats.peak_bytes));
        ui::text(panel_frame, ui::format(panel_frame, "total    %llu allocations, %llu bytes", (unsigned long long)stats.total_count, (unsigned long long)stats.total_bytes));
        ui::text(panel_frame, ui::format(panel_frame, "frame    %llu allocations, %llu bytes, %llu frees", (unsigned long long)stats.frame_count, (unsigned long long)stats.frame_bytes, (unsigned long long)stats.frame_frees));
        ui::text(panel_frame, ui::format(panel_frame, "canary failures: %llu", (unsigned long long)stats.canary_failures));
        ui::separator(panel_frame);
        _begin_row(panel_frame, "blocks");
        if (ui::button(panel_frame, "allocate 4 KB"))
        {
            block_t block = {allocate(&allocator, 4096), 4096};
            list_push(&blocks, block);
        }
        if (ui::button(panel_frame, "free all") && blocks.length)
        {
            for (uint32_t block_index = 0; block_index < blocks.length; block_index++)
            {
                free(&allocator, blocks.data[block_index].pointer, blocks.data[block_index].size);
            }
            list_clear(&blocks);
        }
        ui::text(panel_frame, ui::format(panel_frame, "%u block(s) held", blocks.length));
        _end_row(panel_frame);
        _begin_row(panel_frame, "canary");
        if (ui::button(panel_frame, "overrun a block, then check"))
        {
            uint8_t *victim = (uint8_t *)allocate(&allocator, 32);
            victim[32] = 0xff; // one byte past the end: the trailing canary catches it
            tracking_check(&tracking);
            free(&allocator, victim, 32); // reported again here, then the block is gone
        }
        if (ui::button(panel_frame, "report to log"))
        {
            tracking_report(&tracking, log_level_t::info, 16);
        }
        _end_row(panel_frame);
        ui::text(panel_frame, "Scopes tag allocations: application / graphics / ui / diagnostics. The report lists live blocks largest first with their return address (symbolise with atos).", {.wrap = text::wrap_t::word, .width = ui::grow()});
        _end_card(panel_frame);

        // ---- random panel ----
        _begin_card(panel_frame, "random (PCG32)", {500.0f, 20.0f}, {460.0f, 400.0f});
        _begin_row(panel_frame, "seed");
        if (ui::number_field(panel_frame, "seed", &seed, {.step = 1.0, .width = 140.0f}).changed)
        {
            random_seed(&random, (uint64_t)seed);
            memset(histogram, 0, sizeof(app->histogram));
            rolls = 0;
            scatter_count = 0;
        }
        ui::text(panel_frame, "(same seed, same sequence)", _muted(panel_frame));
        _end_row(panel_frame);
        _begin_row(panel_frame, "rolls");
        if (ui::button(panel_frame, "roll 600 dice"))
        {
            for (uint32_t roll = 0; roll < 600; roll++)
            {
                histogram[random_range(&random, 1, 6) - 1] += 1.0f;
            }
            rolls += 600;
        }
        if (ui::button(panel_frame, "scatter 256 points"))
        {
            for (scatter_count = 0; scatter_count < PYCO_COUNT_OF(app->scatter); scatter_count++)
            {
                scatter[scatter_count] = random_unit_vector2(&random) * sqrtf(random_float(&random)); // uniform in the disc
            }
        }
        _end_row(panel_frame);
        ui::text(panel_frame, rolls ? ui::format(panel_frame, "%u rolls", rolls) : "no rolls yet", _muted(panel_frame));
        _histogram(panel_frame, "dice", histogram, 6, rolls ? (float32_t)rolls / 3.0f : 1.0f);
        ui::begin_box(panel_frame, {.id = "scatter row", .width = ui::grow(), .direction = ui::direction_t::row, .gap = ui::points(8.0f)});
        _scatter(panel_frame, scatter, scatter_count);
        ui::begin_box(panel_frame, {.id = "hashes", .width = ui::grow(), .gap = ui::points(4.0f)});
        ui::text(panel_frame, ui::format(panel_frame, "hash(7, seed)  = %u", random_hash_uint32(7, (uint64_t)seed)));
        ui::text(panel_frame, ui::format(panel_frame, "hash(8, seed)  = %u", random_hash_uint32(8, (uint64_t)seed)));
        ui::text(panel_frame, ui::format(panel_frame, "float          = %.4f", random_hash_float(9, (uint64_t)seed)));
        ui::text(panel_frame, "Stateless hashes give the same value for the same (index, seed) regardless of call order.", {.wrap = text::wrap_t::word, .width = ui::grow()});
        ui::end_box(panel_frame);
        ui::end_box(panel_frame);
        _end_card(panel_frame);

        // ---- log console ----
        _begin_card(panel_frame, "log (ring sink)", {20.0f, 440.0f}, {940.0f, 300.0f});
        ui::begin_box(panel_frame, {.id = "emit", .width = ui::grow(), .direction = ui::direction_t::row, .gap = ui::points(6.0f)});
        ui::text_field(panel_frame, "##message", message, sizeof(app->message), {.width = 220.0f});
        if (ui::button(panel_frame, "debug"))
        {
            log_debug("%s", message);
        }
        if (ui::button(panel_frame, "info"))
        {
            log_info("%s", message);
        }
        if (ui::button(panel_frame, "warn"))
        {
            log_warn("%s", message);
        }
        if (ui::button(panel_frame, "error"))
        {
            log_error("%s", message);
        }
        if (ui::button(panel_frame, "fail an assert"))
        {
            PYCO_ASSERT(blocks.length == 999999); // the custom handler logs it and returns
        }
        if (ui::button(panel_frame, "clear"))
        {
            log_ring_clear(&ring);
        }
        ui::end_box(panel_frame);
        ui::begin_box(panel_frame, {.id = "filter", .width = ui::grow(), .direction = ui::direction_t::row, .gap = ui::points(6.0f), .align_y = ui::alignment_t::center});
        static const char *LEVEL_NAMES[] = {"debug", "info", "warn", "error"};
        uint32_t minimum = (uint32_t)console_minimum;
        if (ui::dropdown(panel_frame, "show from", LEVEL_NAMES, PYCO_COUNT_OF(LEVEL_NAMES), &minimum, 120.0f))
        {
            console_minimum = (log_level_t)minimum;
        }
        ui::checkbox(panel_frame, "follow", &console_follow);
        if (ui::checkbox(panel_frame, "a worker logs every half second", &app->talking))
        {
            _talker_set(&app->talker, app->talking);
        }
        // The ring as it stands, in one copy: what any thread logged, this frame's own buttons included.
        log_ring_snapshot_t seen = log_ring_snapshot(&ring, allocator_temporary());
        ui::text(panel_frame, ui::format(panel_frame, "%u record(s), %llu written; file: %s", log_ring_count(&seen), (unsigned long long)log_ring_sequence(&seen), log_path ? log_path : "-"), _muted(panel_frame));
        ui::end_box(panel_frame);
        // The console is a scroll container the app scrolls itself: `follow` writes the
        // offset past the end and the solve clamps it, which is what makes the last line
        // land in the frame the record arrived in rather than one later.
        ui::begin_box(panel_frame, {.id = "lines",
                                    .width = ui::grow(),
                                    .height = ui::grow(),
                                    .padding = ui::edges(8.0f, 6.0f),
                                    .overflow = ui::overflow_t::scroll,
                                    .scrollbars = true,
                                    .style = {.border = ui::solid(ui::theme(panel_frame).border), .border_width = ui::pixels(1.0f), .corner_radius = ui::corners(ui::theme(panel_frame).corner_radius)}});
        for (uint32_t record_index = 0; record_index < log_ring_count(&seen); record_index++)
        {
            log_level_t level;
            string_t text;
            log_ring_get(&seen, record_index, &level, &text);
            if (level < console_minimum)
            {
                continue;
            }
            ui::text(panel_frame, ui::format(panel_frame, "[%-5s] %.*s", log_level_name(level), (int)text.length, text.data), {.key = record_index + 1, .style = {.text = ui::solid(level_color(panel_frame, level))}});
        }
        if (console_follow && log_ring_sequence(&seen) != last_sequence)
        {
            ui::set_scroll_offset(panel_frame, ui::id(panel_frame, "lines"), {0.0, 1.0e9}); // past the end: the solve clamps it to the last line
        }
        last_sequence = log_ring_sequence(&seen);
        log_ring_snapshot_free(&seen);
        ui::end_box(panel_frame);
        _end_card(panel_frame);
        ui::end(panel_frame);

        graphics::pass_description_t pass = {};
        pass.color_targets[0].clear = color(0.1f, 0.1f, 0.12f);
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
    _rest_step(&app->rest, panel, app->rest.active ? string_format(allocator_temporary(), "the console, %llu line(s) logged", (unsigned long long)last_sequence) : "");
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

    // ---- memory: everything below allocates through the tracker ----
    tracking_allocator_t tracking = {};
    tracking_init(&tracking);
    allocator_t allocator = tracking_allocator(&tracking);
    app.tracking = &tracking;
    app.allocator = &allocator;

    // ---- log: the console's own sink, and a file in the preferences directory ----
    log_ring_init(&app.ring, &allocator, 64 * 1024, 512);
    log_add_sink({_console_write, &app.ring});
    char *preferences = filesystem::preferences_path(&allocator, "pyco", "diagnostics");
    char *log_path = preferences ? filesystem::path_join(&allocator, string(preferences), string("diagnostics.log")) : nullptr;
    filesystem::file_t log_file = log_path ? filesystem::open(log_path, filesystem::file_mode_t::append) : filesystem::file_t{};
    if (filesystem::is_open(log_file))
    {
        log_add_sink(log_file_sink(&log_file));
    }
    log_info("diagnostics: logging to %s", log_path ? log_path : "(no file)");
    app.log_path = log_path;

    uint32_t assert_count = 0;
    set_assert_handler(on_assert, &assert_count);

    tracking_set_scope(&tracking, "application");
    if (!application::init({.allocator = &allocator, .no_gamepads = true})) // a tool takes no gamepad (decision 8)
    {
        log_error("%s", error());
        return 1;
    }
    app.window = application::make_window({.title = "pyco base - diagnostics", .width = 1000, .height = 760, .hidden = app.rest.active});
    tracking_set_scope(&tracking, "graphics");
    app.gpu = graphics::create({.debug = true, .allocator = &allocator});
    if (!application::is_valid(app.window) || !graphics::is_valid(app.gpu) || !graphics::claim(app.gpu, app.window, {}))
    {
        log_error("%s", error());
        return 1;
    }
    tracking_set_scope(&tracking, "ui");
    app.panel = ui::create({.graphics = app.gpu, .window = app.window});
    if (!ui::is_valid(app.panel))
    {
        log_error("%s", error());
        return 1;
    }
    tracking_set_scope(&tracking, "diagnostics");

    // ---- random ----
    app.seed = 42;
    random_seed(&app.random, (uint64_t)app.seed);
    list_init(&app.blocks, &allocator);
    app.console_minimum = log_level_t::debug;
    app.console_follow = true;
    snprintf(app.message, sizeof(app.message), "hello from the panel");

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

    _talker_set(&app.talker, false); // the worker stopped before the sink it logs into goes
    for (uint32_t block_index = 0; block_index < app.blocks.length; block_index++)
    {
        free(&allocator, app.blocks.data[block_index].pointer, app.blocks.data[block_index].size);
    }
    list_free(&app.blocks);
    ui::destroy(app.panel);
    graphics::destroy(app.gpu);
    application::destroy(app.window);
    application::shutdown();

    // Sinks that live in tracked memory come off before the tracker reports.
    log_remove_sink(&app.ring);
    log_ring_free(&app.ring);
    log_remove_sink(&log_file);
    filesystem::close(log_file);
    free(&allocator, log_path);
    free(&allocator, preferences);
    set_assert_handler(nullptr, nullptr);

    tracking_stats_t final_stats = tracking_stats(&tracking);
    tracking_report(&tracking, final_stats.live_count ? log_level_t::error : log_level_t::info);
    int exit_code = final_stats.live_count || final_stats.canary_failures || app.rest.failed ? 1 : 0;
    tracking_free(&tracking);
    return exit_code;
}
