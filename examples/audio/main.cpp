// audio - sounds without asset files: procedural beeps and hums, panning, pitch,
// positional audio with a listener, a bus with its own volume, and music with a
// crossfade - and the hum drawn as a waveform with its playhead moving along it. The ui
// core provides the controls; the scene is just a clear color.
//
//   audio                                      the panel; Escape quits
//   audio --playhead <seconds>                 the hum's playhead pinned there and never read from the mixer:
//                                              what a screenshot takes, so the picture is the same on every machine
//   audio --software                           the ui's software backend
//   audio --screenshot out.png --frames N      render N frames, save the backbuffer, quit (the controls, not the sound)
//   audio --track-memory --close-after N       every allocation through a tracking allocator; exit 1 on a leak
//   audio --selftest                           the strip through real SDL events at a hidden window - a click on the
//                                              stopped hum sets where it starts, a click on the playing one seeks it,
//                                              each read back from audio::elapsed; exit 0 on pass
//   audio --rest                               left alone on a hidden window until it asks for nothing;
//                                              exit 1 if it does not
//
// On `application::run`, at rest until there is a reason to draw - and the mixer moves with no
// event: the playhead, the hum's elapsed time and the orbit are read from it or step with it while
// the hum runs, and the music's read-out changes when a stop's fade ends. So the program asks for its
// frames while either is under way, and for none once both are still.
//
// The strip is ui::waveform_view over the hum's own samples: the example decodes the very
// sound_description_t it hands make_sound - raw PCM it generated - with audio::decode, so what
// is drawn is what plays. The playhead is audio::elapsed, the mixer's own position, read every
// frame while the hum plays, and the view follows it a page at a time when zoomed in; a click
// seeks the playing hum to the second under it, and on a stopped hum sets where the next start
// begins, as an audio editor's cursor does. The hum is a second long, so the view builds its
// own peak data on its first frame in well under a millisecond: a long sound would be decoded and
// summarised (ui::waveform_summarize) on a jobs worker and handed over, and a one-second clip on
// a worker would teach the wrong rule.

#include "pyco_base.h"
#include "pyco_sdl.h" // --selftest pushes real mouse events, so the whole chain is exercised: SDL -> application -> the ui's hook -> the resolve
#include <math.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

using namespace pyco;

constexpr uint32_t SAMPLE_RATE = 48000;
constexpr float32_t STRIP_WIDTH = 560.0f; // points: the readout card is `fit`, and a `grow` child of a `fit` box measures as its minimum
constexpr float32_t STRIP_HEIGHT = 112.0f;

struct app_t
{
    application::window_t window;
    audio::context_t mixer;
    audio::sound_t hum;
    audio::decoded_audio_t hum_samples; // the very description make_sound was handed, decoded: what the strip draws
    audio::bus_t effects;
    audio::sound_instance_t hum_instance;
    float32_t hum_volume;
    vector3_t hum_position;
    ui::waveform_t waveform;
    bool pinned;           // --playhead: the playhead is the flag's and never the mixer's
    float64_t seeked_at;   // now() at the last seek a click made: what the selftest measures the mixer against
    rectangle_t strip_box; // the strip as the last solve placed it, pixels
    float32_t points_scale;
    // A stop of the music is fading: its read-out changes when the fade ends, with no event. The
    // mixer's reclaim is something this program reads by polling, and what is read by polling is no
    // reason for a frame - so a program that draws it asks for its frames until it has changed.
    bool music_stopping;
};

// One second of a tone with overtones, looping seamlessly (whole cycles). `decoded`, when given,
// receives the very description make_sound plays, decoded - the samples the strip draws.
static audio::sound_t make_tone(audio::context_t mixer, allocator_t *allocator, float32_t frequency, float32_t overtone, float32_t volume, const char *label,
                                audio::decoded_audio_t *decoded = nullptr)
{
    const uint32_t sample_count = SAMPLE_RATE;
    float32_t *samples = allocate_array<float32_t>(allocator, sample_count);
    for (uint32_t sample_index = 0; sample_index < sample_count; sample_index++)
    {
        float32_t time = (float32_t)sample_index / (float32_t)SAMPLE_RATE;
        samples[sample_index] = (sinf(TAU * frequency * time) + overtone * sinf(TAU * frequency * 2.0f * time)) * volume;
    }
    audio::sound_description_t description = {.raw = {samples, sample_count * sizeof(float32_t), SAMPLE_RATE, 1, audio::sample_format_t::float32}, .label = label};
    audio::sound_t sound = audio::make_sound(mixer, description);
    if (decoded && !audio::decode(mixer, description, allocator, decoded))
    {
        log_error("%s", error());
    }
    free(allocator, samples, sizeof(float32_t) * sample_count); // SDL_mixer copied the data, and so did the decode
    return sound;
}

