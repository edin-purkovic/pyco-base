// motion - every kind of animation the library can draw, on pages you can watch.
//
// Motion is the one thing in this tree a screenshot cannot check, and it is worse than that: an
// animation is over by frame 12, so an ordinary `--frames 30` run pictures the settled state and
// says nothing about how it got there. So this example is a tool. **Play** replays the page from
// zero, the **scrubber** pauses it at a phase and draws it exactly there, and **speed** slows it
// to a tenth, which is where the difference between two easing curves actually shows.
//
// The page's clock is this example's own `phase`, advanced by ui::delta(builder) times the speed.
// Nothing here reads the wall clock, which is what lets --time pin it. On `application::run` and at
// rest until there is a reason to draw: the phase asks for its frames while Play is on, and the
// core's own motion asks for its own while anything it eases is on its way.
//
//   motion                                        the gpu backend
//   motion --software                             the shapes rasteriser (also the nographics build)
//   motion --page <name>                          by name subsequence: easing, spring, enter, states, ...
//   motion --time <seconds>                       pin the phase: what makes a screenshot of an animation mean anything
//   motion --play                                 start playing on the first frame
//   motion --speed <x>                            0.1 .. 2
//   motion --screenshot out.png [--frames N]
//   motion --theme <preset> --width N --height N --inspect
//   motion --track-memory --close-after N         exit 1 on a leak
//   motion --selftest                             drives the transport headlessly; exit 0 on pass
//
// Every page is written on the public API alone.

#include "pyco_base.h"
#include <string.h>
#include <stdlib.h>
#include <math.h>
#include <stdio.h>

using namespace pyco;

constexpr float32_t SIDEBAR_WIDTH = 168.0f;
constexpr float32_t TRANSPORT_HEIGHT = 44.0f;
constexpr float32_t PAGE_PADDING = 20.0f;
constexpr float32_t CARD = 96.0f;   // the side of the square most pages move about
constexpr float32_t TRACK = 260.0f; // how far a dot travels on the easing page

struct page_t
{
    const char *name;
    float32_t length; // seconds the page's own animation takes, for the scrubber's domain
};

static const page_t PAGES[] = {
    {"Easing", 1.6f},
    {"Spring", 2.4f},
    {"Enter and exit", 2.4f},
    {"States", 3.0f},
    {"Layers", 3.0f},
    {"Scroll", 3.0f},
    {"Text", 3.0f},
    {"Placement", 3.0f},
    {"Reveal", 2.4f},
    {"Stagger", 2.4f},
    {"Game HUD", 4.0f},
    {"Custom curve", 2.4f},
};

struct app_t
{
    uint32_t page;
    float32_t phase;
    float32_t speed;
    bool playing;
    bool loop;
    bool motion_off;
    ui::theme_preset_t preset;
    // the pages' own knobs
    bool open;    // enter and exit, reveal
    bool swapped; // placement
    uint32_t interrupt_frames;
    float32_t stagger_delay;
    // The custom page's curve. The app's value, as every authoring control's
    // is: the editor writes it in place and `curve_easing` hands it to easing_t's function door.
    ui::curve_t curve;
    uint32_t curve_preset;
    bool curve_fitted;
    bool sections[3];
    float32_t health;
    float32_t score;
    bool hud_hit;
};

// A card that a page animates. Drawn as a box so the core does the rounding and the shadow.
static ui::element_t _card(ui::builder_t frame, const char *id, float32_t x, float32_t y, float32_t size, color_t fill, float32_t opacity = 1.0f)
{
    return ui::box(frame, {.id = id,
                           .width = ui::fixed(size),
                           .height = ui::fixed(size),
                           .position = ui::position_t::absolute,
                           .offset = {x, y},
                           .style = {.fill = ui::solid(fill), .corner_radius = ui::corners(10.0f), .opacity = ui::points(opacity)}});
}

static void _caption(ui::builder_t frame, const char *value)
{
    ui::text(frame, value, {.style = {.text = ui::solid(ui::theme(frame).text_muted)}});
}

// ---- the pages -------------------------------------------------------------------------------

// 1. Every curve on its own track, released together, with the curve drawn beside each.
static void _page_easing(ui::builder_t frame, app_t *app)
{
    const ui::theme_t &tokens = ui::theme(frame);
    static const char *NAMES[] = {"linear", "out_quad", "out_cubic", "in_out_cubic", "out_back", "out_elastic", "out_bounce"};
    static const ui::easing_kind_t KINDS[] = {ui::easing_kind_t::linear, ui::easing_kind_t::out_quad, ui::easing_kind_t::out_cubic,
                                              ui::easing_kind_t::in_out_cubic, ui::easing_kind_t::out_back, ui::easing_kind_t::out_elastic,
                                              ui::easing_kind_t::out_bounce};
    _caption(frame, "The same journey through seven curves, released together. Scrub, or slow it to a tenth.");
    ui::spacer(frame, 8.0f);
    float32_t amount = clamp(app->phase / 1.2f, 0.0f, 1.0f);
    for (uint32_t index = 0; index < PYCO_COUNT_OF(KINDS); index++)
    {
        ui::begin_box(frame, {.id = NAMES[index], .width = ui::grow(), .height = ui::fixed(30.0f), .direction = ui::direction_t::row, .align_y = ui::alignment_t::center, .gap = ui::points(10.0f)});
        ui::box(frame, {.id = "label", .width = ui::fixed(96.0f)});
        ui::text(frame, NAMES[index], {.style = {.text = ui::solid(tokens.text_muted)}});
        ui::element_t track = ui::box(frame, {.id = "track", .width = ui::fixed(TRACK), .height = ui::fixed(20.0f)});
        ui::render_buffer_t buffer = ui::element_render(frame, track);
        ui::add_rect(buffer, {0.0f, 9.0f, TRACK, 2.0f}, {.fill = ui::solid(tokens.divider)});
        // The curve itself, so the shape and the motion it produces are side by side.
        vector2_t plot[33];
        for (uint32_t step = 0; step < PYCO_COUNT_OF(plot); step++)
        {
            float32_t t = (float32_t)step / (float32_t)(PYCO_COUNT_OF(plot) - 1);
            plot[step] = {t * 60.0f, 18.0f - clamp(ui::easing_evaluate({KINDS[index]}, t), -0.4f, 1.4f) * 14.0f};
        }
        float32_t eased = ui::easing_evaluate({KINDS[index]}, amount);
        ui::add_rect(buffer, {eased * (TRACK - 16.0f), 2.0f, 16.0f, 16.0f}, {.fill = ui::solid(tokens.accent), .corner_radius = ui::corners(8.0f)});
        ui::element_t curve = ui::box(frame, {.id = "curve", .width = ui::fixed(60.0f), .height = ui::fixed(20.0f)});
        ui::add_stroke(ui::element_render(frame, curve), plot, PYCO_COUNT_OF(plot), {.width = ui::points(1.0f), .paint = ui::solid(tokens.text_muted)});
        ui::end_box(frame);
    }
}

