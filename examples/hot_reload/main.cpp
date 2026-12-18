// hot_reload - a file watcher on the shader directory plus the in-process shader
// compiler: edit shaders/hot_reload.psl in the source tree while this runs and the
// shader is recompiled and reloaded in place on save. A broken edit keeps the previous
// shader and logs the compiler's diagnostics. R reloads by hand, Space turns the picture
// and stops it, Escape quits. --screenshot out.png renders a few frames, saves the
// backbuffer and quits.
//
// Everything happens on the main thread: the compile takes a few milliseconds, which
// is a hitch on the frame that reloads. hot_reload_jobs is the same example with the
// compile on a worker thread.
//
// On `application::run` and at rest until there is a reason to draw, so a save is
// exactly one frame with nobody touching the window. The picture's time is this
// program's own clock - still until Space turns it, and asking for its frames while it
// turns - and the title is set when what it says changes, never on a timer.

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

struct effect_t
{
    graphics::context_t gpu;
    const char *path;
    shaders::target_t target;
    graphics::shader_t shader;     // reloaded in place: the handle never changes
    graphics::pipeline_t pipeline; // rebuilt by graphics::reload, same handle
    uint32_t reloads;
    bool last_compile_ok;
};

// The program: the effect, the watcher, and the picture's clock.
struct app_t
{
    application::window_t window;
    graphics::context_t gpu;
    effect_t effect;
    filesystem::watcher_t watcher;
    const char *screenshot_path;
    float32_t clock; // the shader's time, in seconds: this program's own, still until Space turns it
    bool turning;
    bool turned; // it turned in the frame before: a clock that begins in a frame begins at nothing
    bool titled; // the title says what is below
    uint32_t titled_reloads;
    bool titled_ok;
    bool titled_turning;
};

static const char *watch_event_name(filesystem::watch_event_type_t type)
{
    switch (type)
    {
    case filesystem::watch_event_type_t::created:
        return "created";
    case filesystem::watch_event_type_t::removed:
        return "removed";
    case filesystem::watch_event_type_t::modified:
    default:
        return "modified";
    }
}

// Read, compile, reload. The program lives in the frame's scratch arena.
static void reload(effect_t *effect)
{
    float64_t started = now();
    char *source = filesystem::read_text(allocator_temporary(), effect->path);
    if (!source)
    {
        log_error("hot_reload: %s", error());
        effect->last_compile_ok = false;
        return;
    }
    shaders::program_t program = shaders::compile_program(effect->target, {.source = source, .name = "hot_reload.psl", .label = "hot_reload", .allocator = allocator_temporary()});
    if (program.ok && shaders::reload(effect->gpu, effect->shader, program))
    {
        effect->reloads++;
        effect->last_compile_ok = true;
        log_info("hot_reload: reload #%u in %.1f ms", effect->reloads, (now() - started) * 1000.0);
    }
    else
    {
        effect->last_compile_ok = false;
        log_error("hot_reload: keeping the previous shader: %s", program.ok ? error() : program.messages);
    }
    shaders::free(&program);
}

// What the title says, set where it changes: a reload, a compile's outcome, the clock started or
// stopped.
static void _title(app_t *app)
{
    const effect_t &effect = app->effect;
    if (app->titled && app->titled_reloads == effect.reloads && app->titled_ok == effect.last_compile_ok && app->titled_turning == app->turning)
    {
        return;
    }
    application::set_title(app->window, string_format(allocator_temporary(), "pyco base - hot_reload  |  reload #%u %s  |  R = reload, Space = %s", effect.reloads, effect.last_compile_ok ? "ok" : "FAILED, previous shader kept",
                                                      app->turning ? "stop" : "turn"));
    app->titled = true;
    app->titled_reloads = effect.reloads;
    app->titled_ok = effect.last_compile_ok;
    app->titled_turning = app->turning;
}

