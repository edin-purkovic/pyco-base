// examples/cube - spinning cube + the ui + audio. Exercises the whole pipeline:
// buffers (upload), shader (all 3 formats), pipeline with depth, uniforms, indexed
// draw, swapchain depth, the ui on top, temporary allocator, input, readback, and
// audio (procedural sounds, a positional emitter orbiting the listener, buses).
//
//   cube [--screenshot out.png] [--frames N]   take a screenshot after N frames (default 10) and quit
//   cube --close-after N                        push the window's close event after N frames (tests the shutdown path)
//   cube --audio-selftest                       headless mixer: play a beep, render, print RMS, quit
//   cube --track-memory                         route every pyco base allocation through a tracking allocator; report at exit, exit 1 on leaks
//   cube --msaa N                               claim the window with N samples (2 / 4 / 8): the cube and the ui on a multisample backbuffer
//   cube --present-mode a[,b,...]               switch the present mode (vsync / mailbox / immediate) with set_present_mode at frame 5, then every 200 frames; average fps per segment is logged
//   cube --no-vsync                             claim the window with no_vertical_sync (mailbox, else immediate) from the start
//   cube --composition <name>                   claim the window with a swapchain composition (sdr / sdr_linear / hdr_extended_linear / hdr10_st2084); the panel's combo switches later
//   cube --cap <level>=<rate>                   hold the loop to <rate> frames a second at a level of activity (foreground / background / unseen), e.g. --cap background=10; repeatable, and the panel's three fields say the same. With none said a level has the library's own: thirty behind another application and where nobody can see the window, none in front
//   cube --cap <level>=uncapped                 no cap at that level, the library's own neither (pacing_t::uncapped): what a program captured or streamed behind the capturing application says for `background`
//   cube --on-demand <level>                    at that level the loop turns only for a reason (pacing_t::on_demand): the cube stands still until the mouse moves, a key is struck or the window's edge is dragged; repeatable, beside --cap. With a flag that counts frames (--frames, --close-after, --present-mode) the cube asks for its own next frame (request_frame) until the count is reached, so such a run still ends by itself
//   cube --keep-awake                           keep the display awake from the start (application::keep_display_awake); the panel's box says and changes the same. With nothing said the display sleeps as the OS's settings say: `pmset -g assertions` names an assertion of cube's only while the box is checked
//   F12                                         save screenshot.png next to the executable
//   left click (outside the UI)                 beep at the cube

#include "pyco_base.h"
#include "pyco_sdl.h" // --close-after pushes a real window-close event
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>

// Generated at build time from shaders/cube.psl by pyco-shaderc: MSL + HLSL text,
// resource counts and the uniform struct with the shader's exact layout.
#include "cube_shader.h"

using namespace pyco;

constexpr float32_t FIELD_WIDTH = 260.0f; // points: the readout is a fit column, so its fields say their own width

struct vertex_t
{
    float32_t x, y, z;
    float32_t r, g, b;
};

constexpr float32_t CUBE_HALF = 0.5f;
constexpr uint32_t SOUND_SAMPLE_RATE = 48000;

static const vertex_t CUBE_VERTICES[8] = {
    {-CUBE_HALF, -CUBE_HALF, -CUBE_HALF, 0, 0, 0},
    {CUBE_HALF, -CUBE_HALF, -CUBE_HALF, 1, 0, 0},
    {CUBE_HALF, CUBE_HALF, -CUBE_HALF, 1, 1, 0},
    {-CUBE_HALF, CUBE_HALF, -CUBE_HALF, 0, 1, 0},
    {-CUBE_HALF, -CUBE_HALF, CUBE_HALF, 0, 0, 1},
    {CUBE_HALF, -CUBE_HALF, CUBE_HALF, 1, 0, 1},
    {CUBE_HALF, CUBE_HALF, CUBE_HALF, 1, 1, 1},
    {-CUBE_HALF, CUBE_HALF, CUBE_HALF, 0, 1, 1},
};

static const uint16_t CUBE_INDICES[36] = {
    0,
    1,
    2,
    0,
    2,
    3, // -z
    4,
    6,
    5,
    4,
    7,
    6, // +z
    0,
    4,
    5,
    0,
    5,
    1, // -y
    3,
    2,
    6,
    3,
    6,
    7, // +y
    0,
    3,
    7,
    0,
    7,
    4, // -x
    1,
    5,
    6,
    1,
    6,
    2, // +x
};

// Procedural sounds: no asset files needed. Mono float32 at SOUND_SAMPLE_RATE.
static audio::sound_t make_beep_sound(audio::context_t mixer, allocator_t *allocator)
{
    const uint32_t sample_count = SOUND_SAMPLE_RATE / 6; // ~170 ms
    float32_t *samples = allocate_array<float32_t>(allocator, sample_count);
    for (uint32_t sample_index = 0; sample_index < sample_count; sample_index++)
    {
        float32_t time = (float32_t)sample_index / (float32_t)SOUND_SAMPLE_RATE;
        float32_t envelope = expf(-time * 18.0f);
        samples[sample_index] = sinf(TAU * 880.0f * time) * envelope * 0.6f;
    }
    audio::sound_t sound = audio::make_sound(mixer, {
                                                        .raw = {samples, sample_count * sizeof(float32_t), SOUND_SAMPLE_RATE, 1, audio::sample_format_t::float32},
                                                        .label = "beep",
                                                    });
    free(allocator, samples); // SDL_mixer copied the data
    return sound;
}