// 2. The same target through both integrators, and an interruption that shows why the second exists.
static void _page_spring(ui::builder_t frame, app_t *app)
{
    const ui::theme_t &tokens = ui::theme(frame);
    _caption(frame, "An eased value re-times from where it is. A spring keeps its speed - which is what");
    _caption(frame, "overshoot and weight are made of. Press Interrupt mid-flight and watch them part.");
    ui::spacer(frame, 10.0f);
    if (ui::button(frame, "Interrupt", {.kind = ui::button_kind_t::secondary}))
    {
        app->interrupt_frames = 1;
    }
    ui::spacer(frame, 10.0f);
    // The target flips halfway through the page, and Interrupt flips it again wherever it is.
    bool far_end = app->phase > 0.6f;
    if (app->interrupt_frames > 0)
    {
        far_end = !far_end;
    }
    float32_t target = far_end ? TRACK : 0.0f;
    float32_t eased = ui::animate(frame, ui::id(frame, "eased"), target, ui::points(0.5f)).value;
    float32_t sprung = ui::spring(frame, ui::id(frame, "sprung"), target).value;
    const char *labels[2] = {"animate", "spring"};
    float32_t values[2] = {eased, sprung};
    for (uint32_t index = 0; index < 2; index++)
    {
        ui::begin_box(frame, {.id = labels[index], .width = ui::grow(), .height = ui::fixed(48.0f), .direction = ui::direction_t::row, .align_y = ui::alignment_t::center, .gap = ui::points(10.0f)});
        ui::text(frame, labels[index], {.width = ui::fixed(70.0f), .style = {.text = ui::solid(tokens.text_muted)}});
        ui::element_t track = ui::box(frame, {.id = "track", .width = ui::fixed(TRACK + 40.0f), .height = ui::fixed(40.0f)});
        ui::render_buffer_t buffer = ui::element_render(frame, track);
        ui::add_rect(buffer, {0.0f, 19.0f, TRACK + 40.0f, 2.0f}, {.fill = ui::solid(tokens.divider)});
        ui::add_rect(buffer, {clamp(values[index], -20.0f, TRACK + 8.0f), 4.0f, 32.0f, 32.0f},
                     {.fill = ui::solid(index == 0 ? tokens.accent : tokens.chart.series[1]), .corner_radius = ui::corners(16.0f)});
        ui::end_box(frame);
    }
}

// 3. A card that fades, rises, scales and all three, in both directions - and stops being
// declared only once `settled` says it may.
static void _page_enter(ui::builder_t frame, app_t *app)
{
    const ui::theme_t &tokens = ui::theme(frame);
    _caption(frame, "settled is what lets a caller stop declaring something: the counter is what is left.");
    _caption(frame, "The scrubber drives this: open for the first half of the page, gone for the second.");
    ui::spacer(frame, 8.0f);
    ui::checkbox(frame, "open", &app->open);
    ui::spacer(frame, 10.0f);
    static const char *NAMES[] = {"fade", "rise", "scale", "all three"};
    uint32_t declared = 0;
    ui::begin_box(frame, {.id = "row", .width = ui::grow(), .height = ui::fixed(CARD + 40.0f), .direction = ui::direction_t::row, .gap = ui::points(16.0f)});
    for (uint32_t index = 0; index < PYCO_COUNT_OF(NAMES); index++)
    {
        ui::begin_box(frame, {.id = NAMES[index], .width = ui::fixed(CARD + 20.0f), .height = ui::grow()});
        ui::animation_t opening = ui::animate(frame, ui::id(frame, "phase"), app->open ? 1.0f : 0.0f, ui::points(0.35f));
        if (opening.value > 0.001f)
        {
            declared++;
            float32_t t = opening.value;
            float32_t size = index == 2 || index == 3 ? CARD * interpolate(0.6f, 1.0f, t) : CARD;
            float32_t rise = index == 1 || index == 3 ? interpolate(24.0f, 0.0f, t) : 0.0f;
            float32_t alpha = index == 0 || index == 3 ? t : 1.0f;
            _card(frame, "card", (CARD - size) * 0.5f, rise + (CARD - size) * 0.5f, size, tokens.accent, alpha);
        }
        ui::box(frame, {.id = "spacer", .height = ui::fixed(CARD + 8.0f)});
        _caption(frame, NAMES[index]);
        ui::end_box(frame);
    }
    ui::end_box(frame);
    ui::text(frame, ui::format(frame, "cards declared this frame: %u of 4", declared));
}

// 4. Every control, so a pointer moved quickly across them is the check.
static void _page_states(ui::builder_t frame, app_t *app)
{
    PYCO_UNUSED(app);
    _caption(frame, "Move the pointer across these quickly. Every one ramps between its states, and no");
    _caption(frame, "component knows anything about it: the core answers a weight per state.");
    ui::spacer(frame, 10.0f);
    for (uint32_t row = 0; row < 3; row++)
    {
        ui::begin_box(frame, {.key = row + 1, .width = ui::grow(), .height = ui::fit(), .direction = ui::direction_t::row, .gap = ui::points(10.0f), .align_y = ui::alignment_t::center});
        ui::button(frame, "Primary", {.kind = ui::button_kind_t::primary});
        ui::button(frame, "Secondary");
        ui::button(frame, "Ghost", {.kind = ui::button_kind_t::ghost});
        ui::button(frame, "Danger", {.kind = ui::button_kind_t::danger});
        ui::end_box(frame);
        ui::spacer(frame, 8.0f);
    }
    static bool check = true;
    static bool toggle = false;
    static uint32_t segment = 1;
    static const char *SEGMENTS[] = {"Design", "Code", "Preview"};
    ui::begin_box(frame, {.id = "controls", .width = ui::grow(), .height = ui::fit(), .direction = ui::direction_t::row, .gap = ui::points(16.0f), .align_y = ui::alignment_t::center});
    ui::checkbox(frame, "check", &check);
    ui::toggle(frame, "toggle", &toggle);
    ui::button_group(frame, SEGMENTS, PYCO_COUNT_OF(SEGMENTS), &segment);
    ui::end_box(frame);
}

// 5. Every layer kind, opened and dismissed, so the asymmetric exit is watchable.
static void _page_layers(ui::builder_t frame, app_t *app)
{
    PYCO_UNUSED(app);
    _caption(frame, "A popup grows out of its anchor's corner and does not shrink on the way out: a shape");
    _caption(frame, "drawing itself back in reads as an undo, and what happened was a choice being made.");
    ui::spacer(frame, 10.0f);
    ui::begin_box(frame, {.id = "row", .width = ui::grow(), .height = ui::fit(), .direction = ui::direction_t::row, .gap = ui::points(12.0f)});
    if (ui::button(frame, "Menu"))
    {
        ui::open_popup(frame, "menu");
    }
    if (ui::begin_popup(frame, "menu"))
    {
        ui::menu_item(frame, "Open");
        ui::menu_item(frame, "Save");
        ui::menu_separator(frame);
        ui::menu_item(frame, "Close");
        ui::end_popup(frame);
    }
    static uint32_t chosen = 0;
    static const char *FORMATS[] = {"PNG", "JPEG", "WebP"};
    ui::dropdown(frame, "Format", FORMATS, PYCO_COUNT_OF(FORMATS), &chosen, 140.0f);
    if (ui::button(frame, "Dialog"))
    {
        ui::open_modal(frame, "dialog");
    }
    ui::button(frame, "Hover me");
    ui::tooltip(frame, "A tooltip fades and rises a few points.");
    ui::end_box(frame);
    if (ui::begin_modal(frame, "dialog", {.width = 320.0f}))
    {
        ui::text(frame, "A modal fades and does not travel.");
        ui::spacer(frame, 6.0f);
        _caption(frame, "Its dimmed page is an item inside the same root, so anything that moved the sheet would move the dimmer with it.");
        ui::spacer(frame, 10.0f);
        // dialog_buttons closes the modal itself - "either answer closes the modal" - so the
        // result is only what an app acts *on*. Closing it again here was a second dismissal in
        // the same frame, which is what made the exit instant until the core learned that
        // closing a leaving layer is a no-op.
        ui::dialog_buttons(frame, "Close");
        ui::end_modal(frame);
    }
}