// A short decaying beep.
static audio::sound_t make_beep(audio::context_t mixer, allocator_t *allocator)
{
    const uint32_t sample_count = SAMPLE_RATE / 5;
    float32_t *samples = allocate_array<float32_t>(allocator, sample_count);
    for (uint32_t sample_index = 0; sample_index < sample_count; sample_index++)
    {
        float32_t time = (float32_t)sample_index / (float32_t)SAMPLE_RATE;
        samples[sample_index] = sinf(TAU * 880.0f * time) * expf(-time * 14.0f) * 0.5f;
    }
    audio::sound_t sound = audio::make_sound(mixer, {.raw = {samples, sample_count * sizeof(float32_t), SAMPLE_RATE, 1, audio::sample_format_t::float32}, .label = "beep"});
    free(allocator, samples, sizeof(float32_t) * sample_count);
    return sound;
}

// The hum from where the playhead stands: a click on the stopped strip is where the next start
// begins, as it is in an audio editor - so the playhead drawn while nothing plays means something.
static void _start_hum(app_t *app)
{
    float64_t duration = app->hum_samples.sample_rate ? (float64_t)app->hum_samples.frame_count / (float64_t)app->hum_samples.sample_rate : 0.0;
    float64_t from = app->waveform.playhead > 0.0 && app->waveform.playhead < duration ? app->waveform.playhead : 0.0;
    app->hum_instance = audio::play(app->mixer, {.sound = app->hum,
                                                 .volume = app->hum_volume,
                                                 .loops = -1,
                                                 .fade_in = 0.3f,
                                                 .start_at = (float32_t)from,
                                                 .positional = true,
                                                 .position = app->hum_position,
                                                 .bus = app->effects});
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

// A row of controls, which is what ImGui::SameLine made of the two calls either side of it.
static void _begin_row(ui::builder_t frame, const char *id)
{
    ui::begin_box(frame, {.id = id, .direction = ui::direction_t::row, .gap = ui::points(6.0f)});
}

static void _end_row(ui::builder_t frame)
{
    ui::end_box(frame);
}

// A rule with what follows it named under it: imgui's SeparatorText the other way round.
static void _section(ui::builder_t frame, const char *title)
{
    ui::separator(frame);
    ui::text(frame, title, {.style = {.text = ui::solid(ui::theme(frame).text_muted)}});
}

// The hum as a waveform. The playhead is the mixer's own position while the hum plays -
// audio::elapsed, so it is where the sound is and not where a clock thinks it is - and the view
// follows it while it runs; a click seeks the playing hum, or on a stopped one sets where the next
// start begins. Pan, zoom and the double click are live; a selection is not, since nothing here
// would act on one.
static void _hum_strip(ui::builder_t frame, app_t *app)
{
    bool playing = audio::is_playing(app->mixer, app->hum_instance); // true while paused too
    bool running = playing && !audio::is_paused(app->mixer, app->hum_instance);
    if (playing && !app->pinned)
    {
        app->waveform.playhead = audio::elapsed(app->mixer, app->hum_instance);
    }
    app->waveform.follow = running && !app->pinned;

    ui::waveform_options_t options = {};
    options.samples = app->hum_samples.samples; // a second: the view builds its own peak data on the first frame, in well under a millisecond
    options.frame_count = app->hum_samples.frame_count;
    options.channels = app->hum_samples.channels;
    options.sample_rate = app->hum_samples.sample_rate;
    options.show_playhead = true;
    options.interactions = ui::WAVEFORM_PAN | ui::WAVEFORM_ZOOM | ui::WAVEFORM_RESET;
    options.box = {.id = "hum waveform", .width = ui::fixed(STRIP_WIDTH), .height = ui::fixed(STRIP_HEIGHT)};
    ui::waveform_event_t event = ui::waveform_view(frame, &app->waveform, options);
    app->strip_box = ui::element_result(frame, ui::id(frame, "hum waveform")).rectangle;
    app->points_scale = ui::scale(frame);
    if (event.clicked && !app->pinned)
    {
        app->waveform.playhead = event.time; // drawn there now; while the hum plays the next frame reads it back from the mixer
        if (playing)
        {
            audio::seek(app->mixer, app->hum_instance, event.time);
            app->seeked_at = now();
        }
    }
    ui::paint_t muted = ui::solid(ui::theme(frame).text_muted);
    ui::text(frame, "a click seeks the playing hum, or sets where a stopped one starts", {.style = {.text = muted}});
    ui::text(frame, "Command or Control + wheel, or a pinch, zooms - a double click shows it whole", {.style = {.text = muted}});
}

// ---- the selftest --------------------------------------------------------------------------------
// The strip through the whole real chain: a pushed SDL event, application's translation, the ui's
// poll hook, the resolve, waveform_view's report, the app's seek - and the mixer's own position
// read back. A press, its motion and its release go on frames of their own, and every motion
// carries its deltas, since the core's drag threshold is a sum of them rather than a difference of
// positions. The two clicks are far apart in place and in time, so neither is half of a double click.

struct selftest_t
{
    uint32_t checks;
    uint32_t failures;
    uint32_t step;
    bool finished; // the last step ran: a run that stopped short did not pass
    vector2_t pointer;
    float64_t clicked; // the second the last click was aimed at
    float64_t sent_at; // now() when the hum was started from it or seeked to it
};

// The mixer's position is the frames it has mixed: it runs ahead of the clock by what it mixes in
// advance and starts behind it by the wait for its first buffer, both a few hundredths of a second
// on a desk. A tenth either way is several device buffers, and well under what separates the right
// answer from the wrong one here - the hum started from 0 instead of the clicked quarter second,
// a seek back to a tenth that never happened and left it near two thirds.
constexpr float64_t MIXER_SLACK = 0.1;
constexpr float64_t SETTLE_SECONDS = 0.1;  // how long the hum plays before its position is read
constexpr uint32_t SELFTEST_FRAMES = 1200; // a run that has not finished by then has stalled

static void _check(selftest_t *test, bool ok, const char *what)
{
    test->checks++;
    if (!ok)
    {
        test->failures++;
        log_error("audio selftest: %s", what);
    }
}

static SDL_WindowID _window_id(application::window_t window) { return SDL_GetWindowID(application::sdl_window(window)); }

static void _push_motion(application::window_t window, selftest_t *test, vector2_t to)
{
    SDL_Event event = {};
    event.type = SDL_EVENT_MOUSE_MOTION;
    event.motion.windowID = _window_id(window);
    event.motion.x = to.x;
    event.motion.y = to.y;
    event.motion.xrel = to.x - test->pointer.x;
    event.motion.yrel = to.y - test->pointer.y;
    SDL_PushEvent(&event);
    test->pointer = to;
}

static void _push_button(application::window_t window, const selftest_t &test, bool down)
{
    SDL_Event event = {};
    event.type = down ? SDL_EVENT_MOUSE_BUTTON_DOWN : SDL_EVENT_MOUSE_BUTTON_UP;
    event.button.windowID = _window_id(window);
    event.button.button = SDL_BUTTON_LEFT;
    event.button.down = down;
    event.button.clicks = 1;
    event.button.x = test.pointer.x;
    event.button.y = test.pointer.y;
    SDL_PushEvent(&event);
}

// The window point over the lanes at a second, aimed through the view's **public contract** alone -
// the element's rectangle, and the window the waveform_t says it shows (both 0 being the whole
// sound) - the way an app would aim. The selftest is what proves what an app can do, and an aim
// taken from the view's own bookkeeping would agree with a view whose mapping had left its contract.
// The element's vertical middle is in the lanes, since the ruler is the strip along its top.
static vector2_t _strip_point(const app_t &app, float64_t second)
{
    float32_t scale = app.points_scale > 0.0f ? app.points_scale : 1.0f;
    bool whole = !(app.waveform.view_seconds > 0.0);
    float64_t start = whole ? 0.0 : app.waveform.view_start;
    float64_t seconds = whole ? (float64_t)app.hum_samples.frame_count / (float64_t)app.hum_samples.sample_rate : app.waveform.view_seconds;
    float32_t width = app.strip_box.width / scale;
    float32_t x = app.strip_box.x / scale + (float32_t)((second - start) / seconds * (float64_t)width);
    float32_t y = (app.strip_box.y + app.strip_box.height * 0.5f) / scale;
    return {x, y};
}

// The mixer's position against where it must be: the second it was sent to plus the time since,
// within the slack above. The playhead the strip drew this frame is held to the same, since it is
// that position read a moment earlier.
static void _check_position(selftest_t *test, const app_t &app, const char *what)
{
    float64_t since = now() - test->sent_at;
    float64_t expected = test->clicked + since;
    float64_t elapsed = audio::elapsed(app.mixer, app.hum_instance);
    float64_t drawn = app.waveform.playhead;
    log_info("audio selftest: sent to %.4f s %.4f s ago; the mixer is at %.4f s and the playhead was drawn at %.4f s", test->clicked, since, elapsed, drawn);
    _check(test, fabs(elapsed - expected) <= MIXER_SLACK, what);
    _check(test, fabs(drawn - expected) <= MIXER_SLACK, "the playhead is not drawn where the mixer is");
}

static void _selftest_step(app_t *app, selftest_t *test)
{
    application::window_t window = app->window;
    switch (test->step)
    {
    case 0: // the strip laid out, the hum stopped: aim at a quarter of a second
        if (app->strip_box.width <= 0.0f)
        {
            return;
        }
        _check(test, !audio::is_playing(app->mixer, app->hum_instance), "the hum plays before anything started it");
        test->clicked = 0.25;
        _push_motion(window, test, _strip_point(*app, test->clicked));
        break;
    case 1:
        _push_button(window, *test, true);
        break;
    case 2:
        _push_button(window, *test, false);
        break;
    case 3: // stopped, a click is where the next start begins: the playhead is there, and the hum starts there
        _check(test, fabs(app->waveform.playhead - test->clicked) < 1.0e-4, "a click on the stopped strip did not move the playhead to the second under it");
        _check(test, !app->waveform.follow, "the view follows a playhead nothing is moving");
        _start_hum(app);
        test->sent_at = now();
        break;
    case 4:
        if (now() - test->sent_at < SETTLE_SECONDS)
        {
            return;
        }
        _check(test, audio::is_playing(app->mixer, app->hum_instance), "the hum did not start");
        _check(test, app->waveform.follow, "the view does not follow the playing hum");
        _check_position(test, *app, "the hum did not start where the stopped strip was clicked");
        test->clicked = 0.1; // back past where it began, so a seek that never happened is far from this
        _push_motion(window, test, _strip_point(*app, test->clicked));
        break;
    case 5:
        _push_button(window, *test, true);
        break;
    case 6:
        _push_button(window, *test, false);
        break;
    case 7: // the frame the release is reported on: the app seeks, playing, to the second under it
        _check(test, app->seeked_at > 0.0, "a click on the playing strip did not seek the hum");
        test->sent_at = app->seeked_at;
        break;
    case 8:
        if (now() - test->sent_at < SETTLE_SECONDS)
        {
            return;
        }
        _check_position(test, *app, "the click did not seek the hum to the second under it");
        audio::stop(app->mixer, app->hum_instance);
        break;
    case 9: // stopped again: nothing to follow
        if (audio::is_playing(app->mixer, app->hum_instance))
        {
            return;
        }
        break;
    case 10:
        _check(test, !app->waveform.follow, "the view still follows once the hum has stopped");
        test->finished = true;
        application::request_quit();
        break;
    default:
        return;
    }
    test->step++;
}

// The orbit's step at most, in seconds. The orbit steps by the frame's delta, which after a hitch is
// the whole of it: cut to a tenth, a hitch is one small step and never a jump of the sound across
// the room. A tenth is more than the period of any rate this program is held to, so a frame on time
// is never cut.
constexpr float32_t ORBIT_STEP_LIMIT = 0.1f;

// --rest: the program left alone, which is the check that it asks for nothing at rest.
// Its window is hidden and every level held to sixty a second, so its frames come whatever
// it asks; `application::rest_judge` says when it is at rest - a frame with nothing for the
// app, and nothing asked within REST_WINDOW by its context or by the loop, a time further off a
// deadline - and still asking after REST_WINDOW it says what asked and what it was showing, and exits 1.
struct rest_walk_t
{
    bool active;
    bool failed;
    application::rest_t state; // the state judged: one, the program left alone
};

// One frame of the walk, after the frame was drawn: at rest, still asking past the window, or
// neither yet. `showing` is the program's own word for what it has on screen.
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
        printf("audio --rest: at rest, %.3f s - %s\n", rest->state.held, said);
    }
    else
    {
        printf("audio --rest: NOT AT REST - still asking after %.1f s: %s, showing %s; --inspect says who asks\n", rest->state.held, said, showing);
        rest->failed = true;
    }
    rest->active = false;
    application::request_quit();
}