static audio::sound_t make_hum_sound(audio::context_t mixer, allocator_t *allocator)
{
    const uint32_t sample_count = SOUND_SAMPLE_RATE; // 1 s, loops seamlessly (whole cycles)
    float32_t *samples = allocate_array<float32_t>(allocator, sample_count);
    for (uint32_t sample_index = 0; sample_index < sample_count; sample_index++)
    {
        float32_t time = (float32_t)sample_index / (float32_t)SOUND_SAMPLE_RATE;
        float32_t fundamental = sinf(TAU * 110.0f * time);
        float32_t overtone = sinf(TAU * 220.0f * time) * 0.35f;
        float32_t vibrato = 1.0f + 0.08f * sinf(TAU * 3.0f * time);
        samples[sample_index] = (fundamental + overtone) * 0.25f * vibrato;
    }
    audio::sound_t sound = audio::make_sound(mixer, {
                                                        .raw = {samples, sample_count * sizeof(float32_t), SOUND_SAMPLE_RATE, 1, audio::sample_format_t::float32},
                                                        .label = "hum",
                                                    });
    free(allocator, samples);
    return sound;
}

// Headless check: mix a beep into memory and report its loudness. Non-zero RMS means the
// whole chain (raw load -> track -> mixer) works without a device or ears.
static int run_audio_selftest()
{
    audio::description_t audio_description = {};
    audio_description.headless = true;
    audio_description.channels = 2;
    audio_description.sample_rate = SOUND_SAMPLE_RATE;
    audio::context_t mixer = audio::create(audio_description);
    if (!audio::is_valid(mixer))
    {
        return 1;
    }

    audio::sound_t beep = make_beep_sound(mixer, allocator_default());
    audio::bus_t bus = audio::make_bus(mixer, "selftest");
    audio::set_volume(mixer, bus, 0.5f);
    audio::play_description_t play = {};
    play.sound = beep;
    play.bus = bus;
    play.positional = true;
    play.position = {2.0f, 0.0f, 0.0f}; // to the right of the listener
    audio::sound_instance_t instance = audio::play(mixer, play);
    audio::update(mixer);

    const uint32_t frame_count = SOUND_SAMPLE_RATE / 10;
    uint32_t channels = audio::channels(mixer);
    float32_t *mixed = allocate_array<float32_t>(allocator_default(), frame_count * channels);
    uint32_t rendered = audio::render(mixer, mixed, frame_count);
    float64_t sum_left = 0.0, sum_right = 0.0;
    for (uint32_t frame_index = 0; frame_index < rendered; frame_index++)
    {
        sum_left += (float64_t)mixed[frame_index * channels] * mixed[frame_index * channels];
        if (channels > 1)
        {
            sum_right += (float64_t)mixed[frame_index * channels + 1] * mixed[frame_index * channels + 1];
        }
    }
    float64_t rms_left = rendered ? sqrt(sum_left / rendered) : 0.0;
    float64_t rms_right = rendered ? sqrt(sum_right / rendered) : 0.0;
    printf("audio selftest: rendered %u frames, rms left %.4f right %.4f, playing after render: %s\n",
           rendered, rms_left, rms_right, audio::is_playing(mixer, instance) ? "yes" : "no");

    free(allocator_default(), mixed);
    audio::destroy(mixer, beep);
    audio::destroy(mixer);
    bool ok = rendered == frame_count && rms_right > 0.01 && rms_right > rms_left; // louder on the right
    printf("audio selftest: %s\n", ok ? "OK" : "FAILED");
    return ok ? 0 : 1;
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
                          .offset = {16.0f, 16.0f},
                          .style = {.fill = ui::solid(tokens.background_raised),
                                    .border = ui::solid(tokens.border),
                                    .border_width = ui::pixels(1.0f),
                                    .corner_radius = ui::corners(tokens.corner_radius_large)}});
}

static void _end_readout(ui::builder_t frame)
{
    ui::end_box(frame);
}