// 6. scroll_to and the smoothed notch, with the cancel to try by hand.
static void _page_scroll(ui::builder_t frame, app_t *app)
{
    const ui::theme_t &tokens = ui::theme(frame);
    _caption(frame, "Press a row to glide to it, then turn the wheel mid-flight: the animation is cancelled");
    _caption(frame, "on the frame the wheel arrives. With smooth wheel on, a notch glides instead of jumping.");
    ui::spacer(frame, 8.0f);
    static bool smooth = true;
    ui::checkbox(frame, "smooth wheel (a notch, never a trackpad's own travel)", &smooth);
    ui::spacer(frame, 8.0f);
    ui::begin_box(frame, {.id = "row", .width = ui::grow(), .height = ui::fixed(240.0f), .direction = ui::direction_t::row, .gap = ui::points(12.0f)});
    uint64_t list_id = ui::id(frame, "list");
    ui::begin_box(frame, {.id = "buttons", .width = ui::fixed(120.0f), .height = ui::grow(), .gap = ui::points(6.0f)});
    for (uint32_t target = 0; target < 4; target++)
    {
        if (ui::button(frame, ui::format(frame, "row %u", target * 20), {.width = 110.0f}))
        {
            ui::scroll_to(frame, list_id, {0.0, (float64_t)(target * 20 * 26)});
        }
    }
    ui::end_box(frame);
    ui::begin_box(frame, {.id = "list",
                          .width = ui::grow(),
                          .height = ui::grow(),
                          .overflow = ui::overflow_t::scroll_y,
                          .scrollbars = true,
                          .smooth_wheel = smooth,
                          .style = {.fill = ui::solid(tokens.background_recessed), .corner_radius = ui::corners(tokens.corner_radius)}});
    for (uint32_t row = 0; row < 80; row++)
    {
        ui::begin_box(frame, {.key = row + 1, .width = ui::grow(), .height = ui::fixed(26.0f), .padding = ui::edges(10.0f, 0.0f), .align_y = ui::alignment_t::center});
        ui::text(frame, ui::format(frame, "row %u", row));
        ui::end_box(frame);
    }
    ui::end_box(frame);
    ui::end_box(frame);
    PYCO_UNUSED(app);
}

// 7. A dialogue box typing in, with the box outlined so the box *not* growing is what you see.
static void _page_text(ui::builder_t frame, app_t *app)
{
    const ui::theme_t &tokens = ui::theme(frame);
    const char *line = "The layout is the whole string's at every fraction, so the box was already this size "
                       "and nothing beside it reflows as the words arrive.";
    float32_t reveal = clamp(app->phase / 2.4f, 0.0f, 1.0f);
    _caption(frame, "Measured whole, drawn in part. The outline is the element: watch it not move.");
    ui::spacer(frame, 10.0f);
    ui::begin_box(frame, {.id = "sheet",
                          .width = ui::fixed(420.0f),
                          .padding = ui::edges(14.0f),
                          .style = {.fill = ui::solid(tokens.background_raised),
                                    .border = ui::solid(tokens.border),
                                    .border_width = ui::points(1.0f),
                                    .corner_radius = ui::corners(tokens.corner_radius)}});
    ui::text(frame, line, {.wrap = pyco::text::wrap_t::word, .width = ui::grow(), .reveal = ui::points(reveal), .reveal_fade = ui::points(4.0f)});
    ui::end_box(frame);
    ui::spacer(frame, 16.0f);
    ui::begin_box(frame, {.id = "centred", .width = ui::fixed(420.0f), .padding = ui::edges(14.0f), .style = {.border = ui::solid(tokens.divider), .border_width = ui::points(1.0f)}});
    ui::text(frame, "centred text does not creep outward as it arrives",
             {.align = pyco::text::align_t::center, .width = ui::grow(), .reveal = ui::points(reveal)});
    ui::end_box(frame);
}

// 8. A list that reorders, and a row that stays pressable throughout.
static void _page_placement(ui::builder_t frame, app_t *app)
{
    const ui::theme_t &tokens = ui::theme(frame);
    _caption(frame, "The solve moved them, so the solve eases them. Press a row while it is in flight:");
    _caption(frame, "the pointer hits where it is drawn, because the offset is in the rectangle itself.");
    ui::spacer(frame, 8.0f);
    if (ui::button(frame, "Shuffle"))
    {
        app->swapped = !app->swapped;
    }
    ui::spacer(frame, 10.0f);
    static const char *ROWS[] = {"alpha", "beta", "gamma", "delta", "epsilon"};
    static bool pressed[PYCO_COUNT_OF(ROWS)] = {};
    ui::begin_box(frame, {.id = "list", .width = ui::fixed(320.0f), .height = ui::fit(), .gap = ui::points(6.0f)});
    for (uint32_t position = 0; position < PYCO_COUNT_OF(ROWS); position++)
    {
        uint32_t which = app->swapped ? (uint32_t)PYCO_COUNT_OF(ROWS) - 1 - position : position;
        ui::item_t row = ui::item(frame,
                                  {.id = ROWS[which],
                                   .width = ui::grow(),
                                   .height = ui::fixed(34.0f),
                                   .padding = ui::edges(12.0f, 0.0f),
                                   .align_y = ui::alignment_t::center,
                                   .motion = {.enabled = true},
                                   .style = {.fill = ui::solid(pressed[which] ? tokens.accent : tokens.surface), .corner_radius = ui::corners(tokens.corner_radius)}},
                                  {.buttons = ui::POINTER_BUTTON_LEFT, .cursor = application::cursor_t::pointer});
        if (row.clicked)
        {
            pressed[which] = !pressed[which];
        }
    }
    ui::end_box(frame);
}

// 9. revealed(): an accordion with no natural height for the caller to measure.
static void _page_reveal(ui::builder_t frame, app_t *app)
{
    const ui::theme_t &tokens = ui::theme(frame);
    _caption(frame, "revealed(fraction) is solved as fit and clipped to a part of it, so the rows inside are");
    _caption(frame, "laid out at their natural size - uncovered rather than squashed - and nothing is measured.");
    ui::spacer(frame, 10.0f);
    static const char *TITLES[] = {"General", "Appearance", "Advanced"};
    for (uint32_t index = 0; index < PYCO_COUNT_OF(TITLES); index++)
    {
        ui::begin_box(frame, {.id = TITLES[index], .width = ui::fixed(360.0f), .height = ui::fit()});
        if (ui::button(frame, ui::format(frame, "%s %s", app->sections[index] ? "-" : "+", TITLES[index]), {.kind = ui::button_kind_t::ghost, .width = 360.0f}))
        {
            app->sections[index] = !app->sections[index];
        }
        float32_t open = ui::animate(frame, ui::id(frame, "open"), app->sections[index] ? 1.0f : 0.0f, ui::points(0.25f)).value;
        ui::begin_box(frame, {.id = "body",
                              .width = ui::grow(),
                              .height = ui::revealed(open),
                              .padding = ui::edges(12.0f),
                              .gap = ui::points(6.0f),
                              .style = {.fill = ui::solid(tokens.background_recessed), .corner_radius = ui::corners(tokens.corner_radius)}});
        for (uint32_t row = 0; row < 3 + index; row++)
        {
            ui::text(frame, ui::format(frame, "%s setting %u", TITLES[index], row + 1));
        }
        ui::end_box(frame);
        ui::spacer(frame, 6.0f);
        ui::end_box(frame);
    }
    PYCO_UNUSED(app);
}