static void _frame(void *user_data)
{
    app_t *app = (app_t *)user_data;
    application::window_t window = app->window;
    graphics::context_t gpu = app->gpu;
    if (application::key_pressed(window, application::key_t::escape))
    {
        application::request_quit();
    }
    if (application::key_pressed(window, application::key_t::space))
    {
        app->turning = !app->turning;
    }
    bool wanted = application::chord_pressed(window, application::key_t::r); // a shortcut, by its letter
    for (uint32_t event_index = 0; event_index < filesystem::event_count(app->watcher); event_index++)
    {
        const filesystem::watch_event_t *event = &filesystem::events(app->watcher)[event_index];
        bool ours = string_equals(filesystem::path_file_name(string(event->path)), string("hot_reload.psl"));
        log_debug("hot_reload: %s %s", watch_event_name(event->type), event->path);
        if (ours && event->type != filesystem::watch_event_type_t::removed)
        {
            wanted = true;
        }
    }
    if (wanted)
    {
        reload(&app->effect);
    }
    // The picture's clock moves by the frame's delta while it turns, and by nothing in the frame
    // it starts in, whose delta is the time before anything moved; a clock that moves only in the
    // frames there are asks for the next one.
    if (app->turning)
    {
        if (app->turned)
        {
            app->clock += application::delta_time();
        }
        application::request_frame();
    }
    app->turned = app->turning;
    if (app->screenshot_path && application::frame_index() == 5)
    {
        graphics::screenshot(gpu, app->screenshot_path);
    }
    if (app->screenshot_path && application::frame_index() > 5)
    {
        application::request_quit();
    }
    _title(app);

    graphics::commands_t frame = graphics::begin_frame(gpu);
    if (!handle_is_valid(frame.handle))
    {
        return;
    }
    if (graphics::begin_window(frame, window))
    {
        int32_t width = 0, height = 0;
        application::pixel_size(window, &width, &height);
        frame_uniforms_t uniforms = {app->clock, height ? (float32_t)width / (float32_t)height : 1.0f, {0, 0}};
        graphics::pass_description_t pass = {};
        pass.color_targets[0].clear = color(0, 0, 0);
        graphics::begin_pass(frame, pass);
        graphics::apply_pipeline(frame, app->effect.pipeline);
        graphics::apply_uniforms(frame, graphics::shader_stage_t::fragment, 0, &uniforms, sizeof(uniforms)); // the block is only used by fragment_main
        graphics::draw(frame, 0, 3);
        graphics::end_pass(frame);
        graphics::end_window(frame);
    }
    graphics::end_frame(frame);
}

int main(int argument_count, char **arguments)
{
    const char *screenshot_path = argument_count >= 3 && strcmp(arguments[1], "--screenshot") == 0 ? arguments[2] : nullptr;
    if (!application::init({.no_gamepads = true})) // nothing here takes a pad
    {
        log_error("%s", error());
        return 1;
    }
    application::window_t window = application::make_window({.title = "pyco base - hot_reload", .width = 960, .height = 600});
    graphics::context_t gpu = graphics::create({.debug = true});
    if (!application::is_valid(window) || !graphics::is_valid(gpu) || !graphics::claim(gpu, window, {}))
    {
        log_error("%s", error());
        return 1;
    }

    const char *shader_directory = HOT_RELOAD_SHADER_DIRECTORY;
    char *shader_path = filesystem::path_join(application::allocator(), string(shader_directory), string("hot_reload.psl"));
    effect_t effect = {};
    effect.gpu = gpu;
    effect.path = shader_path;
    char *source = filesystem::read_text(allocator_temporary(), shader_path);
    effect.shader = source ? shaders::make_shader(gpu, {.source = source, .name = "hot_reload.psl", .label = "hot_reload"}) : graphics::shader_t{};
    effect.pipeline = graphics::make_pipeline(gpu, {.shader = effect.shader, .label = "hot_reload"});
    if (!shaders::device_target(gpu, &effect.target) || !handle_is_valid(effect.pipeline.handle))
    {
        log_error("hot_reload: the initial shader must compile: %s", error());
        return 1;
    }
    effect.reloads = 1;
    effect.last_compile_ok = true;

    // Watch the directory rather than the file: editors often save via a temporary file
    // and a rename, which shows up as removed + created for the file name.
    filesystem::watcher_t watcher = filesystem::create_watcher({.interval = 0.2f});
    filesystem::watch_t watch = filesystem::watch(watcher, {.path = shader_directory, .extensions = "psl"});
    if (!handle_is_valid(watch.handle))
    {
        log_warn("hot_reload: cannot watch %s: %s", shader_directory, error());
    }
    log_info("hot_reload: watching %s - edit hot_reload.psl and save", shader_directory);

    static app_t app = {};
    app.window = window;
    app.gpu = gpu;
    app.effect = effect;
    app.watcher = watcher;
    app.screenshot_path = screenshot_path;
    // At rest until there is a reason to draw, at every level: a save is the
    // watcher's change, a compile and exactly one frame. A screenshot counts frames and states no
    // pacing of its own (decision 9).
    if (!screenshot_path)
    {
        application::set_pacing({.foreground = application::pacing_on_demand(), .background = application::pacing_on_demand(), .unseen = application::pacing_on_demand()});
    }
    application::run(_frame, &app);
    effect = app.effect;

    filesystem::destroy(watcher);
    free(application::allocator(), shader_path);
    graphics::destroy(gpu, effect.pipeline);
    graphics::destroy(gpu, effect.shader);
    graphics::destroy(gpu);
    application::destroy(window);
    application::shutdown();
    return 0;
}