// What the frame reads besides the app's own state: the frame is a function `run` calls, so what
// was `main`'s is a struct's.
struct loop_t
{
    app_t *app;
    ui::context_t panel;
    graphics::context_t gpu;
    bool software;
    bool selftest;
    selftest_t test;
    const char *screenshot_path;
    uint32_t screenshot_frame;
    uint32_t close_after;
    rest_walk_t rest;
    audio::sound_t beep;
    audio::sound_t drone_a;
    audio::sound_t drone_b;
    float32_t pan;
    float32_t pitch;
    float32_t orbit_radius;
    float32_t orbit_angle;
    bool orbit;
    bool orbiting; // the orbit moved in the frame before: a clock that begins in a frame begins at nothing
    bool music_a;
};

static void _frame(void *user_data)
{
    loop_t *loop = (loop_t *)user_data;
    app_t &app = *loop->app;
    application::window_t window = app.window;
    audio::context_t mixer = app.mixer;
    ui::context_t panel = loop->panel;
    audio::sound_t beep = loop->beep;
    float32_t &pan = loop->pan;
    float32_t &pitch = loop->pitch;
    float32_t &orbit_radius = loop->orbit_radius;
    bool &orbit = loop->orbit;
    if (application::key_pressed(window, application::key_t::escape))
    {
        application::request_quit();
    }

    // ---- positional: the listener sits at the origin looking down +z, and the hum orbits it while
    // it runs - the orbit is the hum's. It steps by the frame's delta cut to ORBIT_STEP_LIMIT, and by
    // nothing in the frame it begins in, whose delta is the time before anything moved.
    audio::set_listener(mixer, {0, 0, 0}, {0, 0, 1}, {0, 1, 0});
    bool running = audio::is_playing(mixer, app.hum_instance) && !audio::is_paused(mixer, app.hum_instance); // a stop's fade included: it plays until it is reclaimed
    bool orbiting = orbit && running;
    if (orbiting && loop->orbiting)
    {
        loop->orbit_angle += minimum(application::delta_time(), ORBIT_STEP_LIMIT);
    }
    loop->orbiting = orbiting;
    app.hum_position = {sinf(loop->orbit_angle) * orbit_radius, 0.0f, cosf(loop->orbit_angle) * orbit_radius};
    if (audio::is_playing(mixer, app.hum_instance))
    {
        audio::set_position(mixer, app.hum_instance, app.hum_position);
        audio::set_pitch(mixer, app.hum_instance, pitch);
        audio::set_volume(mixer, app.hum_instance, app.hum_volume);
    }

    ui::builder_t panel_frame = ui::begin(panel);
    // The mixer's clocks are the program's to ask for: the hum running moves the playhead, its
    // elapsed time and the orbit, and a stop of the music changes its read-out when the fade ends.
    if (running)
    {
        ui::request_frame(panel_frame);
    }
    if (app.music_stopping)
    {
        app.music_stopping = audio::is_playing(mixer, audio::music(mixer));
        if (app.music_stopping)
        {
            ui::request_frame(panel_frame);
        }
    }
    _begin_readout(panel_frame, "audio");
    ui::text(panel_frame, ui::format(panel_frame, "%u Hz, %u channels", audio::sample_rate(mixer), audio::channels(mixer)));

    _section(panel_frame, "one-shot");
    ui::slider(panel_frame, "pan", &pan, {.minimum = -1.0, .maximum = 1.0, .show_value = true});
    _begin_row(panel_frame, "one-shot buttons");
    if (ui::button(panel_frame, "beep"))
    {
        audio::play(mixer, {.sound = beep, .pan = pan, .bus = app.effects});
    }
    if (ui::button(panel_frame, "beep, pitched up"))
    {
        audio::play(mixer, {.sound = beep, .pitch = 1.5f, .pan = pan, .bus = app.effects});
    }
    if (ui::button(panel_frame, "beep at the left, far"))
    {
        audio::play_at(mixer, beep, {-6.0f, 0.0f, 2.0f});
    }
    _end_row(panel_frame);

    _section(panel_frame, "looping instance");
    _hum_strip(panel_frame, &app);
    if (!audio::is_playing(mixer, app.hum_instance))
    {
        if (ui::button(panel_frame, "start hum"))
        {
            _start_hum(&app);
        }
    }
    else
    {
        _begin_row(panel_frame, "hum buttons");
        if (ui::button(panel_frame, audio::is_paused(mixer, app.hum_instance) ? "resume hum" : "pause hum"))
        {
            if (audio::is_paused(mixer, app.hum_instance))
            {
                audio::resume(mixer, app.hum_instance);
            }
            else
            {
                audio::pause(mixer, app.hum_instance);
            }
        }
        if (ui::button(panel_frame, "stop hum (fade)"))
        {
            audio::stop(mixer, app.hum_instance, 0.5f);
        }
        _end_row(panel_frame);
        ui::text(panel_frame, ui::format(panel_frame, "elapsed %.2f s", audio::elapsed(mixer, app.hum_instance)));
    }
    ui::slider(panel_frame, "hum volume", &app.hum_volume, {.maximum = 1.0, .show_value = true});
    ui::slider(panel_frame, "hum pitch", &pitch, {.minimum = 0.5, .maximum = 2.0, .show_value = true});
    ui::checkbox(panel_frame, "orbit the listener", &orbit);
    ui::slider(panel_frame, "orbit radius", &orbit_radius, {.minimum = 0.5, .maximum = 10.0, .show_value = true});
    ui::text(panel_frame, ui::format(panel_frame, "hum at %.1f, %.1f, %.1f", app.hum_position.x, app.hum_position.y, app.hum_position.z));

    _section(panel_frame, "bus and master");
    float32_t effects_volume = audio::volume(mixer, app.effects);
    if (ui::slider(panel_frame, "effects bus", &effects_volume, {.maximum = 1.0, .show_value = true}).changed)
    {
        audio::set_volume(mixer, app.effects, effects_volume);
    }
    float32_t master = audio::master_volume(mixer);
    if (ui::slider(panel_frame, "master", &master, {.maximum = 1.0, .show_value = true}).changed)
    {
        audio::set_master_volume(mixer, master);
    }
    _begin_row(panel_frame, "bus buttons");
    if (ui::button(panel_frame, "pause bus"))
    {
        audio::pause(mixer, app.effects);
    }
    if (ui::button(panel_frame, "resume bus"))
    {
        audio::resume(mixer, app.effects);
    }
    if (ui::button(panel_frame, "stop bus"))
    {
        audio::stop(mixer, app.effects, 0.2f);
    }
    _end_row(panel_frame);

    _section(panel_frame, "music (set_music crossfades)");
    _begin_row(panel_frame, "music buttons");
    if (ui::button(panel_frame, loop->music_a ? "play drone A" : "play drone B"))
    {
        audio::set_music(mixer, loop->music_a ? loop->drone_a : loop->drone_b, 1.5f);
        loop->music_a = !loop->music_a;
        app.music_stopping = false; // a crossfade: the music plays on
    }
    if (ui::button(panel_frame, "stop music"))
    {
        audio::stop(mixer, audio::music(mixer), 1.0f);
        app.music_stopping = true;
    }
    _end_row(panel_frame);
    ui::text(panel_frame, ui::format(panel_frame, "music %s", audio::is_playing(mixer, audio::music(mixer)) ? "playing" : "stopped"));
    _end_readout(panel_frame);
    ui::end(panel_frame);

    if (loop->selftest)
    {
        _selftest_step(&app, &loop->test);
        if (application::frame_index() >= SELFTEST_FRAMES && !loop->test.finished)
        {
            _check(&loop->test, false, "the selftest stalled");
            application::request_quit();
        }
    }

    bool take_screenshot = loop->screenshot_path && application::frame_index() + 1 >= loop->screenshot_frame;
    color_t clear = color(0.08f, 0.1f, 0.12f);
    if (!loop->software)
    {
        graphics::commands_t frame = graphics::begin_frame(loop->gpu);
        if (!handle_is_valid(frame.handle))
        {
            return;
        }
        if (graphics::begin_window(frame, window))
        {
            graphics::pass_description_t pass = {};
            pass.color_targets[0].clear = clear;
            graphics::begin_pass(frame, pass);
            graphics::end_pass(frame);
            ui::render(panel, frame);
            if (take_screenshot)
            {
                graphics::screenshot(loop->gpu, loop->screenshot_path);
            }
            graphics::end_window(frame);
        }
        graphics::end_frame(frame);
    }
    else
    {
        if (take_screenshot)
        {
            ui::screenshot(panel, loop->screenshot_path);
        }
        ui::present(panel, clear);
    }
    if (take_screenshot)
    {
        application::request_quit();
    }
    if (loop->close_after && application::frame_index() >= loop->close_after)
    {
        application::request_quit();
    }
    _rest_step(&loop->rest, panel, loop->rest.active ? (running ? "the hum running" : app.music_stopping ? "the music fading out"
                                                                                                         : "nothing running")
                                                     : "");
}