// 10. Rows entering with a delay each, driven by first_frame.
static void _page_stagger(ui::builder_t frame, app_t *app)
{
    const ui::theme_t &tokens = ui::theme(frame);
    _caption(frame, "first_frame is the question every entrance begins with: was there no element with");
    _caption(frame, "this id last frame. The delay per row is what turns twelve entrances into a cascade.");
    ui::spacer(frame, 8.0f);
    ui::slider(frame, "delay per row", &app->stagger_delay, {.maximum = 0.08, .decimals = 3, .width = 300.0f, .unit = "s"});
    ui::spacer(frame, 10.0f);
    // The whole set is rebuilt whenever the page is replayed, so every row is new again.
    ui::begin_box(frame, {.id = "list", .key = (uint64_t)(app->phase < 0.05f ? 1 : 2), .width = ui::fixed(360.0f), .gap = ui::points(6.0f)});
    for (uint32_t row = 0; row < 12; row++)
    {
        ui::begin_box(frame, {.key = row + 1, .width = ui::grow(), .height = ui::fixed(24.0f)});
        // Its own clock, so the delay is a delay and not a shorter animation.
        float32_t started = app->phase - (float32_t)row * app->stagger_delay;
        float32_t t = clamp(started / 0.3f, 0.0f, 1.0f);
        float32_t eased = ui::easing_evaluate({ui::easing_kind_t::out_cubic}, t);
        ui::box(frame, {.id = "bar",
                        .width = ui::fixed(interpolate(40.0f, 360.0f, eased)),
                        .height = ui::grow(),
                        .style = {.fill = ui::solid(tokens.chart.series[row % 8]), .corner_radius = ui::corners(4.0f), .opacity = ui::points(eased)}});
        ui::end_box(frame);
    }
    ui::end_box(frame);
}

// 11. The page that proves the claim: five kinds of motion in one HUD, none the same shape.
static void _page_hud(ui::builder_t frame, app_t *app)
{
    const ui::theme_t &tokens = ui::theme(frame);
    _caption(frame, "A health bar with a delayed ghost behind it, a score counting up, damage numbers");
    _caption(frame, "floating and fading, a low-health pulse that is pure sinf, and a toast that leaves.");
    ui::spacer(frame, 10.0f);
    if (ui::button(frame, "Take a hit", {.kind = ui::button_kind_t::danger}))
    {
        app->health = maximum(app->health - 0.22f, 0.0f);
        app->score += 250.0f;
        app->hud_hit = true;
    }
    ui::spacer(frame, 12.0f);
    // The bar: the fill follows at once, the ghost behind it catches up slowly - which is what
    // makes a hit readable as an amount rather than as a new number.
    float32_t fill = ui::animate(frame, ui::id(frame, "health"), app->health, ui::points(0.15f)).value;
    float32_t ghost = ui::animate(frame, ui::id(frame, "ghost"), app->health, ui::points(0.9f)).value;
    // The pulse needs no state at all: it is a function of the clock.
    float32_t pulse = app->health < 0.35f ? 0.5f + 0.5f * sinf(app->phase * 8.0f) : 0.0f;
    ui::element_t bar = ui::box(frame, {.id = "bar", .width = ui::fixed(360.0f), .height = ui::fixed(26.0f)});
    ui::render_buffer_t buffer = ui::element_render(frame, bar);
    ui::add_rect(buffer, {0.0f, 0.0f, 360.0f, 26.0f}, {.fill = ui::solid(tokens.background_recessed), .corner_radius = ui::corners(6.0f)});
    ui::add_rect(buffer, {0.0f, 0.0f, 360.0f * ghost, 26.0f}, {.fill = ui::solid(tokens.warning), .corner_radius = ui::corners(6.0f)});
    color_t health_color = color_interpolate(tokens.success, tokens.danger, 1.0f - app->health);
    ui::add_rect(buffer, {0.0f, 0.0f, 360.0f * fill, 26.0f},
                 {.fill = ui::solid(color_interpolate(health_color, tokens.text, pulse * 0.35f)), .corner_radius = ui::corners(6.0f)});
    ui::spacer(frame, 10.0f);
    float32_t shown = ui::animate(frame, ui::id(frame, "score"), app->score, ui::points(0.6f)).value;
    ui::text(frame, ui::format(frame, "score %u", (uint32_t)(shown + 0.5f)), {.style = {.font_size = ui::points(28.0f)}});
    ui::spacer(frame, 8.0f);
    // A damage number: its own little clock, floating up and fading out.
    float32_t hit = ui::animate(frame, ui::id(frame, "hit"), app->hud_hit ? 1.0f : 0.0f, ui::points(0.7f)).value;
    if (app->hud_hit && hit > 0.98f)
    {
        app->hud_hit = false; // the caller stops asking, and the value comes back down
    }
    ui::begin_box(frame, {.id = "floaters", .width = ui::grow(), .height = ui::fixed(70.0f)});
    if (hit > 0.001f && hit < 0.999f)
    {
        ui::box(frame, {.id = "damage",
                        .width = ui::fixed(70.0f),
                        .height = ui::fixed(26.0f),
                        .position = ui::position_t::absolute,
                        .offset = {40.0f, interpolate(40.0f, 0.0f, hit)},
                        .style = {.fill = ui::solid(tokens.danger), .corner_radius = ui::corners(13.0f), .opacity = ui::points(1.0f - hit)}});
    }
    // A toast that arrives and leaves on its own, which is `settled` doing the deciding.
    float32_t toast = ui::animate(frame, ui::id(frame, "toast"), app->health < 0.35f ? 1.0f : 0.0f, ui::points(0.3f)).value;
    if (toast > 0.001f)
    {
        ui::begin_box(frame, {.id = "toast",
                              .width = ui::fixed(220.0f),
                              .height = ui::fixed(40.0f),
                              .position = ui::position_t::absolute,
                              .offset = {interpolate(260.0f, 160.0f, toast), 20.0f},
                              .padding = ui::edges(12.0f, 0.0f),
                              .align_y = ui::alignment_t::center,
                              .style = {.fill = ui::solid(tokens.background_raised),
                                        .border = ui::solid(tokens.danger),
                                        .border_width = ui::points(1.0f),
                                        .corner_radius = ui::corners(8.0f),
                                        .opacity = ui::points(toast)}});
        ui::text(frame, "health is low");
        ui::end_box(frame);
    }
    ui::end_box(frame);
    if (ui::button(frame, "Heal"))
    {
        app->health = 1.0f;
    }
}

static const char *const CUSTOM_PRESETS[] = {"linear", "out cubic", "in out cubic", "out back", "out bounce"};
static const ui::easing_kind_t CUSTOM_PRESET_KINDS[] = {ui::easing_kind_t::linear, ui::easing_kind_t::out_cubic,
                                                        ui::easing_kind_t::in_out_cubic, ui::easing_kind_t::out_back,
                                                        ui::easing_kind_t::out_bounce};