static ui::text_options_t _muted(ui::builder_t frame)
{
    return {.style = {.text = ui::solid(ui::theme(frame).text_muted)}};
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

static const char *COMPOSITION_NAMES[] = {"sdr", "sdr_linear", "hdr_extended_linear", "hdr10_st2084"};
static const char *ACTIVITY_NAMES[application::ACTIVITY_COUNT] = {"foreground", "background", "unseen"};
static const char *ACTIVITY_CAP_LABELS[application::ACTIVITY_COUNT] = {"cap in front", "cap behind", "cap unseen"};
static const char *ACTIVITY_UNCAPPED_LABELS[application::ACTIVITY_COUNT] = {"no cap in front", "no cap behind", "no cap unseen"};

// Everything a frame reads and writes: the frame is a function application::run calls, so what
// was the loop's state in main is a struct it is handed.
struct app_t
{
    application::window_t window;
    graphics::context_t gpu;
    ui::context_t panel;
    audio::context_t mixer;
    bool audio_available;
    tracking_allocator_t *tracking; // --track-memory: its frame counters are reset every frame
    bool track_memory;

    uint64_t close_after_frame;
    const char *screenshot_path;
    uint64_t screenshot_frame;
    const char *present_mode_name;  // --present-mode: what is left of the list
    float64_t present_mode_seconds; // frame time accumulated after the switch
    uint64_t present_mode_frames;

    graphics::buffer_t vertex_buffer;
    graphics::buffer_t index_buffer;
    graphics::pipeline_t pipeline;

    audio::bus_t effects_bus;
    audio::sound_t beep;
    audio::sound_t hum;
    audio::sound_instance_t hum_instance;
    bool hum_enabled;
    float32_t orbit_radius;
    float32_t orbit_angle;
    vector3_t orbit_position;

    vector3_t camera_position;
    color_t clear_color;
    float32_t spin_speed;
    float32_t caps[application::ACTIVITY_COUNT]; // frames a second at most, a level; 0 = the level's own. What the panel edits and set_pacing is told
    bool uncapped[application::ACTIVITY_COUNT];  // no cap at the level, the library's own neither: the panel's check box, --cap <level>=uncapped
    bool on_demand[application::ACTIVITY_COUNT]; // --on-demand: the level waits for a reason to turn. The cube then stands still until there is one
    bool pacing_logged;                          // the level and the rate the loop is held to have been said once ...
    application::activity_t logged_activity;     // ... and what was last said of each: a line whenever either is another
    float32_t logged_rate;
    graphics::present_mode_t pending_present_mode; // the panel's combo
    graphics::composition_t pending_composition;   // the panel's other combo
    float32_t angle;
    bool paused;
    float64_t title_timer;
};

// One frame. application::run calls it after each iteration of the loop a frame follows - every
// one, but at a level `--on-demand` was said of, where it is called when there is a reason for a
// frame - and, while the OS holds the loop for a resize, on every tick the OS grants: the cube
// goes on turning under a held button, and the depth buffer and the multisample target follow
// the size the window has.
// The row the panel and the command line say for a level.
static application::pacing_t _row(const app_t *app, uint32_t level)
{
    return {.maximum_rate = app->caps[level], .on_demand = app->on_demand[level], .uncapped = app->uncapped[level]};
}

// The level the process is at and the rate the loop is held to there, in the log: the panel's
// read-out is on the very window a hand has just covered, minimized or hidden to see it change.
// **The rate is asked of the library** (`application::maximum_rate`) and not worked out here: it
// is the row's where the row says one and the level's own where it does not, and the level's own
// behind another application stands on whether a window is on show - which moves with no change
// of activity. So the line is said once the loop has decided anything - from the first frame,
// not before `run` - and again whenever the level or the rate is another: a cube a script
// started behind its terminal says `background` and thirty, where a line said before the first
// iteration would have said no cap, and nothing would have said otherwise after it.
static void log_pacing(app_t *app)
{
    application::activity_t activity = application::activity();
    float32_t rate = application::maximum_rate(activity);
    if (app->pacing_logged && activity == app->logged_activity && rate == app->logged_rate)
    {
        return;
    }
    app->pacing_logged = true;
    app->logged_activity = activity;
    app->logged_rate = rate;
    uint32_t level = (uint32_t)activity;
    const char *waits = app->on_demand[level] ? ", and a frame only when there is a reason for one" : "";
    if (rate <= 0.0f)
    {
        log_info("cube: activity %s - no cap%s: a frame as often as the present allows%s", ACTIVITY_NAMES[level], application::pacing(activity).uncapped ? ", said by name (uncapped)" : "", waits);
    }
    else if (application::pacing(activity).maximum_rate > 0.0f) // the row as the library keeps it: a number that is no rate is nothing said, and the rate is then the level's own
    {
        log_info("cube: activity %s - held to %.0f frames a second, the cap said for it%s", ACTIVITY_NAMES[level], (double)rate, waits);
    }
    else if (activity == application::activity_t::unseen)
    {
        log_info("cube: activity unseen - held to %.0f frames a second, the library's own (UNSEEN_RATE): nobody can see the window, nothing is presented and no cap is said%s", (double)rate, waits);
    }
    else
    {
        log_info("cube: activity %s - held to %.0f frames a second, the library's own (BACKGROUND_RATE): the window is on show behind another application and no cap is said%s", ACTIVITY_NAMES[level], (double)rate, waits);
    }
}

static void frame(void *user_data)
{
    app_t *app = (app_t *)user_data;
    if (app->track_memory)
    {
        tracking_next_frame(app->tracking);
    }
    log_pacing(app);
    if (application::key_pressed(app->window, application::key_t::escape))
    {
        application::request_quit();
    }
    if (application::key_pressed(app->window, application::key_t::space) && !ui::wants_keyboard(app->panel))
    {
        app->paused = !app->paused;
    }
    if (application::key_pressed(app->window, application::key_t::f12))
    {
        graphics::screenshot(app->gpu, "screenshot.png");
    }

    // **A counted run moves by itself, and says so.** `--frames`, `--close-after` and
    // `--present-mode` each wait for a frame of some number, and where the level in force waits
    // for a reason (`--on-demand`) a frame comes only for one: with nobody at the mouse the
    // count would stop and the run stand until something happened - which is what the flags
    // that quit exist to prevent. So while one of them is short of its number the cube asks for
    // its next frame itself (`request_frame`), as any program does that moves with nothing
    // happening to it: asked from the frame it is the next frame's, and at a level that does not
    // wait for a reason it changes nothing. Past them it stands still, as the flag promises.
    bool counting = (app->screenshot_path && application::frame_index() <= app->screenshot_frame) || (app->close_after_frame && application::frame_index() < app->close_after_frame) || app->present_mode_name != nullptr;
    if (counting)
    {
        application::request_frame();
    }

    if (app->close_after_frame && application::frame_index() == app->close_after_frame)
    {
        const char *mode = getenv("CUBE_CLOSE_MODE"); // verification aid: "hide" / "minimize" / "quit" before the close event
        if (mode && strcmp(mode, "hide") == 0)
        {
            application::hide(app->window);
        }
        if (mode && strcmp(mode, "minimize") == 0)
        {
            application::minimize(app->window);
        }
        SDL_Event close_event = {};
        close_event.type = SDL_EVENT_WINDOW_CLOSE_REQUESTED;
        close_event.window.windowID = SDL_GetWindowID(application::sdl_window(app->window));
        SDL_PushEvent(&close_event);
        if (mode && strcmp(mode, "quit") == 0)
        {
            SDL_Event quit_event = {};
            quit_event.type = SDL_EVENT_QUIT;
            SDL_PushEvent(&quit_event);
        }
    }
    if (app->pending_present_mode != graphics::present_mode(app->gpu, app->window))
    {
        if (!graphics::set_present_mode(app->gpu, app->window, app->pending_present_mode))
        {
            log_warn("cube: %s", error());
        }
        app->pending_present_mode = graphics::present_mode(app->gpu, app->window);
    }
    if (app->pending_composition != graphics::composition(app->gpu, app->window))
    {
        // outside the frame: the swapchain format changes, the backbuffer and the cube's pipeline (it follows the window) are rebuilt
        if (!graphics::set_composition(app->gpu, app->window, app->pending_composition))
        {
            log_warn("cube: %s", error());
        }
        app->pending_composition = graphics::composition(app->gpu, app->window);
    }
    if (app->present_mode_name && application::frame_index() >= 5 && (application::frame_index() - 5) % 200 == 0)
    {
        if (app->present_mode_frames > 0)
        {
            log_info("cube: present mode %u: %llu frames, %.0f fps average", (uint32_t)graphics::present_mode(app->gpu, app->window), (unsigned long long)app->present_mode_frames, (float64_t)app->present_mode_frames / app->present_mode_seconds);
        }
        app->present_mode_frames = 0;
        app->present_mode_seconds = 0.0;
        // next name in the comma-separated list; the list ends the measurements
        const char *name = app->present_mode_name;
        for (uint32_t skip = (uint32_t)((application::frame_index() - 5) / 200); skip > 0 && name; skip--)
        {
            name = strchr(name, ',') ? strchr(name, ',') + 1 : nullptr;
        }
        if (name)
        {
            graphics::present_mode_t mode = strncmp(name, "mailbox", 7) == 0 ? graphics::present_mode_t::mailbox : strncmp(name, "immediate", 9) == 0 ? graphics::present_mode_t::immediate
                                                                                                                                                      : graphics::present_mode_t::vsync;
            if (!graphics::set_present_mode(app->gpu, app->window, mode))
            {
                log_warn("cube: %s", error());
            }
            log_info("cube: present mode requested %u, in effect %u", (uint32_t)mode, (uint32_t)graphics::present_mode(app->gpu, app->window));
            app->pending_present_mode = graphics::present_mode(app->gpu, app->window); // keep the panel's deferred combo in sync
        }
        else
        {
            app->present_mode_name = nullptr;
        }
    }
    if (app->present_mode_name && application::frame_index() > 10)
    {
        app->present_mode_seconds += application::delta_time();
        app->present_mode_frames++;
    }
    if (app->screenshot_path && application::frame_index() == app->screenshot_frame)
    {
        graphics::screenshot(app->gpu, app->screenshot_path);
    }
    if (app->screenshot_path && application::frame_index() > app->screenshot_frame)
    {
        application::request_quit();
    }

    float32_t delta_time = application::delta_time();
    if (!app->paused)
    {
        app->angle += delta_time * app->spin_speed;
    }

    app->title_timer += delta_time;
    if (app->title_timer > 0.5)
    { // temporary allocator in action: string lives until the loop's next iteration
        app->title_timer = 0.0;
        application::set_title(app->window, string_format(allocator_temporary(), "pyco base - cube  |  %.1f fps  |  %s", delta_time > 0 ? 1.0f / delta_time : 0.0f, graphics::device_info(app->gpu).driver));
    }

    // ---- audio: listener at the camera, hum orbiting, beep on click ---------
    if (app->audio_available)
    {
        audio::set_listener(app->mixer, app->camera_position, -app->camera_position, {0, 1, 0});
        app->orbit_angle += delta_time * 0.5f;
        app->orbit_position = {sinf(app->orbit_angle) * app->orbit_radius, 0.5f, app->camera_position.z + cosf(app->orbit_angle) * app->orbit_radius};
        if (app->hum_enabled && !audio::is_playing(app->mixer, app->hum_instance))
        {
            app->hum_instance = audio::play(app->mixer, {.sound = app->hum, .volume = 0.8f, .loops = -1, .fade_in = 0.5f, .positional = true, .position = app->orbit_position, .bus = app->effects_bus, .priority = 10});
        }
        if (!app->hum_enabled && audio::is_playing(app->mixer, app->hum_instance))
        {
            audio::stop(app->mixer, app->hum_instance, 0.3f);
        }
        audio::set_position(app->mixer, app->hum_instance, app->orbit_position);
        if (application::mouse_pressed(app->window, application::mouse_button_t::left) && !ui::wants_mouse(app->panel))
        {
            audio::play(app->mixer, {.sound = app->beep, .pitch = 0.9f + 0.2f * (float32_t)(application::frame_index() % 3), .positional = true, .position = {0, 0, 0}, .bus = app->effects_bus});
        }
    }

    // ---- ui ------------------------------------------------------------
    ui::builder_t panel_frame = ui::begin(app->panel);
    _begin_readout(panel_frame, "pyco base");
    ui::text(panel_frame, ui::format(panel_frame, "%.2f ms / %.0f fps", delta_time * 1000.0f, delta_time > 0 ? 1.0f / delta_time : 0.0f));
    graphics::device_info_t device = graphics::device_info(app->gpu);
    ui::text(panel_frame, ui::format(panel_frame, "device: %s (%s%s%s)", device.name, device.driver, device.driver_version[0] ? " " : "", device.driver_version));
    {
        // What the last frame cost the GPU layer, in its own counts, and what is alive on it now.
        graphics::statistics_t statistics = graphics::statistics(app->gpu);
        ui::text(panel_frame, ui::format(panel_frame, "gpu: %u pass(es), %u draw(s) of %llu instance(s), %u pipeline(s) applied", statistics.render_passes + statistics.compute_passes, statistics.draws, (unsigned long long)statistics.instances, statistics.pipelines_applied));
        ui::text(panel_frame, ui::format(panel_frame, "uploads: %.1f KB, %u ring cycle(s), %u commands submitted", (double)statistics.bytes_uploaded / 1024.0, statistics.staging_cycles, statistics.commands_submitted));
        ui::text(panel_frame, ui::format(panel_frame, "alive: %u buffer(s) %.1f MB, %u texture(s) %.1f MB", statistics.buffers.count, (double)statistics.buffer_bytes / 1048576.0, statistics.textures.count, (double)statistics.texture_bytes / 1048576.0));
    }
    {
        // Pacing: the level the process is at now and the rate the loop is held to there, and a
        // row for each level - what a game's settings screen puts behind "when in the
        // background", field for field: a number, and a box for no cap at all. Put the window
        // behind another application with nothing said and the cube turns thirty times a
        // second; with ten said for the background, ten; click it forward and it is back at once.
        application::activity_t activity = application::activity();
        float32_t held = application::maximum_rate(activity);
        const char *resting = app->on_demand[(uint32_t)activity] ? ", on demand" : "";
        if (held > 0.0f)
        {
            ui::text(panel_frame, ui::format(panel_frame, "activity: %s, held to %.0f%s", ACTIVITY_NAMES[(uint32_t)activity], (double)held, resting));
        }
        else
        {
            ui::text(panel_frame, ui::format(panel_frame, "activity: %s, no cap%s", ACTIVITY_NAMES[(uint32_t)activity], resting));
        }
        for (uint32_t level = 0; level < application::ACTIVITY_COUNT; level++)
        {
            bool said = ui::number_field(panel_frame, ACTIVITY_CAP_LABELS[level], &app->caps[level], {.minimum = 0.0, .maximum = 480.0, .step = 1.0, .decimals = 0, .width = FIELD_WIDTH}).changed;
            said = ui::checkbox(panel_frame, ACTIVITY_UNCAPPED_LABELS[level], &app->uncapped[level]) || said;
            if (said)
            {
                application::set_pacing((application::activity_t)level, _row(app, level));
            }
        }
        ui::text(panel_frame, "frames a second at most; 0 = the level's own", _muted(panel_frame));
    }
    {
        static const char *PRESENT_MODE_NAMES[] = {"vsync", "mailbox", "immediate"};
        uint32_t present_mode_index = (uint32_t)graphics::present_mode(app->gpu, app->window);
        if (ui::dropdown(panel_frame, "present mode", PRESENT_MODE_NAMES, PYCO_COUNT_OF(PRESENT_MODE_NAMES), &present_mode_index, FIELD_WIDTH))
        {
            app->pending_present_mode = (graphics::present_mode_t)present_mode_index; // applied at the top of the next frame: set_present_mode recreates the swapchain, outside the gpu's frame
        }
        uint32_t composition_index = (uint32_t)graphics::composition(app->gpu, app->window);
        if (ui::dropdown(panel_frame, "composition", COMPOSITION_NAMES, PYCO_COUNT_OF(COMPOSITION_NAMES), &composition_index, FIELD_WIDTH))
        {
            app->pending_composition = (graphics::composition_t)composition_index; // same: applied at the top of the next frame
        }
        ui::text(panel_frame, ui::format(panel_frame, "(swapchain format %u)", (uint32_t)graphics::swapchain_format(app->gpu, app->window)), _muted(panel_frame));
    }
    ui::text(panel_frame, ui::format(panel_frame, "frame: %llu", (unsigned long long)application::frame_index()));
    vector2_t mouse = application::mouse_position(app->window);
    ui::text(panel_frame, ui::format(panel_frame, "mouse: %.0f, %.0f", mouse.x, mouse.y));
    ui::separator(panel_frame);
    ui::slider(panel_frame, "spin speed", &app->spin_speed, {.maximum = 5.0, .width = FIELD_WIDTH, .show_value = true});
    ui::checkbox(panel_frame, "paused (space)", &app->paused);
    // The display's word is read from the library each frame and kept nowhere here: the box shows
    // what SDL holds, which is what `pmset -g assertions` is asked beside.
    bool awake = application::display_kept_awake();
    if (ui::checkbox(panel_frame, "keep the display awake", &awake))
    {
        application::keep_display_awake(awake);
    }
    ui::color_field(panel_frame, "clear color", &app->clear_color, {.width = FIELD_WIDTH});
    bool inspector = ui::inspector_shown(app->panel);
    if (ui::checkbox(panel_frame, "inspector", &inspector))
    {
        ui::show_inspector(app->panel, inspector);
    }
    if (ui::button(panel_frame, "screenshot"))
    {
        graphics::screenshot(app->gpu, "screenshot.png");
    }
    ui::separator(panel_frame);
    if (app->audio_available)
    {
        ui::text(panel_frame, ui::format(panel_frame, "audio: %u Hz, %u ch", audio::sample_rate(app->mixer), audio::channels(app->mixer)));
        float32_t master_volume = audio::master_volume(app->mixer);
        if (ui::slider(panel_frame, "master volume", &master_volume, {.maximum = 1.0, .width = FIELD_WIDTH, .show_value = true}).changed)
        {
            audio::set_master_volume(app->mixer, master_volume);
        }
        float32_t effects_volume = audio::volume(app->mixer, app->effects_bus);
        if (ui::slider(panel_frame, "effects bus", &effects_volume, {.maximum = 1.0, .width = FIELD_WIDTH, .show_value = true}).changed)
        {
            audio::set_volume(app->mixer, app->effects_bus, effects_volume);
        }
        ui::checkbox(panel_frame, "orbiting hum", &app->hum_enabled);
        ui::slider(panel_frame, "orbit radius", &app->orbit_radius, {.minimum = 0.5, .maximum = 10.0, .width = FIELD_WIDTH, .show_value = true});
        ui::text(panel_frame, ui::format(panel_frame, "hum at %.1f, %.1f, %.1f (%s)", app->orbit_position.x, app->orbit_position.y, app->orbit_position.z, audio::is_playing(app->mixer, app->hum_instance) ? "playing" : "stopped"));
        _begin_row(panel_frame, "beep");
        if (ui::button(panel_frame, "beep"))
        {
            audio::play_at(app->mixer, app->beep, {0, 0, 0});
        }
        ui::text(panel_frame, "or click the scene", _muted(panel_frame));
        _end_row(panel_frame);
    }
    else
    {
        ui::text(panel_frame, "audio unavailable", _muted(panel_frame));
    }
    ui::separator(panel_frame);
    for (uint32_t event_index = 0; event_index < application::event_count(); event_index++)
    {
        const application::event_t &event = application::events()[event_index];
        if (event.type == application::event_type_t::file_dropped)
        {
            log_info("dropped: %s", event.text);
        }
    }
    ui::text(panel_frame, "drop a file on the window to log its path", _muted(panel_frame));
    _end_readout(panel_frame);
    ui::end(panel_frame);

    // ---- render --------------------------------------------------------
    graphics::commands_t commands = graphics::begin_frame(app->gpu);
    if (!handle_is_valid(commands.handle))
    {
        return;
    }
    if (graphics::begin_window(commands, app->window))
    {

        uint32_t width = 0, height = 0;
        graphics::swapchain_size(commands, &width, &height);
        float32_t aspect = height ? (float32_t)width / (float32_t)height : 1.0f;

        matrix4_t model = matrix4_rotate_y(app->angle) * matrix4_rotate_x(app->angle * 0.7f);
        matrix4_t view = matrix4_look_at(app->camera_position, {0, 0, 0}, {0, 1, 0});
        matrix4_t projection = matrix4_perspective(radians(60.0f), aspect, 0.1f, 100.0f);
        cube_shader::uniforms uniforms = {projection * view * model};

        graphics::pass_description_t pass = {};
        pass.color_targets[0].clear = app->clear_color;
        pass.depth.texture = graphics::swapchain_depth(commands);
        pass.label = "main";
        graphics::begin_pass(commands, pass);

        graphics::apply_pipeline(commands, app->pipeline);
        graphics::bindings_t bindings = {};
        bindings.vertex_buffers[0] = app->vertex_buffer;
        bindings.index_buffer = app->index_buffer;
        bindings.index_type = graphics::index_type_t::uint16;
        graphics::apply_bindings(commands, bindings);
        graphics::apply_uniforms(commands, graphics::shader_stage_t::vertex, cube_shader::uniforms_SLOT, &uniforms, sizeof(uniforms));
        graphics::draw_indexed(commands, 0, PYCO_COUNT_OF(CUBE_INDICES));
        graphics::end_pass(commands);

        ui::render(app->panel, commands); // own depth-less pass over the backbuffer
        graphics::end_window(commands);
    }
    graphics::end_frame(commands);
}

int main(int argument_count, char **arguments)
{
    const char *screenshot_path = nullptr;
    uint64_t screenshot_frame = 10;
    uint64_t close_after_frame = 0;
    bool audio_selftest = false;
    bool track_memory = false;
    const char *present_mode_name = nullptr; // --present-mode
    bool no_vsync = false;                   // --no-vsync
    uint32_t sample_count = 0;
    float32_t caps[application::ACTIVITY_COUNT] = {};                   // --cap
    bool uncapped[application::ACTIVITY_COUNT] = {};                    // --cap <level>=uncapped
    bool on_demand[application::ACTIVITY_COUNT] = {};                   // --on-demand
    bool keep_awake = false;                                            // --keep-awake
    graphics::composition_t composition = graphics::composition_t::sdr; // --composition
    for (int argument_index = 1; argument_index < argument_count; argument_index++)
    {
        if (strcmp(arguments[argument_index], "--screenshot") == 0 && argument_index + 1 < argument_count)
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
        else if (strcmp(arguments[argument_index], "--audio-selftest") == 0)
        {
            audio_selftest = true;
        }
        else if (strcmp(arguments[argument_index], "--track-memory") == 0)
        {
            track_memory = true;
        }
        else if (strcmp(arguments[argument_index], "--no-vsync") == 0)
        {
            no_vsync = true;
        }
        else if (strcmp(arguments[argument_index], "--present-mode") == 0 && argument_index + 1 < argument_count)
        {
            present_mode_name = arguments[++argument_index];
        }
        else if (strcmp(arguments[argument_index], "--cap") == 0 && argument_index + 1 < argument_count)
        {
            const char *cap = arguments[++argument_index]; // <level>=<rate>, or <level>=uncapped
            const char *equals = strchr(cap, '=');
            for (uint32_t level = 0; equals && level < application::ACTIVITY_COUNT; level++)
            {
                if (strlen(ACTIVITY_NAMES[level]) == (size_t)(equals - cap) && strncmp(cap, ACTIVITY_NAMES[level], (size_t)(equals - cap)) == 0)
                {
                    uncapped[level] = strcmp(equals + 1, "uncapped") == 0;
                    caps[level] = uncapped[level] ? 0.0f : (float32_t)atof(equals + 1);
                }
            }
        }
        else if (strcmp(arguments[argument_index], "--on-demand") == 0 && argument_index + 1 < argument_count)
        {
            const char *name = arguments[++argument_index]; // <level>
            for (uint32_t level = 0; level < application::ACTIVITY_COUNT; level++)
            {
                on_demand[level] = on_demand[level] || strcmp(name, ACTIVITY_NAMES[level]) == 0;
            }
        }
        else if (strcmp(arguments[argument_index], "--keep-awake") == 0)
        {
            keep_awake = true;
        }
        else if (strcmp(arguments[argument_index], "--msaa") == 0 && argument_index + 1 < argument_count)
        {
            sample_count = (uint32_t)atoi(arguments[++argument_index]);
        }
        else if (strcmp(arguments[argument_index], "--composition") == 0 && argument_index + 1 < argument_count)
        {
            const char *composition_name = arguments[++argument_index];
            for (uint32_t name_index = 0; name_index < PYCO_COUNT_OF(COMPOSITION_NAMES); name_index++)
            {
                if (strcmp(composition_name, COMPOSITION_NAMES[name_index]) == 0)
                {
                    composition = (graphics::composition_t)name_index;
                }
            }
        }
    }
    if (audio_selftest)
    {
        return run_audio_selftest();
    }

    // --track-memory: every context gets the tracking allocator; frame counters reset per frame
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
        log_error("application::init failed: %s", error());
        return 1;
    }
    application::window_t window = application::make_window({.title = "pyco base - cube", .width = 1280, .height = 720});
    if (track_memory)
    {
        tracking_set_scope(&tracking, "graphics");
    }
    graphics::context_t gpu = graphics::create({.debug = true, .allocator = allocator});
    if (!application::is_valid(window) || !graphics::is_valid(gpu) || !graphics::claim(gpu, window, {.depth_format = graphics::texture_format_t::depth32f, .no_vertical_sync = no_vsync, .sample_count = sample_count, .composition = composition}))
    {
        log_error("%s", error());
        return 1;
    }
    // F12 is this example's screenshot key (its header says so), so the inspector keeps to its
    // check box here rather than taking the chord the core would take by default.
    ui::context_t panel = ui::create({.graphics = gpu, .window = window, .no_inspector_shortcut = true});
    if (!ui::is_valid(panel))
    {
        log_error("ui::create failed: %s", error());
        return 1;
    }
    if (track_memory)
    {
        tracking_set_scope(&tracking, "audio");
    }
    audio::context_t mixer = audio::create({.allocator = allocator});
    bool audio_available = audio::is_valid(mixer);
    if (track_memory)
    {
        tracking_set_scope(&tracking, "cube");
    }
    if (!audio_available)
    {
        log_warn("audio unavailable: %s", error());
    }

    graphics::buffer_t vertex_buffer = graphics::make_buffer(gpu, {
                                                                      .usage = graphics::BUFFER_USAGE_VERTEX,
                                                                      .data = CUBE_VERTICES,
                                                                      .data_size = sizeof(CUBE_VERTICES),
                                                                      .label = "cube vertices",
                                                                  });
    graphics::buffer_t index_buffer = graphics::make_buffer(gpu, {
                                                                     .usage = graphics::BUFFER_USAGE_INDEX,
                                                                     .data = CUBE_INDICES,
                                                                     .data_size = sizeof(CUBE_INDICES),
                                                                     .label = "cube indices",
                                                                 });

    graphics::shader_t shader = graphics::make_shader(gpu, cube_shader::description());

    graphics::pipeline_description_t pipeline_description = {};
    pipeline_description.shader = shader;
    pipeline_description.vertex_buffers[0].pitch = sizeof(vertex_t);
    pipeline_description.vertex_attributes[0] = {0, 0, graphics::vertex_format_t::float3, offsetof(vertex_t, x)};
    pipeline_description.vertex_attributes[1] = {1, 0, graphics::vertex_format_t::float3, offsetof(vertex_t, r)};
    pipeline_description.cull = graphics::cull_t::none;
    pipeline_description.depth_test = true;
    pipeline_description.depth_write = true;
    pipeline_description.label = "cube";
    graphics::pipeline_t pipeline = graphics::make_pipeline(gpu, pipeline_description);

    if (!graphics::is_valid(gpu, vertex_buffer) || !graphics::is_valid(gpu, index_buffer) || !handle_is_valid(shader.handle) || !handle_is_valid(pipeline.handle))
    {
        log_error("resource creation failed: %s", error());
        return 1;
    }

    // ---- audio setup: an effects bus, a beep, and a hum that orbits the listener ----
    app_t app = {};
    app.window = window;
    app.gpu = gpu;
    app.panel = panel;
    app.mixer = mixer;
    app.audio_available = audio_available;
    app.tracking = &tracking;
    app.track_memory = track_memory;
    app.close_after_frame = close_after_frame;
    app.screenshot_path = screenshot_path;
    app.screenshot_frame = screenshot_frame;
    app.present_mode_name = present_mode_name;
    app.vertex_buffer = vertex_buffer;
    app.index_buffer = index_buffer;
    app.pipeline = pipeline;
    app.hum_enabled = true;
    app.orbit_radius = 3.0f;
    if (audio_available)
    {
        app.effects_bus = audio::make_bus(mixer, "effects");
        app.beep = make_beep_sound(mixer, application::allocator());
        app.hum = make_hum_sound(mixer, application::allocator());
    }
    app.camera_position = {0.0f, 0.8f, -3.0f};
    app.clear_color = color_rgb8(30, 32, 40);
    app.spin_speed = 1.0f;
    app.pending_present_mode = graphics::present_mode(gpu, window);
    app.pending_composition = graphics::composition(gpu, window);
    app.angle = 0.6f;
    for (uint32_t level = 0; level < application::ACTIVITY_COUNT; level++)
    {
        app.caps[level] = caps[level];
        app.uncapped[level] = uncapped[level];
        app.on_demand[level] = on_demand[level];
    }
    application::set_pacing({.foreground = _row(&app, 0), .background = _row(&app, 1), .unseen = _row(&app, 2)}); // the whole table, in one line
    if (keep_awake)
    {
        application::keep_display_awake(true); // said by the flag; nothing said, the display sleeps as the OS's settings say
    }

    application::run(frame, &app);

    log_debug("cube: main loop left after frame %llu, tearing down", (unsigned long long)application::frame_index());
    if (audio_available)
    {
        log_debug("cube: destroy sounds and bus");
        audio::destroy(mixer, app.hum);
        audio::destroy(mixer, app.beep);
        audio::destroy(mixer, app.effects_bus);
    }
    log_debug("cube: destroy graphics resources");
    graphics::destroy(gpu, pipeline);
    graphics::destroy(gpu, shader);
    graphics::destroy(gpu, index_buffer);
    graphics::destroy(gpu, vertex_buffer);
    if (audio_available)
    {
        log_debug("cube: destroy audio context");
        audio::destroy(mixer);
    }
    log_debug("cube: destroy ui context");
    ui::destroy(panel);
    log_debug("cube: destroy graphics context");
    graphics::destroy(gpu);
    log_debug("cube: destroy window");
    if (app.present_mode_name && app.present_mode_frames > 0)
    {
        log_info("cube: present mode %u: %llu frames, %.0f fps average", (uint32_t)graphics::present_mode(gpu, window), (unsigned long long)app.present_mode_frames, (float64_t)app.present_mode_frames / app.present_mode_seconds);
    }
    application::destroy(window);
    log_debug("cube: application shutdown");
    application::shutdown();
    int exit_code = 0;
    if (track_memory)
    {
        tracking_stats_t stats = tracking_stats(&tracking);
        tracking_report(&tracking, stats.live_count ? log_level_t::error : log_level_t::info);
        exit_code = stats.live_count || stats.canary_failures ? 1 : 0;
        tracking_free(&tracking);
    }
    log_debug("cube: exit %d", exit_code);
    return exit_code;
}