int main(int argument_count, char **arguments)
{
    const char *screenshot_path = nullptr;
    uint32_t screenshot_frame = 12;
    uint32_t close_after = 0;
    bool software = false;
    bool selftest = false;
    bool rest = false;
    bool track_memory = false;
    bool pinned = false;
    float64_t pinned_playhead = 0.0;
    for (int index = 1; index < argument_count; index++)
    {
        const char *argument = arguments[index];
        bool has_value = index + 1 < argument_count;
        if (strcmp(argument, "--screenshot") == 0 && has_value)
        {
            screenshot_path = arguments[++index];
        }
        else if (strcmp(argument, "--frames") == 0 && has_value)
        {
            screenshot_frame = (uint32_t)atoi(arguments[++index]);
        }
        else if (strcmp(argument, "--close-after") == 0 && has_value)
        {
            close_after = (uint32_t)strtoul(arguments[++index], nullptr, 10);
        }
        else if (strcmp(argument, "--playhead") == 0 && has_value)
        {
            pinned = true;
            pinned_playhead = strtod(arguments[++index], nullptr);
        }
        else if (strcmp(argument, "--software") == 0)
        {
            software = true;
        }
        else if (strcmp(argument, "--selftest") == 0)
        {
            selftest = true;
        }
        else if (strcmp(argument, "--rest") == 0)
        {
            rest = true;
        }
        else if (strcmp(argument, "--track-memory") == 0)
        {
            track_memory = true;
        }
    }

    allocator_t *allocator = nullptr;
    tracking_allocator_t tracking = {};
    allocator_t tracked = {};
    if (track_memory)
    {
        tracking_init(&tracking);
        tracking_set_scope(&tracking, "audio");
        tracked = tracking_allocator(&tracking);
        allocator = &tracked;
    }
    allocator_t *owner = allocator ? allocator : allocator_default();

    if (!application::init({.allocator = allocator, .no_gamepads = true})) // nothing here takes a pad
    {
        log_error("%s", error());
        return 1;
    }
    application::window_t window = application::make_window({.title = "pyco base - audio", .width = 720, .height = 820, .hidden = selftest || rest});
    if (!application::is_valid(window))
    {
        log_error("%s", error());
        return 1;
    }
    // The selftest's window is hidden, and a hidden window is drawn through the software backend,
    // as imaging's selftest is.
    graphics::context_t gpu = {};
    if (!software && !selftest)
    {
        gpu = graphics::create({.debug = true, .allocator = allocator});
        if (!graphics::is_valid(gpu) || !graphics::claim(gpu, window, {}))
        {
            log_error("%s", error());
            return 1;
        }
    }
    else
    {
        software = true;
    }
    ui::context_t panel = ui::create({.allocator = allocator, .graphics = gpu, .window = window});
    audio::context_t mixer = audio::create({.allocator = allocator});
    if (!ui::is_valid(panel) || !audio::is_valid(mixer))
    {
        log_error("%s", error());
        return 1;
    }
    if (screenshot_path)
    {
        ui::set_motion_scale(panel, 0.0f); // a picture must not read the clock
    }

    static app_t app = {};
    app.window = window;
    app.mixer = mixer;
    app.hum_volume = 0.8f;
    app.pinned = pinned;
    app.waveform.playhead = pinned_playhead;
    audio::sound_t beep = make_beep(mixer, owner);
    app.hum = make_tone(mixer, owner, 110.0f, 0.35f, 0.25f, "hum", &app.hum_samples);
    audio::sound_t drone_a = make_tone(mixer, owner, 55.0f, 0.5f, 0.2f, "drone a");
    audio::sound_t drone_b = make_tone(mixer, owner, 82.4f, 0.3f, 0.2f, "drone b");
    app.effects = audio::make_bus(mixer, "effects");

    static loop_t loop = {};
    loop.app = &app;
    loop.panel = panel;
    loop.gpu = gpu;
    loop.software = software;
    loop.selftest = selftest;
    loop.screenshot_path = screenshot_path;
    loop.screenshot_frame = screenshot_frame;
    loop.close_after = close_after;
    loop.rest.active = rest;
    loop.beep = beep;
    loop.drone_a = drone_a;
    loop.drone_b = drone_b;
    loop.pitch = 1.0f;
    loop.orbit_radius = 3.0f;
    loop.music_a = true;
    // At rest until there is a reason to draw, at every level. A run that counts
    // frames or drives a hidden window states none of its own and runs continuously (decision 9);
    // --rest holds every level to sixty a second, so its frames come whatever the program asks.
    if (rest)
    {
        application::set_pacing({.foreground = application::pacing_capped(60.0f), .background = application::pacing_capped(60.0f), .unseen = application::pacing_capped(60.0f)});
        application::rest_begin(&loop.rest.state);
    }
    else if (!screenshot_path && !close_after && !selftest)
    {
        application::set_pacing({.foreground = application::pacing_on_demand(), .background = application::pacing_on_demand(), .unseen = application::pacing_on_demand()});
    }
    application::run(_frame, &loop);
    selftest_t &test = loop.test;

    int32_t result = loop.rest.failed ? 1 : 0;
    if (selftest)
    {
        printf("audio selftest: %u check(s), %u failure(s)\n", test.checks, test.failures);
        result = test.failures || !test.finished ? 1 : 0;
    }

    audio::destroy(mixer, drone_b);
    audio::destroy(mixer, drone_a);
    audio::destroy(mixer, app.hum);
    audio::destroy(mixer, beep);
    audio::destroy(mixer, app.effects);
    audio::destroy(mixer);
    audio::free(&app.hum_samples);
    ui::destroy(panel);
    if (graphics::is_valid(gpu))
    {
        graphics::destroy(gpu);
    }
    application::destroy(window);
    application::shutdown();
    if (track_memory)
    {
        tracking_stats_t stats = tracking_stats(&tracking);
        log_info("audio: %llu live block(s), %llu byte(s); peak %llu", (unsigned long long)stats.live_count, (unsigned long long)stats.live_bytes, (unsigned long long)stats.peak_bytes);
        result = (!tracking_check(&tracking) || stats.live_count != 0) ? 1 : result;
        tracking_free(&tracking);
    }
    return result;
}