// 12. A curve the app owns, **authored**, feeding easing_t's function-pointer door.
//
// `curve_easing` is the door: an easing_t whose `custom` function evaluates the curve the
// editor is writing, so the dot below is moved by exactly what is being dragged above it - and the
// curve is the app's value, which is the authoring family's first rule. The library ships
// no curve here; it ships the editor.
static void _page_custom(ui::builder_t frame, app_t *app)
{
    const ui::theme_t &tokens = ui::theme(frame);
    _caption(frame, "easing_t's three doors: the standard kinds, a CSS cubic-bezier, and a function pointer.");
    _caption(frame, "Drag the points and the handles; the dot is moved by curve_easing over what you draw.");
    ui::spacer(frame, 10.0f);

    ui::begin_box(frame, {.id = "authoring", .width = ui::grow(), .direction = ui::direction_t::row, .gap = ui::points(16.0f)});
    // A `grow` inside a `fit` measures as its minimum, so the row says grow too - which is the
    // whole reason an editor given no width needs a parent that has one.
    ui::begin_box(frame, {.id = "left", .width = ui::fixed(300.0f), .gap = ui::points(6.0f)});
    // Every ease the library ships, through the same door an app uses: the ones that ARE cubics
    // come back exact, and `fitted` says so for the two that are not.
    ui::begin_box(frame, {.id = "presets", .direction = ui::direction_t::row, .gap = ui::points(8.0f), .align_y = ui::alignment_t::center});
    uint32_t chosen = app->curve_preset;
    if (ui::dropdown(frame, "Preset", CUSTOM_PRESETS, PYCO_COUNT_OF(CUSTOM_PRESETS), &chosen, 150.0f))
    {
        app->curve_preset = chosen;
        ui::curve_set_easing(&app->curve, CUSTOM_PRESET_KINDS[chosen], &app->curve_fitted);
        app->curve.minimum_y = -0.35f;
        app->curve.maximum_y = 1.35f;
    }
    ui::text_muted(frame, app->curve_fitted ? "fitted" : "exact");
    ui::end_box(frame);
    ui::curve_editor(frame, "##curve", &app->curve,
                     {.width = 300.0f, .height = 200.0f, .lock_ends = true, .interactions = ui::CURVE_INTERACTIVE, .readout = true, .decimals = 2});
    ui::end_box(frame);

    // The dot, moved by the curve through easing_t's function-pointer door and nothing else.
    ui::easing_t authored = ui::curve_easing(&app->curve);
    float32_t amount = clamp(app->phase / 1.2f, 0.0f, 1.0f);
    float32_t eased = ui::easing_evaluate(authored, amount);
    ui::begin_box(frame, {.id = "right", .width = ui::grow(), .gap = ui::points(6.0f)});
    _caption(frame, "curve_easing(&curve) is an easing_t; nothing below knows a curve exists.");
    ui::element_t track = ui::box(frame, {.id = "track",
                                          .width = ui::fixed(240.0f),
                                          .height = ui::fixed(200.0f),
                                          .style = {.fill = ui::solid(tokens.background_recessed), .corner_radius = ui::corners(tokens.corner_radius)}});
    ui::render_buffer_t buffer = ui::element_render(frame, track);
    vector2_t points[65];
    for (uint32_t step = 0; step < PYCO_COUNT_OF(points); step++)
    {
        float32_t t = (float32_t)step / (float32_t)(PYCO_COUNT_OF(points) - 1);
        points[step] = {20.0f + t * 200.0f, 170.0f - clamp(ui::easing_evaluate(authored, t), -0.5f, 1.5f) * 120.0f};
    }
    ui::add_stroke(buffer, points, PYCO_COUNT_OF(points), {.width = ui::points(2.0f), .paint = ui::solid(tokens.accent)});
    ui::add_rect(buffer, {16.0f + eased * 200.0f, 166.0f - eased * 120.0f, 10.0f, 10.0f},
                 {.fill = ui::solid(tokens.text), .corner_radius = ui::corners(5.0f)});
    ui::end_box(frame);
    ui::end_box(frame);
}

// ---- the shell -------------------------------------------------------------------------------

// Going to a page is one thing wherever it is asked from - the sidebar's rows, the transport's
// two steppers - because a page arrived at half way through its own animation shows the settled
// picture, which is the one thing this example exists not to do.
static void _go_to_page(app_t *app, uint32_t page)
{
    app->page = page;
    app->phase = 0.0f;
    app->playing = true;
}

// The steppers wrap: twelve pages walked with one button beats a button that stops working at
// either end, and the sidebar says where in the set the page is.
static uint32_t _step_page(uint32_t page, int32_t by)
{
    const int32_t count = (int32_t)PYCO_COUNT_OF(PAGES);
    return (uint32_t)(((int32_t)page + by + count) % count);
}

static void _draw(ui::builder_t frame, app_t *app)
{
    const ui::theme_t &tokens = ui::theme(frame);
    // The speed has to reach the *core's* motion, not only this example's own clock, or a page
    // built on animate() and spring() runs at full speed however slow the transport is set and
    // the stepper only changes the gaps between animations. A scale multiplies durations, so it
    // is the reciprocal: 0.1x is every animation taking ten times as long. Set here, at the top
    // of the frame, because it must be in force before the first animate() call below it - and
    // in one place, since two would drift. `motion off` wins outright, being the reduce-motion
    // switch rather than a speed.
    ui::set_motion_scale(ui::context(frame), app->motion_off ? 0.0f : 1.0f / app->speed);
    ui::begin_box(frame, {.id = "window", .width = ui::grow(), .height = ui::grow(), .style = {.fill = ui::solid(tokens.background)}});
    ui::begin_box(frame, {.id = "body", .width = ui::grow(), .height = ui::grow(), .direction = ui::direction_t::row});

    // the pages
    ui::begin_box(frame, {.id = "sidebar",
                          .width = ui::fixed(SIDEBAR_WIDTH),
                          .height = ui::grow(),
                          .padding = ui::edges(8.0f),
                          .gap = ui::points(2.0f),
                          .overflow = ui::overflow_t::scroll_y,
                          .scrollbars = true,
                          .style = {.fill = ui::solid(tokens.background_recessed)}});
    for (uint32_t index = 0; index < PYCO_COUNT_OF(PAGES); index++)
    {
        bool selected = index == app->page;
        // A row is a `begin_item` with its label *inside* it, and its height comes from that
        // label plus padding - the same shape the gallery's navigation column has. An `item` is
        // a leaf, so a label written after one is the row's sibling: a blank row to press and
        // the words beside it, which is what this was. The selected fill is `accent` and not
        // `surface_active` for the reason the gallery states: in the Default theme
        // `surface_active` and `background_recessed` are the same value, so a highlight in it is
        // invisible on a recessed strip.
        ui::item_t row = ui::begin_item(
            frame,
            {.id = PAGES[index].name,
             .width = ui::grow(),
             .padding = ui::edges(8.0f, 5.0f),
             .style = {.fill = selected ? ui::solid(tokens.accent) : (ui::interaction(frame, ui::id(frame, PAGES[index].name)).hovered ? ui::solid(tokens.surface_hovered) : ui::paint_t{}),
                       .corner_radius = ui::corners(tokens.corner_radius),
                       .text = ui::solid(selected ? tokens.text_on_accent : tokens.text_muted)}},
            {.role = ui::role_t::list_item, .cursor = application::cursor_t::pointer});
        ui::text(frame, PAGES[index].name);
        ui::end_box(frame);
        if (row.activated && !selected)
        {
            _go_to_page(app, index);
        }
    }
    ui::end_box(frame);

    // the page
    ui::begin_box(frame, {.id = "page", .width = ui::grow(), .height = ui::grow(), .padding = ui::edges(PAGE_PADDING), .overflow = ui::overflow_t::scroll_y, .scrollbars = true});
    ui::text(frame, PAGES[app->page].name, {.style = {.font_size = ui::points(20.0f)}});
    ui::spacer(frame, 8.0f);
    switch (app->page)
    {
    case 0:
        _page_easing(frame, app);
        break;
    case 1:
        _page_spring(frame, app);
        break;
    case 2:
        _page_enter(frame, app);
        break;
    case 3:
        _page_states(frame, app);
        break;
    case 4:
        _page_layers(frame, app);
        break;
    case 5:
        _page_scroll(frame, app);
        break;
    case 6:
        _page_text(frame, app);
        break;
    case 7:
        _page_placement(frame, app);
        break;
    case 8:
        _page_reveal(frame, app);
        break;
    case 9:
        _page_stagger(frame, app);
        break;
    case 10:
        _page_hud(frame, app);
        break;
    default:
        _page_custom(frame, app);
        break;
    }
    ui::end_box(frame);
    ui::end_box(frame); // body

    // the transport
    ui::begin_box(frame, {.id = "transport",
                          .width = ui::grow(),
                          .height = ui::fixed(TRANSPORT_HEIGHT),
                          .direction = ui::direction_t::row,
                          .align_y = ui::alignment_t::center,
                          .gap = ui::points(12.0f),
                          .padding = ui::edges(12.0f, 0.0f),
                          .style = {.fill = ui::solid(tokens.background_recessed)}});
    // [<<] [Play] [>>] - the two steppers walk the pages and the middle one runs the one that is
    // showing. One box of their own with a tight gap, so the three read as a transport rather
    // than as three controls that happen to be next to the scrubber.
    ui::begin_box(frame, {.id = "buttons", .direction = ui::direction_t::row, .align_y = ui::alignment_t::center, .gap = ui::points(4.0f)});
    uint32_t icon = 0;
    ui::icon_index(ui::builtin_icons(), "player-skip-back", &icon);
    if (ui::icon_button(frame, ui::builtin_icons(), icon, "##previous", {.tooltip = ui::format(frame, "Previous page (%s)", PAGES[_step_page(app->page, -1)].name)}))
    {
        _go_to_page(app, _step_page(app->page, -1));
    }
    ui::icon_index(ui::builtin_icons(), app->playing ? "player-pause" : "player-play", &icon);
    if (ui::icon_button(frame, ui::builtin_icons(), icon, app->playing ? "Pause" : "Play", {.kind = ui::button_kind_t::primary, .width = 96.0f}))
    {
        app->playing = !app->playing;
        if (app->playing && app->phase >= PAGES[app->page].length)
        {
            app->phase = 0.0f; // Play from the end is Play from the start
        }
    }
    ui::icon_index(ui::builtin_icons(), "player-skip-forward", &icon);
    if (ui::icon_button(frame, ui::builtin_icons(), icon, "##next", {.tooltip = ui::format(frame, "Next page (%s)", PAGES[_step_page(app->page, 1)].name)}))
    {
        _go_to_page(app, _step_page(app->page, 1));
    }
    ui::end_box(frame);
    float32_t length = PAGES[app->page].length;
    float32_t phase = app->phase;
    // Dragging the scrubber *is* pausing: the page is drawn at exactly the phase it is put at.
    if (ui::slider(frame, "##phase", &phase, {.maximum = (float64_t)length, .decimals = 2, .unit = "s", .show_value = true}).changed)
    {
        app->phase = phase;
        app->playing = false;
    }
    static const char *SPEEDS[] = {"0.1x", "0.25x", "0.5x", "1x", "2x"};
    static const float32_t SPEED_VALUES[] = {0.1f, 0.25f, 0.5f, 1.0f, 2.0f};
    uint32_t speed_index = 3;
    for (uint32_t index = 0; index < PYCO_COUNT_OF(SPEED_VALUES); index++)
    {
        speed_index = SPEED_VALUES[index] == app->speed ? index : speed_index;
    }
    ui::push_control_size(frame, ui::control_size_t::small); // a transport is a bar of small controls
    if (ui::button_group(frame, SPEEDS, PYCO_COUNT_OF(SPEEDS), &speed_index))
    {
        app->speed = SPEED_VALUES[speed_index];
    }
    ui::pop_control_size(frame);
    ui::checkbox(frame, "loop", &app->loop);
    // The reduce-motion switch a person would actually flip, and the one every page still works
    // with: a scale of 0 is the code that has no motion in it. What it sets is at the top of this
    // function, with the speed, since the two are one number.
    ui::checkbox(frame, "motion off", &app->motion_off);
    ui::end_box(frame);
    ui::end_box(frame); // window
}

// What the phase does to a page's own knobs. The pages whose whole content is an animation have
// to be driven by *something*, or Play shows a still picture and --time pins nothing - so the
// scrubber is their driver and their buttons are the hands-on way in. Applied whether or not the
// clock is running, which is what makes a scrubbed phase and a played one the same picture.
static void _script(app_t *app)
{
    // Here rather than in _advance, which returns early when the clock is not running: an
    // Interrupt pressed while the page is paused has to expire too, or the spring page is stuck
    // pointing the other way for ever.
    if (app->interrupt_frames > 0)
    {
        app->interrupt_frames--;
    }
    float32_t phase = app->phase;
    switch (app->page)
    {
    case 2: // enter and exit: open for the first half, gone for the second
        app->open = phase < 1.2f;
        break;
    case 7: // placement: the list reorders halfway through
        app->swapped = phase > 1.5f;
        break;
    case 8: // reveal: the three sections unfold one after another and shut again
        app->sections[0] = phase > 0.1f && phase < 2.0f;
        app->sections[1] = phase > 0.5f && phase < 1.8f;
        app->sections[2] = phase > 0.9f && phase < 1.6f;
        break;
    case 10: // the HUD: three hits, then a heal, so the whole thing plays
    {
        float32_t hits = phase > 0.6f ? 1.0f : 0.0f;
        hits += phase > 1.3f ? 1.0f : 0.0f;
        hits += phase > 1.9f ? 1.0f : 0.0f;
        bool healed = phase > 3.2f;
        float32_t scripted = healed ? 1.0f : maximum(1.0f - hits * 0.24f, 0.05f);
        if (scripted != app->health)
        {
            app->hud_hit = !healed && scripted < app->health;
            app->health = scripted;
            app->score = hits * 250.0f;
        }
        break;
    }
    default:
        break;
    }
}

// The page's own clock. Nothing here reads the wall clock, which is what lets --time pin it - and
// a clock that moves only in the frames there are asks for the next one while it runs.
static void _advance(ui::builder_t frame, app_t *app)
{
    if (!app->playing)
    {
        return;
    }
    ui::request_frame(frame);
    app->phase += ui::delta(frame) * app->speed;
    if (app->phase >= PAGES[app->page].length)
    {
        app->phase = app->loop ? 0.0f : PAGES[app->page].length;
        app->playing = app->loop;
    }
}

static bool _matches(const char *name, const char *query)
{
    // by subsequence, case-insensitive, as workbook --sheet is
    const char *at = name;
    for (const char *want = query; *want; want++)
    {
        char lower = *want >= 'A' && *want <= 'Z' ? (char)(*want + 32) : *want;
        for (;; at++)
        {
            if (!*at)
            {
                return false;
            }
            char have = *at >= 'A' && *at <= 'Z' ? (char)(*at + 32) : *at;
            if (have == lower)
            {
                at++;
                break;
            }
        }
    }
    return true;
}

// What a headless run can check about this example, which is its *transport* - the pages
// themselves are the thing a picture cannot check and are why the Play control exists at all.
// Public API only, like everything else here: there is no way for an app to drive the clock, so
// this runs real frames and checks the relationships rather than the numbers.
static int32_t _selftest(app_t *app, ui::context_t panel)
{
    uint32_t checks = 0;
    uint32_t failures = 0;
#define MOTION_CHECK(condition)                                                        \
    do                                                                                 \
    {                                                                                  \
        checks++;                                                                      \
        if (!(condition))                                                              \
        {                                                                              \
            failures++;                                                                \
            log_error("motion --selftest: %s:%d: %s", __FILE__, __LINE__, #condition); \
        }                                                                              \
    } while (0)

    // Play advances the phase and Pause holds it.
    app->playing = true;
    app->speed = 1.0f;
    app->phase = 0.0f;
    for (uint32_t step = 0; step < 20; step++)
    {
        application::poll();
        ui::builder_t frame = ui::begin(panel);
        _advance(frame, app);
        _script(app);
        _draw(frame, app);
        ui::end(frame);
    }
    MOTION_CHECK(app->phase > 0.0f);
    app->playing = false;
    float32_t held = app->phase;
    for (uint32_t step = 0; step < 10; step++)
    {
        application::poll();
        ui::builder_t frame = ui::begin(panel);
        _advance(frame, app);
        _script(app);
        _draw(frame, app);
        ui::end(frame);
    }
    MOTION_CHECK(app->phase == held); // paused is paused

    // The speed scales the travel: a quarter of the speed is a quarter of the phase, over the
    // same wall-clock time. Measured as a ratio, since the frames are the machine's.
    app->playing = true;
    app->phase = 0.0f;
    float64_t started = application::time();
    for (uint32_t step = 0; step < 30; step++)
    {
        application::poll();
        ui::builder_t frame = ui::begin(panel);
        _advance(frame, app);
        _script(app);
        _draw(frame, app);
        ui::end(frame);
    }
    float64_t elapsed = application::time() - started;
    MOTION_CHECK(elapsed <= 0.0 || (app->phase <= (float32_t)elapsed + 0.05f && app->phase > 0.0f));
    app->speed = 0.25f;
    app->phase = 0.0f;
    started = application::time();
    for (uint32_t step = 0; step < 30; step++)
    {
        application::poll();
        ui::builder_t frame = ui::begin(panel);
        _advance(frame, app);
        _script(app);
        _draw(frame, app);
        ui::end(frame);
    }
    float64_t quarter_elapsed = application::time() - started;
    MOTION_CHECK(quarter_elapsed <= 0.0 || app->phase <= (float32_t)quarter_elapsed * 0.3f + 0.02f);
    app->speed = 1.0f;

    // Loop wraps rather than stopping; without it the phase settles at the page's length.
    // At the length exactly, so that one frame of *any* delta takes it past: a headless loop's
    // frames are microseconds, and a phase a thousandth short of the end would not reach it.
    app->loop = true;
    app->playing = true;
    app->phase = PAGES[app->page].length;
    application::poll();
    ui::builder_t frame = ui::begin(panel);
    _advance(frame, app);
    _script(app);
    _draw(frame, app);
    ui::end(frame);
    MOTION_CHECK(app->phase < 0.1f && app->playing);
    app->loop = false;
    app->playing = true;
    app->phase = PAGES[app->page].length;
    application::poll();
    frame = ui::begin(panel);
    _advance(frame, app);
    _script(app);
    _draw(frame, app);
    ui::end(frame);
    MOTION_CHECK(app->phase == PAGES[app->page].length && !app->playing);
    app->playing = false;

    // Every page declares, at a phase in the middle of its animation, with motion on and with it
    // off - and neither run records a diagnostic. That is the app-side half of "a scale of 0 is
    // the code with no motion in it": every page still works with the switch flipped.
    for (uint32_t page = 0; page < PYCO_COUNT_OF(PAGES); page++)
    {
        app->page = page;
        app->phase = PAGES[page].length * 0.5f;
        for (uint32_t pass = 0; pass < 2; pass++)
        {
            // Through the switch, not through set_motion_scale: the scale is _draw's to set
            // every frame now that the speed feeds it, so a call here would be overwritten.
            app->motion_off = pass != 0;
            for (uint32_t settle = 0; settle < 4; settle++)
            {
                application::poll();
                ui::builder_t page_frame = ui::begin(panel);
                _script(app);
                _draw(page_frame, app);
                ui::end(page_frame);
            }
            uint32_t diagnostics = 0;
            ui::diagnostics(panel, &diagnostics);
            MOTION_CHECK(diagnostics == 0);
            // And the switch reaches the core, which is the whole of what it is for.
            MOTION_CHECK(ui::motion_scale(panel) == (pass == 0 ? 1.0f : 0.0f));
        }
    }
    app->motion_off = false;

    // The speed reaches the core's own motion and not only this example's clock. A scale
    // multiplies durations, so a tenth of the speed is ten times the scale - without this the
    // stepper changed nothing but the gaps between one animation and the next, which is what it
    // looked like on every page built on animate() rather than on the phase.
    static const float32_t SPEED_CASES[] = {0.1f, 0.5f, 1.0f, 2.0f};
    for (uint32_t index = 0; index < PYCO_COUNT_OF(SPEED_CASES); index++)
    {
        app->speed = SPEED_CASES[index];
        application::poll();
        ui::builder_t speed_frame = ui::begin(panel);
        _draw(speed_frame, app);
        ui::end(speed_frame);
        MOTION_CHECK(ui::motion_scale(panel) == 1.0f / SPEED_CASES[index]); // the same division of the same operands, so exact
    }
    app->speed = 1.0f;
    ui::set_motion_scale(panel, 1.0f);

    printf("motion --selftest: %u check(s), %u failure(s)\n", checks, failures);
    return failures == 0 ? 0 : 1;
#undef MOTION_CHECK
}

// What the frame reads besides the app's own state: the frame is a function `run` calls, so what
// was `main`'s is a struct's. The selftest keeps its own frames, each after a `poll()`, and declares
// them through the same `_advance`, `_script` and `_draw`.
struct loop_t
{
    app_t *app;
    application::window_t window;
    ui::context_t panel;
#if !defined(PYCO_NO_GRAPHICS)
    graphics::context_t gpu;
#endif
    float32_t pinned;
    const char *screenshot_path;
    uint32_t screenshot_frame;
    uint32_t close_after;
    bool scripted;      // a run that counts frames: it keeps no display awake
    bool playing_said;  // Play was on when the display was last said
    bool playing_known; // it has been said: the first frame is no edge
};

static void _frame(void *user_data)
{
    loop_t *loop = (loop_t *)user_data;
    app_t &app = *loop->app;
    ui::context_t panel = loop->panel;
    ui::builder_t frame = ui::begin(panel);
    if (loop->pinned < 0.0f)
    {
        _advance(frame, &app);
    }
    _script(&app); // whether the clock is running or the scrubber put it there
    _draw(frame, &app);
    ui::end(frame);
    // The display is kept awake while Play is on - an animation watched, as a film is - and let
    // sleep while it is paused; said where Play moves and on the first frame. A run that counts
    // frames asks for nothing.
    if (!loop->scripted && (!loop->playing_known || app.playing != loop->playing_said))
    {
        application::keep_display_awake(app.playing);
        loop->playing_said = app.playing;
        loop->playing_known = true;
    }

    bool take_screenshot = loop->screenshot_path && application::frame_index() == loop->screenshot_frame;
#if !defined(PYCO_NO_GRAPHICS)
    if (ui::backend(panel) == ui::backend_t::gpu)
    {
        graphics::commands_t commands = graphics::begin_frame(loop->gpu);
        if (!handle_is_valid(commands.handle))
        {
            return;
        }
        if (graphics::begin_window(commands, loop->window))
        {
            graphics::pass_description_t pass = {};
            pass.color_targets[0].clear = ui::theme(panel).background;
            graphics::begin_pass(commands, pass);
            graphics::end_pass(commands);
            ui::render(panel, commands);
            if (take_screenshot)
            {
                graphics::screenshot(loop->gpu, loop->screenshot_path);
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
            ui::screenshot(panel, loop->screenshot_path);
        }
        ui::present(panel);
    }
    if (loop->screenshot_path && application::frame_index() > loop->screenshot_frame)
    {
        application::request_quit();
    }
    if (loop->close_after && application::frame_index() >= loop->close_after)
    {
        application::request_quit();
    }
}

int main(int argc, char **argv)
{
    bool software = false;
    bool inspect = false;
    bool selftest = false;
    bool track_memory = false;
    const char *screenshot_path = nullptr;
    uint32_t screenshot_frame = 10;
    uint32_t close_after = 0;
    uint32_t width = 1100;
    uint32_t height = 760;
    const char *page_query = nullptr;
    float32_t pinned = -1.0f;
    app_t app = {};
    app.speed = 1.0f;
    app.open = true;
    app.stagger_delay = 0.03f;
    app.health = 1.0f;
    // The custom page's curve: `out_back` to open on, whose overshoot is the thing worth looking
    // at, with the y domain widened to hold it - the domain is the editor's extent and never a
    // clamp on what the curve evaluates to.
    app.curve_preset = 3;
    app.preset = ui::theme_preset_t::default_theme;

    static const char *THEME_NAMES[] = {"default", "dark", "light", "one_dark", "tiniri_dark", "tiniri_light"};
    for (int32_t index = 1; index < argc; index++)
    {
        const char *argument = argv[index];
        if (strcmp(argument, "--software") == 0)
        {
            software = true;
        }
        else if (strcmp(argument, "--inspect") == 0)
        {
            inspect = true;
        }
        else if (strcmp(argument, "--selftest") == 0)
        {
            selftest = true;
        }
        else if (strcmp(argument, "--play") == 0)
        {
            app.playing = true;
        }
        else if (strcmp(argument, "--loop") == 0)
        {
            app.loop = true;
        }
        else if (strcmp(argument, "--track-memory") == 0)
        {
            track_memory = true;
        }
        else if (strcmp(argument, "--screenshot") == 0 && index + 1 < argc)
        {
            screenshot_path = argv[++index];
        }
        else if (strcmp(argument, "--frames") == 0 && index + 1 < argc)
        {
            screenshot_frame = (uint32_t)atoi(argv[++index]);
        }
        else if (strcmp(argument, "--close-after") == 0 && index + 1 < argc)
        {
            close_after = (uint32_t)atoi(argv[++index]);
        }
        else if (strcmp(argument, "--width") == 0 && index + 1 < argc)
        {
            width = (uint32_t)atoi(argv[++index]);
        }
        else if (strcmp(argument, "--height") == 0 && index + 1 < argc)
        {
            height = (uint32_t)atoi(argv[++index]);
        }
        else if (strcmp(argument, "--page") == 0 && index + 1 < argc)
        {
            page_query = argv[++index];
        }
        else if (strcmp(argument, "--time") == 0 && index + 1 < argc)
        {
            pinned = (float32_t)atof(argv[++index]);
        }
        else if (strcmp(argument, "--speed") == 0 && index + 1 < argc)
        {
            app.speed = (float32_t)atof(argv[++index]);
        }
        else if (strcmp(argument, "--theme") == 0 && index + 1 < argc)
        {
            const char *name = argv[++index];
            for (uint32_t preset = 0; preset < PYCO_COUNT_OF(THEME_NAMES); preset++)
            {
                if (strcmp(name, THEME_NAMES[preset]) == 0)
                {
                    app.preset = (ui::theme_preset_t)preset;
                }
            }
        }
    }
    if (page_query)
    {
        for (uint32_t index = 0; index < PYCO_COUNT_OF(PAGES); index++)
        {
            if (_matches(PAGES[index].name, page_query))
            {
                app.page = index;
                break;
            }
        }
    }
    if (pinned >= 0.0f)
    {
        app.phase = pinned; // pinned: the page is drawn at exactly this phase and nothing advances
        app.playing = false;
    }

    allocator_t *allocator = nullptr;
    tracking_allocator_t tracking = {};
    allocator_t tracked = {};
    if (track_memory)
    {
        tracking_init(&tracking);
        tracked = tracking_allocator(&tracking);
        allocator = &tracked;
    }
    if (!application::init({.allocator = allocator, .no_gamepads = true})) // nothing here takes a pad
    {
        log_error("%s", error());
        return 1;
    }
    // Seeded once the allocator is settled: a curve takes its allocator on first use, and under
    // --track-memory every allocation this example makes has to go through the tracked one.
    app.curve.allocator = allocator;
    ui::curve_set_easing(&app.curve, CUSTOM_PRESET_KINDS[app.curve_preset], &app.curve_fitted);
    app.curve.minimum_y = -0.35f;
    app.curve.maximum_y = 1.35f;
    application::window_t window = application::make_window({.title = "pyco base motion", .width = (int32_t)width, .height = (int32_t)height, .hidden = selftest});
    if (!application::is_valid(window))
    {
        log_error("%s", error());
        return 1;
    }

#if defined(PYCO_NO_GRAPHICS)
    software = true;
    PYCO_UNUSED(software); // there is no other backend here, so nothing reads it back
    ui::context_t panel = ui::create({.allocator = allocator, .window = window, .theme = app.preset});
#else
    graphics::context_t gpu = {};
    if (!software)
    {
        gpu = graphics::create({.allocator = allocator});
        if (!graphics::is_valid(gpu) || !graphics::claim(gpu, window, {}))
        {
            log_error("%s", error());
            return 1;
        }
    }
    ui::context_t panel = ui::create({.allocator = allocator, .graphics = gpu, .window = window, .theme = app.preset});
#endif
    if (!ui::is_valid(panel))
    {
        log_error("%s", error());
        return 1;
    }
    ui::show_inspector(panel, inspect);

    int32_t result = 0;
    if (selftest)
    {
        result = _selftest(&app, panel); // frames of its own, each after a poll(): a selftest that steps frames keeps that form
    }
    else
    {
        static loop_t loop = {};
        loop.app = &app;
        loop.window = window;
        loop.panel = panel;
#if !defined(PYCO_NO_GRAPHICS)
        loop.gpu = gpu;
#endif
        loop.pinned = pinned;
        loop.screenshot_path = screenshot_path;
        loop.screenshot_frame = screenshot_frame;
        loop.close_after = close_after;
        loop.scripted = screenshot_path || close_after;
        // At rest until there is a reason to draw, at every level; a run that
        // counts frames states none of its own and runs continuously (decision 9).
        if (!screenshot_path && !close_after)
        {
            application::set_pacing({.foreground = application::pacing_on_demand(), .background = application::pacing_on_demand(), .unseen = application::pacing_on_demand()});
        }
        application::run(_frame, &loop);
    }

    ui::destroy(panel);
#if !defined(PYCO_NO_GRAPHICS)
    if (graphics::is_valid(gpu))
    {
        graphics::destroy(gpu);
    }
#endif
    application::destroy(window);
    ui::curve_free(&app.curve);
    application::shutdown();
    if (track_memory)
    {
        tracking_stats_t stats = tracking_stats(&tracking);
        log_info("motion: %llu live block(s), %llu byte(s); peak %llu", (unsigned long long)stats.live_count, (unsigned long long)stats.live_bytes,
                 (unsigned long long)stats.peak_bytes);
        result = stats.live_count != 0 ? 1 : result;
        tracking_free(&tracking);
    }
    return result;
}
