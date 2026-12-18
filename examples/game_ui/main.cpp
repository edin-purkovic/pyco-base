// game_ui - the ui::game family in a game: nine pages on the number keys, two
// skins arriving through two different doors, and a HUD over a scene that moves.
//
// This is the consumer that proves the family, and the by-hand check for the pad - which no
// headless run can be. Everything a screen here draws is `ui::game`, everything it *knows* is in
// one `game_t`, and the two skins are the two ways a skin can be said: **from files** (the
// adventure sheet document plus `styles_load` of a theme file) and **from code** (`set_style` per
// name over sheets built by hand). Pages 2, 3 and 4 are the same function, drawn after a
// different one of those two ran - or after neither - which is the whole claim of styles: a
// look is a paint, a control is a component, and swapping the first changes not a line of the
// second.
//
//   key / --page | page
//   ------------ | ----------------------------------------------------------------------
//        1       | the HUD over the scene: bars with a ghost and a pulse, a counter, a hotbar,
//                | a minimap and a prompt that reads the last input device
//        2       | the pause menu, adventure skin - from `assets/adventure.pdoc` + `_theme.pdoc`
//        3       | the pause menu, fantasy-borders skin - built in code from loose PNGs
//        4       | the pause menu, unskinned: the family's flat defaults
//        5       | settings: tabs, sliders, toggles, a dialog - and on Video, what the game does
//                |   behind another window: the library's own, full rate, thirty, ten or paused
//        6       | an inventory grid: a list walked in two dimensions, with a tooltip
//        7       | a dialogue box: a text reveal over a portrait, and a choice list
//        8       | a shop: rows with prices, and a counter counting the gold down
//        9       | the scale page: the same sliced panel and button at 1, 1.5 and 2, live
//        0       | crafting: a satchel and a bench of `game::slot`s - a thing is dragged between
//                | them, or picked up by a click, Enter or the pad's south and put down the same
//                | way, with `game::hand` drawing what is carried
//
//   game_ui                                        the adventure skin, gpu backend
//   game_ui --page N                               open on that page (1..9)
//   game_ui --software                             the shapes rasteriser; the only backend without graphics
//   game_ui --screenshot out.png [--frames N]      save after N frames (default 8) and quit
//   game_ui --width N --height N
//   game_ui --theme <file.pdoc>                     a designer's own skin over whatever the page set
//   game_ui --health 0.2 --time <seconds>          a low bar, and the game's own clock pinned at that
//                                                  second, with the family's motion settled - which is
//                                                  as far as an app can pin a clock (see below)
//   game_ui --open quit                            the dialog staged over the settings page
//   game_ui --carry                                the crafting screen with its first thing picked up
//                                                  by a real key, so a screenshot has the hand in it
//   game_ui --inspect
//   game_ui --track-memory --close-after N         exit 1 on a leak
//   game_ui --pad-selftest                         drive the menus headlessly; exit 0 on pass
//
// On `application::run`. In front it draws at the display's rate; behind another window it does
// what the settings page's row says, and it logs its level and the rate it is held to whenever
// either changes, as cube does.
//
// **Two things are the library's rules rather than this example's choices**, and both are worth
// knowing before reading the loop:
//
//  - The HUD is drawn over the game's scene **in the game's own frame**, but not literally inside
//    its render pass: the ui's gpu pipeline has no depth target and one sample, so `ui::render`
//    runs its own pass against the backbuffer after `graphics::end_pass` - which on a multisample
//    window is the resolved texture. That is the documented door and it is what this shows; a
//    scene pass with depth and 4x MSAA, then the interface over it, one `begin_frame` for both.
//  - `--pad-selftest` drives the menus with **keys**, and attaches a virtual pad to check the half
//    keys cannot reach. The context that takes a pad is the one whose window has the *keyboard
//    focus*, and a hidden window never has it - so a real pad event would be
//    refused by design. South *is* Enter and east *is* Escape from `_resolve_key` onward, so the
//    keys drive exactly the path a pad drives; the virtual pad proves the half before that, which
//    is SDL through `application` to `gamepad_button_pressed`.

#include "pyco_base.h"
#include "pyco_sdl.h" // --pad-selftest: a virtual pad, and pushed key events, so the whole chain is real
#if !defined(PYCO_NO_GRAPHICS)
#include "scene_shader.h"
#endif
#include <string.h>
#include <stdlib.h>
#include <math.h>

using namespace pyco;

constexpr uint32_t PAGE_COUNT = 10; // 1..9 and 0, which is the tenth rather than a renumbering
constexpr uint32_t HOTBAR_SLOTS = 6;
constexpr uint32_t INVENTORY_COLUMNS = 5;
constexpr uint32_t INVENTORY_ROWS = 3;
constexpr uint32_t BORDER_TILES = 4;
constexpr const char *SHEET_NAME = "adventure";

static const char *const PAGE_NAMES[PAGE_COUNT] = {"hud", "menu (adventure)", "menu (borders)", "menu (flat)", "settings", "inventory", "dialogue", "shop", "scale", "crafting"};

// ---- behind another window -------------------------------------------------------------------
// The row a game's settings screen has: what the game does while another
// application is in front of it, which is one `set_pacing` of the background row and nothing else.
// The library's own comes first and is selected at start - thirty frames a second while the window
// is on show - so a person who tried the others can go back to it. `unseen` keeps `{}` whatever is
// chosen: a window nobody can see is held to the library's own rate and nothing is drawn for it.
constexpr uint32_t BACKGROUND_CHOICES = 5;
static const char *const BACKGROUND_LABELS[BACKGROUND_CHOICES] = {"Own", "Full", "30", "10", "Paused"};
static const char *const BACKGROUND_SAID[BACKGROUND_CHOICES] = {"The library's own: thirty frames a second while the window is on show.", "Full rate: as often as the display allows.",
                                                                "Thirty frames a second.", "Ten frames a second.", "Paused: a frame only when something happens."};

static application::pacing_t _background_row(uint32_t choice)
{
    switch (choice)
    {
    case 1:
        return application::pacing_uncapped();
    case 2:
        return application::pacing_capped(30.0f);
    case 3:
        return application::pacing_capped(10.0f);
    case 4:
        return application::pacing_on_demand();
    default:
        return {}; // the library's own
    }
}

// The pages that are play, on which the display is kept awake, by index (a key is one more, and 0 the
// tenth): the HUD over the scene, the inventory, the dialogue, the shop and the crafting screen - a
// person playing with a pad reads a dialogue or a shop with no input the OS counts. Not the three
// pause menus (keys 2, 3 and 4: a pause screen in three skins), the settings or the scale page,
// which is a demonstration.
static bool _page_is_play(uint32_t page)
{
    return page == 0 || page == 5 || page == 6 || page == 7 || page == 9;
}

// The scene's step at most, in seconds. More than a period at the slowest rate the row offers - ten
// a second, with a frame late by the grid's eighth - so the cubes keep their speed at every setting;
// and a quarter of a second, so the frame after a pause, handed the whole of it, is one small step.
// A build without graphics has no scene, and no step.
#if !defined(PYCO_NO_GRAPHICS)
constexpr float32_t SCENE_STEP_LIMIT = 0.25f;
#endif

// Every style name the family owns, so a skin can be *removed* as well as set - which is what
// page 4 is, and the one direction a loader cannot guess (`styles_load` is additive by design).
static const char *const STYLE_NAMES[] = {"game.panel", "game.panel.inset", "game.button", "game.button.primary", "game.toggle", "game.toggle.checked",
                                          "game.slider.track", "game.slider.fill", "game.slider.handle", "game.progress.track", "game.progress.fill",
                                          "game.progress.ghost", "game.list.row", "game.list.cursor", "game.tab", "game.tab.selected", "game.tooltip", "game.banner",
                                          "game.dialog", "game.dialog.dimmer", "game.text", "game.text.title", "game.slot", "game.slot.count", "game.hand"};

// ---- the game's own state ---------------------------------------------------------------------
// Every value a page reads or writes. Nothing here is the family's: a control is handed a pointer
// and hands back a record, which is the family's third rule - every value is the caller's - and the reason this struct
// can be saved, loaded or rewound without the interface knowing.

struct game_t
{
    uint32_t background; // the settings row "behind another window": an index into BACKGROUND_LABELS
    float32_t health, health_wanted, stamina;
    int64_t score, gold, gold_wanted;
    bool sound, subtitles, fullscreen;
    float32_t volume, music, brightness;
    uint32_t tab, hotbar, inventory, shop_row;
    // the crafting screen's: the satchel, the bench and a tally. **What is carried is not here**:
    // a carry is the core's, and the screen reads it off the drag every frame (`drag_data`).
    uint32_t bag[8], bag_count[8];
    int32_t bench[9];
    uint32_t crafted;
    float64_t refused_until; // the line under the satchel says "does not go there" until then
    int32_t refused_kind;
    uint32_t refusals;               // how often a put-down was refused, for --pad-selftest
    uint64_t bag_id[8], bench_id[9]; // each slot's element, for --pad-selftest to aim a real pointer at
    float32_t dialogue_revealed;
    uint32_t page;
    uint32_t scale_step; // page 9: which of 1, 1.5 and 2 the display scale is stepped to
    uint32_t drawn_page; // which page the last frame declared: a screen takes the cursor when it arrives
    uint64_t cursor;     // what the last frame's resolve left the keyboard on, for --pad-selftest
    bool quit_open;
    float64_t pinned_time; // --time: 0 = the real clock
};

// ---- the art ------------------------------------------------------------------------------
// Two doors, and the example carries both because they are the two shapes a game's art comes in.
// The adventure pack ships an atlas with a manifest, so its sheet is a **document**; the fantasy
// borders are loose 48 x 48 PNGs with no atlas at all, so each tile used is one `sheet_t` over one
// image with one sliced sprite covering the whole of it - which is what `sheet_init` + `sheet_add`
// are for, and is exactly what a packer would spare an app if the library had one.

struct border_tile_t
{
    const char *name; // the registered name, and the sheet's
    const char *file; // under thirdparty/kenney/fantasy-ui-borders/PNG/Default/Panel
    float32_t inset;  // the decorative frame's depth, measured off the art
};

static const border_tile_t BORDER_TILES_USED[BORDER_TILES] = {
    {"frame", "panel-000.png", 16.0f}, // ornate corners: the panel and the dialog
    {"plate", "panel-015.png", 12.0f}, // a plain double rule: the wells and the tracks
    {"stud", "panel-001.png", 14.0f},  // a simple frame with corner studs: the buttons and tabs
    {"notch", "panel-013.png", 14.0f}, // notched corners: the list rows
};

struct assets_t
{
    ui::sheet_t adventure;
    shapes::surface_t adventure_image;
    bool adventure_ready;

    ui::sheet_t border[BORDER_TILES];
    shapes::surface_t border_image[BORDER_TILES];
    bool borders_ready;

#if !defined(PYCO_NO_GRAPHICS)
    graphics::texture_t adventure_texture;
    graphics::texture_t border_texture[BORDER_TILES];
#endif
};

static bool _load_image(shapes::surface_t *surface, allocator_t *allocator, const char *path, uint32_t *width, uint32_t *height)
{
    image_t picture = {};
    if (!image_load(&picture, allocator, path))
    {
        log_error("%s", error());
        return false;
    }
    bool ok = shapes::surface_init(surface, allocator, picture.width, picture.height);
    if (ok)
    {
        memcpy(surface->pixels, picture.pixels, (size_t)picture.width * picture.height * 4);
        *width = picture.width;
        *height = picture.height;
    }
    image_free(&picture);
    return ok;
}

static void _load_assets(assets_t *assets, allocator_t *allocator)
{
    uint32_t width = 0, height = 0;
    if (ui::sheet_load(GAME_UI_DIRECTORY "/assets/adventure.pdoc", &assets->adventure, allocator))
    {
        assets->adventure_ready = assets->adventure.image_path && _load_image(&assets->adventure_image, allocator, assets->adventure.image_path, &width, &height);
    }
    else
    {
        log_error("%s", error());
    }

    // One tile, one sheet, one sprite covering the whole image. The insets are hand-authored off
    // the art exactly as the adventure document's are - Kenney ships no slice data for either, and
    // a nine-slice's whole difficulty is that nobody but a person can say where the corners end.
    assets->borders_ready = true;
    for (uint32_t index = 0; index < BORDER_TILES; index++)
    {
        char path[filesystem::MAXIMUM_PATH];
        snprintf(path, sizeof(path), "%s/fantasy-ui-borders/PNG/Default/Panel/%s", KENNEY_DIRECTORY, BORDER_TILES_USED[index].file);
        if (!_load_image(&assets->border_image[index], allocator, path, &width, &height))
        {
            assets->borders_ready = false;
            continue;
        }
        ui::sheet_init(&assets->border[index], allocator, width, height, 1.0f);
        ui::sheet_set_source(&assets->border[index], BORDER_TILES_USED[index].name, BORDER_TILES_USED[index].file);
        float32_t inset = BORDER_TILES_USED[index].inset;
        if (!ui::sheet_add(&assets->border[index], {.name = "tile",
                                                    .region = {0.0f, 0.0f, (float32_t)width, (float32_t)height},
                                                    .slices = {ui::points(inset), ui::points(inset), ui::points(inset), ui::points(inset)}}))
        {
            log_error("%s", error());
            assets->borders_ready = false;
        }
    }
}

static void _free_assets(assets_t *assets)
{
    shapes::surface_free(&assets->adventure_image);
    ui::sheet_free(&assets->adventure);
    for (uint32_t index = 0; index < BORDER_TILES; index++)
    {
        shapes::surface_free(&assets->border_image[index]);
        ui::sheet_free(&assets->border[index]);
    }
}

// One call per backend, because a paint carries a texture *and* a surface and a sheet registered
// both ways serves either renderer.
static void _register_assets(ui::context_t panel, assets_t *assets)
{
    if (assets->adventure_ready)
    {
        ui::register_sheet(panel, SHEET_NAME, &assets->adventure, &assets->adventure_image);
    }
    if (assets->borders_ready)
    {
        for (uint32_t index = 0; index < BORDER_TILES; index++)
        {
            ui::register_sheet(panel, BORDER_TILES_USED[index].name, &assets->border[index], &assets->border_image[index]);
        }
    }
}

#if !defined(PYCO_NO_GRAPHICS)
static void _register_textures(ui::context_t panel, assets_t *assets, graphics::context_t gpu)
{
    if (assets->adventure_ready)
    {
        assets->adventure_texture = graphics::make_texture(gpu, {.width = assets->adventure_image.width,
                                                                 .height = assets->adventure_image.height,
                                                                 .data = assets->adventure_image.pixels,
                                                                 .data_size = assets->adventure_image.width * assets->adventure_image.height * 4,
                                                                 .label = "adventure"});
        ui::register_sheet(panel, SHEET_NAME, &assets->adventure, assets->adventure_texture);
    }
    if (!assets->borders_ready)
    {
        return;
    }
    for (uint32_t index = 0; index < BORDER_TILES; index++)
    {
        assets->border_texture[index] = graphics::make_texture(gpu, {.width = assets->border_image[index].width,
                                                                     .height = assets->border_image[index].height,
                                                                     .data = assets->border_image[index].pixels,
                                                                     .data_size = assets->border_image[index].width * assets->border_image[index].height * 4,
                                                                     .label = BORDER_TILES_USED[index].name});
        ui::register_sheet(panel, BORDER_TILES_USED[index].name, &assets->border[index], assets->border_texture[index]);
    }
}
#endif

// ---- the two skins, and no skin ---------------------------------------------------------------

// **From files.** The sheet is a document and the skin is a document, so the whole of the
// adventure look is `sheet_load` + `register_sheet` + `styles_load` - no `set_style` anywhere, and
// a designer can edit either file without this example being rebuilt.
static void _adventure_skin(ui::context_t panel)
{
    if (!ui::styles_load(panel, GAME_UI_DIRECTORY "/assets/adventure_theme.pdoc"))
    {
        log_error("%s", error());
    }
}

// **From code.** The borders pack is white art meant to be tinted, so a name here is a tile plus a
// color: `sprite_paint` over the tile's own sheet, and the tint in the paint's `color`. That is
// the same field a state variant sets, which is why a hover here is one line.
struct border_style_t
{
    const char *style;
    const char *tile;
    color_t tint;
};

static const border_style_t BORDER_SKIN[] = {
    {"game.panel", "frame", {0.24f, 0.20f, 0.30f, 0.97f}},
    {"game.panel.inset", "plate", {0.13f, 0.11f, 0.18f, 0.97f}},
    {"game.button", "stud", {0.40f, 0.33f, 0.52f, 1.0f}},
    {"game.button.primary", "stud", {0.62f, 0.38f, 0.42f, 1.0f}},
    {"game.toggle", "plate", {0.18f, 0.16f, 0.24f, 1.0f}},
    {"game.toggle.checked", "plate", {0.62f, 0.52f, 0.86f, 1.0f}},
    {"game.slider.track", "plate", {0.13f, 0.11f, 0.18f, 1.0f}},
    {"game.slider.fill", "plate", {0.55f, 0.45f, 0.80f, 1.0f}},
    {"game.slider.handle", "stud", {0.72f, 0.64f, 0.92f, 1.0f}},
    {"game.progress.track", "plate", {0.13f, 0.11f, 0.18f, 1.0f}},
    {"game.progress.fill", "plate", {0.55f, 0.45f, 0.80f, 1.0f}},
    {"game.progress.ghost", "plate", {0.70f, 0.30f, 0.36f, 1.0f}},
    {"game.list.row", "notch", {0.30f, 0.26f, 0.38f, 1.0f}},
    {"game.list.cursor", "plate", {0.78f, 0.68f, 0.96f, 1.0f}},
    {"game.tab", "notch", {0.24f, 0.21f, 0.31f, 1.0f}},
    {"game.tab.selected", "stud", {0.52f, 0.42f, 0.72f, 1.0f}},
    {"game.tooltip", "plate", {0.20f, 0.18f, 0.26f, 0.98f}},
    {"game.dialog", "frame", {0.26f, 0.22f, 0.33f, 0.99f}},
};

static void _borders_skin(ui::context_t panel)
{
    for (uint32_t index = 0; index < PYCO_COUNT_OF(BORDER_SKIN); index++)
    {
        char qualified[64];
        snprintf(qualified, sizeof(qualified), "%s/tile", BORDER_SKIN[index].tile);
        ui::paint_t paint = ui::sprite_paint(panel, qualified);
        if (paint.kind == ui::paint_kind_t::unset)
        {
            continue;
        }
        paint.color = BORDER_SKIN[index].tint; // white art, tinted: the same field a variant sets
        ui::named_style_t style = {};
        style.normal.fill = paint;
        style.normal.text = ui::solid({0.92f, 0.90f, 0.97f, 1.0f});
        // The pack has no hover or pressed art either, so the states are the tint again - one
        // level down through `merge_paint`, so the region, the insets and the fits stay the base's.
        ui::paint_t variant = {};
        variant.kind = ui::paint_kind_t::image;
        variant.color = {paint.color.r * 1.25f, paint.color.g * 1.25f, paint.color.b * 1.25f, paint.color.a};
        style.hovered.fill = variant;
        variant.color = {paint.color.r * 0.8f, paint.color.g * 0.8f, paint.color.b * 0.8f, paint.color.a};
        style.active.fill = variant;
        variant.color = {0.92f, 0.78f, 0.45f, paint.color.a};
        style.focused.fill = variant;
        variant.color = {paint.color.r, paint.color.g, paint.color.b, paint.color.a * 0.45f};
        style.disabled.fill = variant;
        ui::set_style(panel, BORDER_SKIN[index].style, style);
    }
    ui::named_style_t title = {};
    title.normal.text = ui::solid({0.95f, 0.85f, 0.55f, 1.0f});
    title.normal.font_size = ui::points(22.0f);
    ui::set_style(panel, "game.text.title", title);
}

// **No skin.** `set_style(name, {})` per name, which is the one direction a file cannot say: a
// theme file is additive, so removing a skin is code's job. Page 4 is this and nothing else.
static void _clear_skin(ui::context_t panel)
{
    for (uint32_t index = 0; index < PYCO_COUNT_OF(STYLE_NAMES); index++)
    {
        ui::set_style(panel, STYLE_NAMES[index], {});
    }
}

// ---- the pages --------------------------------------------------------------------------------

static const char *_sprite(const char *name)
{
    static char qualified[96];
    snprintf(qualified, sizeof(qualified), "%s/%s", SHEET_NAME, name);
    return qualified;
}

// Page 1: the HUD, over whatever the frame drew under it. Everything here is a mark rather than a
// control - no focus, no press - which is the half of the family a menu never shows.
static void _page_hud(ui::builder_t frame, game_t *game, bool skinned)
{
    using namespace ui;
    static const char *const SLOT_SPRITES[HOTBAR_SLOTS] = {"minimap_icon_star_yellow", "minimap_icon_jewel_red", "minimap_icon_exclamation_yellow",
                                                           "minimap_icon_star_white", "minimap_icon_jewel_white", "minimap_icon_star_red"};
    begin_box(frame, {.width = grow(), .height = grow(), .padding = edges(18.0f)});

    // top left: the vitals
    game::begin_panel(frame, {.id = "vitals", .width = fixed(260.0f), .gap = points(6.0f), .padding = edges(12.0f)});
    game::label(frame, "Torchbearer", {.style = "game.text.title"});
    game::bar(frame, game->health, {.id = "health", .width = grow(), .pulse_below = 0.3f});
    game::progress(frame, game->stamina, {.id = "stamina", .width = grow(), .no_ghost = true});
    begin_box(frame, {.width = grow(), .direction = direction_t::row, .gap = points(6.0f), .align_y = alignment_t::center});
    if (skinned)
    {
        game::sprite(frame, _sprite("minimap_icon_jewel_yellow"), {18.0f, 18.0f});
    }
    game::counter(frame, game->score, {.id = "score"});
    end_box(frame);
    game::end_panel(frame);

    spacer(frame);

    // bottom: the hotbar, and the prompt beside it
    begin_box(frame, {.width = grow(), .direction = direction_t::row, .gap = points(12.0f), .align_y = alignment_t::end});
    game::begin_panel(frame, {.id = "hotbar", .direction = direction_t::row, .gap = points(6.0f), .padding = edges(8.0f)});
    for (uint32_t slot = 0; slot < HOTBAR_SLOTS; slot++)
    {
        // The selected slot is a **forced state**, which is what a HUD needs and a press does not:
        // nothing here has the keyboard, and the family's focused face is what says "this one".
        bool selected = slot == game->hotbar;
        if (selected)
        {
            push_forced_state(frame, control_state_t::focused);
        }
        game::begin_panel(frame, {.id = format(frame, "slot %u", slot),
                                  .style = selected ? "game.button" : "game.panel.inset",
                                  .width = fixed(40.0f),
                                  .height = fixed(40.0f),
                                  .padding = edges(4.0f),
                                  .align_x = alignment_t::center,
                                  .align_y = alignment_t::center});
        if (skinned)
        {
            game::sprite(frame, _sprite(SLOT_SPRITES[slot]), {24.0f, 24.0f});
        }
        else
        {
            game::label(frame, format(frame, "%u", slot + 1));
        }
        game::end_panel(frame);
        if (selected)
        {
            pop_forced_state(frame);
        }
    }
    game::end_panel(frame);

    spacer(frame);

    // **The prompt reads the device, not the platform.** `last_input` is what a console game shows
    // its button glyph from, and it is the core's answer rather than a guess about what is plugged
    // in: a pad that is connected and untouched must not change a pointer user's prompts.
    game::begin_panel(frame, {.id = "prompt", .padding = edges(10.0f), .align_x = alignment_t::center});
    game::label(frame, last_input(context(frame)) == input_source_t::gamepad ? "Press A" : "Click", {.style = "game.text.title"});
    game::label(frame, "to strike");
    game::end_panel(frame);
    end_box(frame);

    // top right: the minimap, which is sprites and nothing else
    if (skinned)
    {
        game::begin_panel(frame, {.id = "minimap",
                                  .width = fixed(120.0f),
                                  .height = fixed(120.0f),
                                  .position = position_t::absolute,
                                  .offset = {frame_size(frame).x - 138.0f, 18.0f},
                                  .align_x = alignment_t::center,
                                  .align_y = alignment_t::center});
        game::sprite(frame, _sprite("minimap_ring_brown_detail"), {96.0f, 96.0f});
        // The compass mark, placed over the ring rather than beside it: an absolute child of the
        // panel, which is the only arithmetic this HUD does at all.
        box(frame, {.id = "compass",
                    .width = fixed(24.0f),
                    .height = fixed(24.0f),
                    .position = position_t::absolute,
                    .offset = {48.0f, 20.0f},
                    .style = {.fill = sprite_paint(context(frame), _sprite("minimap_compass_toon_n"))}});
        game::end_panel(frame);
    }
    end_box(frame);
}

// Pages 2, 3 and 4: **one function**. What differs between them is which of `_adventure_skin`,
// `_borders_skin` and `_clear_skin` ran before the frame - not a line here.
static void _page_menu(ui::builder_t frame, game_t *game)
{
    using namespace ui;
    static const char *const ROWS[3] = {"Resume", "Settings", "Leave the dungeon"};
    begin_box(frame, {.width = grow(), .height = grow(), .align_x = alignment_t::center, .align_y = alignment_t::center});
    game::begin_panel(frame, {.id = "pause", .width = fixed(320.0f), .gap = points(10.0f), .padding = edges(18.0f)});
    game::banner(frame, "Paused");
    game::label(frame, format(frame, "%s", PAGE_NAMES[game->page]));
    game::list_t list = game::begin_list(frame, {.id = "menu", .width = grow(), .wrap = true});
    uint64_t first_row = 0;
    for (uint32_t index = 0; index < 3; index++)
    {
        game::row(frame, &list, ROWS[index], {.detail = index == 1 ? "5" : nullptr});
        if (index == 0)
        {
            // The row's **own** id, read back off the element it became. Asking `ui::id` for it
            // by name would fold the scope this call is standing in - which is inside the panel
            // rather than outside it - and name an element nobody declares: the trap the core's
            // id rule records, and the reason `last` exists.
            first_row = element_id(frame, last(frame));
        }
    }
    game::list_event_t menu = game::end_list(frame, &list);
    // **A menu arrives with its cursor on its first row**, as every game's does - and it has to be
    // asked for, because focus is the core's and a page that has just replaced another inherits
    // nothing at all.
    if (game->drawn_page != game->page && first_row)
    {
        focus(frame, first_row, focus_reason_t::keyboard);
    }
    if (menu.chosen == 1)
    {
        game->page = 4; // Settings, which is page 5 - the pages are the game's screens and the rows walk to them
    }
    game::end_panel(frame);
    end_box(frame);
}

// Page 5: everything a settings screen is - a tab strip, sliders, toggles, and a dialog on the way
// out. The dialog is a modal layer, so east and Escape answer it before they answer anything else.
static void _page_settings(ui::builder_t frame, game_t *game, bool stage_quit)
{
    using namespace ui;
    static const char *const TABS[3] = {"Audio", "Video", "Controls"};
    begin_box(frame, {.width = grow(), .height = grow(), .align_x = alignment_t::center, .align_y = alignment_t::center});
    game::begin_panel(frame, {.id = "settings", .width = fixed(420.0f), .gap = points(10.0f), .padding = edges(18.0f)});
    game::banner(frame, "Settings");
    game::tabs(frame, TABS, 3, &game->tab, {.id = "tabs", .width = grow(), .stretch = true});
    // The selected tab is where the cursor starts, and a tab is keyed by its position because two
    // tabs may carry one label - so its id is the run's plus the label plus that key.
    uint64_t tab_run = element_id(frame, last(frame));
    if (game->drawn_page != game->page)
    {
        focus(frame, child_id(tab_run, TABS[game->tab], game->tab + 1), focus_reason_t::keyboard);
    }
    if (game->tab == 0)
    {
        game::slider(frame, "Master", &game->volume, 0.0f, 100.0f, {.width = grow()});
        game::slider(frame, "Music", &game->music, 0.0f, 100.0f, {.width = grow()});
        game::toggle(frame, "Sound", &game->sound);
        game::toggle(frame, "Subtitles", &game->subtitles);
    }
    else if (game->tab == 1)
    {
        game::slider(frame, "Brightness", &game->brightness, 0.0f, 100.0f, {.width = grow()});
        game::toggle(frame, "Fullscreen", &game->fullscreen);
        game::label(frame, "Behind another window");
        game::tabs(frame, BACKGROUND_LABELS, BACKGROUND_CHOICES, &game->background, {.id = "background", .width = grow(), .stretch = true});
        game::label(frame, BACKGROUND_SAID[game->background], {.width = grow(), .wrap = pyco::text::wrap_t::word});
    }
    else
    {
        game::label(frame, "The pad walks every screen here: the d-pad and the left stick move the", {.width = grow(), .wrap = pyco::text::wrap_t::word});
        game::label(frame, "cursor, south takes a row and east goes back. Nothing in this example", {.width = grow(), .wrap = pyco::text::wrap_t::word});
        game::label(frame, "knows a controller exists.", {.width = grow(), .wrap = pyco::text::wrap_t::word});
    }
    begin_box(frame, {.width = grow(), .direction = direction_t::row, .gap = points(8.0f)});
    spacer(frame);
    if (game::button(frame, "Quit...", {.width = fixed(120.0f)}).clicked || stage_quit)
    {
        game::open_dialog(frame, "quit");
    }
    end_box(frame);
    game::end_panel(frame);
    end_box(frame);

    game::event_t event = {};
    if (game::begin_dialog(frame, "quit", &event, {.title = "Leave the dungeon?", .width = 340.0f, .dismiss_on_backdrop = true}))
    {
        game->quit_open = true;
        game::label(frame, "Your progress since the last shrine will be lost.", {.width = grow(), .wrap = pyco::text::wrap_t::word});
        begin_box(frame, {.width = grow(), .direction = direction_t::row, .gap = points(8.0f)});
        if (game::button(frame, "Stay", {.width = grow()}).clicked)
        {
            close_modal(frame);
        }
        if (game::button(frame, "Leave", {.style = "game.button.primary", .width = grow()}).clicked)
        {
            close_modal(frame);
        }
        end_box(frame);
        game::end_dialog(frame);
    }
    else
    {
        game->quit_open = false;
    }
}

// Page 6: an inventory grid - **a list walked in two dimensions**. The rows of a `game::list` are
// tab stops and the core's spatial navigation walks them, so a grid of slots needs no navigation
// of its own: laying the same tab stops out in rows of five is the whole of it, and left and right
// then work because the solver put them beside each other.
// ---- the crafting screen's data (page 10) ------------------------------------------------------
// Items, the pictures they are drawn with, and the recipes - all of it a table. The page below
// knows what a slot is and nothing about what a torch is, which is what makes "the recipes are
// data" a property of the code rather than a claim about it.
constexpr uint32_t CRAFT_ITEM_COUNT = 8;
constexpr uint32_t CRAFT_INGREDIENTS = 4; // the first four are what the bench works; the rest are what it makes
constexpr uint32_t CRAFT_BAG_COLUMNS = 4;
constexpr uint32_t CRAFT_BAG_ROWS = 2;
constexpr float32_t CRAFT_SLOT = 56.0f; // points: a slot's side, and the hand's
static const char *const CRAFT_ITEMS[CRAFT_ITEM_COUNT] = {"Ember", "Sigil", "Cord", "Shard", "Torch", "Charm", "Blade", "Relic"};
static const char *const CRAFT_ICONS[CRAFT_ITEM_COUNT] = {
    "minimap_icon_star_red", "minimap_icon_jewel_white", "minimap_icon_exclamation_yellow", "minimap_icon_jewel_red",
    "minimap_icon_star_yellow", "minimap_icon_jewel_yellow", "minimap_icon_exclamation_white", "minimap_icon_star_white"};

struct recipe_t
{
    uint32_t first, second, third; // the ingredients, in any three cells of the bench
    uint32_t result;
};
static const recipe_t CRAFT_RECIPES[] = {
    {0, 2, 2, 4}, // an ember and two cords make a torch
    {1, 3, 3, 5}, // a sigil and two shards make a charm
    {0, 3, 2, 6}, // an ember, a shard and a cord make a blade
    {1, 1, 3, 7}, // two sigils and a shard make a relic
};

// What the bench holds, sorted, so a recipe is a comparison of two triples and the *arrangement*
// of the three cells does not matter - which is what a bench means by a recipe in every game that
// is not Minecraft.
static bool _craft_triple(const game_t *game, uint32_t out[3])
{
    uint32_t count = 0;
    for (uint32_t cell = 0; cell < 9; cell++)
    {
        if (game->bench[cell] < 0)
        {
            continue;
        }
        if (count == 3)
        {
            return false; // more than a recipe's worth: no match rather than a partial one
        }
        out[count++] = (uint32_t)game->bench[cell];
    }
    if (count != 3)
    {
        return false;
    }
    for (uint32_t a = 0; a < 3; a++)
    {
        for (uint32_t b = a + 1; b < 3; b++)
        {
            if (out[b] < out[a])
            {
                uint32_t swap = out[a];
                out[a] = out[b];
                out[b] = swap;
            }
        }
    }
    return true;
}

static int32_t _craft_result(const game_t *game)
{
    uint32_t held[3] = {};
    if (!_craft_triple(game, held))
    {
        return -1;
    }
    for (uint32_t index = 0; index < PYCO_COUNT_OF(CRAFT_RECIPES); index++)
    {
        uint32_t wanted[3] = {CRAFT_RECIPES[index].first, CRAFT_RECIPES[index].second, CRAFT_RECIPES[index].third};
        for (uint32_t a = 0; a < 3; a++)
        {
            for (uint32_t b = a + 1; b < 3; b++)
            {
                if (wanted[b] < wanted[a])
                {
                    uint32_t swap = wanted[a];
                    wanted[a] = wanted[b];
                    wanted[b] = swap;
                }
            }
        }
        if (held[0] == wanted[0] && held[1] == wanted[1] && held[2] == wanted[2])
        {
            return (int32_t)CRAFT_RECIPES[index].result;
        }
    }
    return -1;
}

// ---- what a slot of the crafting screen carries -------------------------------------------------
// **Where the thing lies** - which grid, which place in it - in a format of the example's own. Not
// what the thing is: the model says that, and a record that named a kind would be a second copy
// of it that a move made between the pick-up and the put-down leaves wrong.
static constexpr application::format_name_t CRAFT_FORMAT = application::own_format("game-ui-place");
static const char *const CRAFT_TAKES[1] = {CRAFT_FORMAT.text};
constexpr uint32_t CRAFT_SATCHEL = 0;
constexpr uint32_t CRAFT_BENCH = 1;
struct craft_place_t
{
    uint32_t grid;
    uint32_t index;
};

static int32_t _craft_kind(const game_t *game, craft_place_t place)
{
    if (place.grid == CRAFT_SATCHEL)
    {
        return place.index < CRAFT_BAG_COLUMNS * CRAFT_BAG_ROWS && game->bag_count[place.index] ? (int32_t)game->bag[place.index] : -1;
    }
    return place.index < 9 ? game->bench[place.index] : -1;
}

// **Decided by content, where the game decides**: the bench works raw things, and what was made
// on it does not go back on it; the satchel takes anything. A slot is handed `takes` only where
// this says yes for what is carried, so a bench cell under a torch declares no target, is dark,
// and refuses.
static bool _craft_takes(const game_t *game, craft_place_t from, craft_place_t onto)
{
    int32_t kind = _craft_kind(game, from);
    if (kind < 0)
    {
        return false;
    }
    return onto.grid == CRAFT_SATCHEL || (uint32_t)kind < CRAFT_INGREDIENTS;
}

// An item back into the satchel: into the pile of its kind if there is one, else into the first
// empty slot. Nothing is ever destroyed by a gesture that was not asked for it - and **there is
// always room**: the satchel keeps one pile a kind, there are as many slots as kinds, so a kind
// with no pile has an empty slot. (With two piles of one kind, as the screen once started with,
// a thing made on the bench could find the satchel full and was gone.)
static void _craft_return(game_t *game, int32_t item)
{
    if (item < 0)
    {
        return;
    }
    for (uint32_t slot = 0; slot < CRAFT_BAG_COLUMNS * CRAFT_BAG_ROWS; slot++)
    {
        if (game->bag[slot] == (uint32_t)item && game->bag_count[slot] > 0)
        {
            game->bag_count[slot]++;
            return;
        }
    }
    for (uint32_t slot = 0; slot < CRAFT_BAG_COLUMNS * CRAFT_BAG_ROWS; slot++)
    {
        if (game->bag_count[slot] == 0)
        {
            game->bag[slot] = (uint32_t)item;
            game->bag_count[slot] = 1;
            return;
        }
    }
}

static void _page_inventory(ui::builder_t frame, game_t *game, bool skinned)
{
    using namespace ui;
    static const char *const ITEMS[INVENTORY_COLUMNS * INVENTORY_ROWS] = {
        "Torch", "Rope", "Ration", "Elixir", "Key",
        "Dagger", "Shield", "Charm", "Map", "Lantern",
        "Ember", "Sigil", "Flask", "Coin", "Relic"};
    static const char *const ICONS[INVENTORY_COLUMNS * INVENTORY_ROWS] = {
        "minimap_icon_star_yellow", "minimap_icon_jewel_white", "minimap_icon_star_white", "minimap_icon_jewel_red", "minimap_icon_exclamation_yellow",
        "minimap_icon_star_red", "minimap_icon_jewel_yellow", "minimap_icon_star_white", "minimap_icon_exclamation_white", "minimap_icon_star_yellow",
        "minimap_icon_jewel_red", "minimap_icon_star_red", "minimap_icon_jewel_white", "minimap_icon_star_yellow", "minimap_icon_exclamation_red"};
    begin_box(frame, {.width = grow(), .height = grow(), .align_x = alignment_t::center, .align_y = alignment_t::center});
    game::begin_panel(frame, {.id = "bag", .gap = points(10.0f), .padding = edges(18.0f)});
    game::label(frame, "Satchel", {.style = "game.text.title"});
    game::begin_panel(frame, {.id = "grid", .style = "game.panel.inset", .gap = points(6.0f), .padding = edges(8.0f)});
    for (uint32_t row = 0; row < INVENTORY_ROWS; row++)
    {
        begin_box(frame, {.id = format(frame, "row %u", row), .direction = direction_t::row, .gap = points(6.0f)});
        for (uint32_t column = 0; column < INVENTORY_COLUMNS; column++)
        {
            uint32_t slot = row * INVENTORY_COLUMNS + column;
            game::button_options_t options = {};
            options.id = format(frame, "slot %u", slot);
            options.width = fixed(56.0f);
            options.height = fixed(56.0f);
            options.sprite = skinned ? _sprite(ICONS[slot]) : nullptr;
            options.tooltip = ITEMS[slot]; // the family's own sheet, on the slot the cursor is on
            if (game::button(frame, skinned ? format(frame, "##%s", ITEMS[slot]) : ITEMS[slot], options).clicked)
            {
                game->inventory = slot;
            }
        }
        end_box(frame);
    }
    game::end_panel(frame);
    game::label(frame, format(frame, "Carrying: %s", ITEMS[game->inventory]));
    game::end_panel(frame);
    end_box(frame);
}

// Page 7: a dialogue box. The reveal is **a fraction and not a timer** - the layout is the whole
// string's at every fraction, so nothing beside it reflows as the words arrive, which is the one
// thing only the core can do.
static void _page_dialogue(ui::builder_t frame, game_t *game, bool skinned)
{
    using namespace ui;
    static const char *const CHOICES[3] = {"Ask about the shrine", "Offer the sigil", "Say nothing"};
    const char *line = "The way below has been shut since the lanterns went out. If you mean to go "
                       "down there, you will want more than a torch.";
    begin_box(frame, {.width = grow(), .height = grow(), .align_y = alignment_t::end, .padding = edges(24.0f)});
    game::begin_panel(frame, {.id = "dialogue", .width = grow(), .gap = points(10.0f), .padding = edges(16.0f)});
    begin_box(frame, {.width = grow(), .direction = direction_t::row, .gap = points(14.0f)});
    if (skinned)
    {
        game::begin_panel(frame, {.id = "portrait", .style = "game.panel.inset", .padding = edges(8.0f)});
        game::sprite(frame, _sprite("minimap_compass_toon_e"), {64.0f, 64.0f});
        game::end_panel(frame);
    }
    begin_box(frame, {.width = grow(), .gap = points(6.0f)});
    game::label(frame, "Keeper of the Gate", {.style = "game.text.title"});
    // `ui::text` rather than `game::label`, because the reveal is a core option and the family's
    // label carries only the skin's look - which is the honest split: an app reaching past a
    // component for something the core has is not a defect, it is the core being public.
    ui::text(frame, line,
             {.wrap = pyco::text::wrap_t::word, .width = grow(), .style = {.text = theme_style(context(frame), "game.text").text}, .reveal = points(game->dialogue_revealed), .reveal_fade = points(3.0f)});
    end_box(frame);
    end_box(frame);
    game::list_t list = game::begin_list(frame, {.id = "choices", .width = grow(), .wrap = true});
    for (uint32_t index = 0; index < 3; index++)
    {
        game::row(frame, &list, CHOICES[index]);
    }
    game::end_list(frame, &list);
    game::end_panel(frame);
    end_box(frame);
}

// Page 8: a shop. The gold counts **down** toward what is left, which is `ui::animate` and the
// reason a counter is a control rather than a formatted string.
static void _page_shop(ui::builder_t frame, game_t *game)
{
    using namespace ui;
    struct offer_t
    {
        const char *name;
        const char *price;
        int64_t cost;
    };
    static const offer_t OFFERS[4] = {{"Oil flask", "12", 12}, {"Rope, 50ft", "25", 25}, {"Warded lantern", "140", 140}, {"Shrine token", "300", 300}};
    begin_box(frame, {.width = grow(), .height = grow(), .align_x = alignment_t::center, .align_y = alignment_t::center});
    game::begin_panel(frame, {.id = "shop", .width = fixed(400.0f), .gap = points(10.0f), .padding = edges(18.0f)});
    begin_box(frame, {.width = grow(), .direction = direction_t::row, .align_y = alignment_t::center});
    game::banner(frame, "Provisioner");
    spacer(frame);
    game::counter(frame, game->gold, {.id = "gold", .suffix = " gold"});
    end_box(frame);
    game::list_t list = game::begin_list(frame, {.id = "offers", .width = grow(), .wrap = true});
    for (uint32_t index = 0; index < PYCO_COUNT_OF(OFFERS); index++)
    {
        game::row(frame, &list, OFFERS[index].name, {.detail = OFFERS[index].price, .disabled = game->gold_wanted < OFFERS[index].cost});
    }
    game::list_event_t chosen = game::end_list(frame, &list);
    if (chosen.chosen_this_frame && chosen.chosen < PYCO_COUNT_OF(OFFERS))
    {
        game->gold_wanted = maximum<int64_t>(game->gold_wanted - OFFERS[chosen.chosen].cost, 0);
    }
    game::label(frame, "A row you cannot afford is disabled, and the cursor still walks past it.", {.width = grow(), .wrap = pyco::text::wrap_t::word});
    game::end_panel(frame);
    end_box(frame);
}

// Page 9: the display scale, live - and at a **real** scale.
//
// It used to draw the panel three times inside three transform roots, which was the wrong
// demonstration and said so under any reading: a transform root scales the *rasterised result*, so
// the text came out bilinear-magnified rather than re-rasterised at its em, the sprites' pixel
// scale never changed, and a child's clip was the parent's unscaled rectangle. That is a magnifier
// over one drawing, and what a display scale does is nothing like it.
//
// So the page draws the panel **once**, at the context's own scale, and `[` / `]` (and `--scale`)
// step `ui::set_scale` through 1, 1.5 and 2. The whole window re-solves: the text is shaped and
// rasterised at the new em, the sprites' pixel scale rounds down again, every point measure is
// multiplied afresh. That is what a person dragging a window between two displays gets, and what
// this page shows.
static void _page_scale(ui::builder_t frame, game_t *game)
{
    using namespace ui;
    begin_box(frame, {.width = grow(), .height = grow(), .direction = direction_t::column, .gap = points(14.0f), .padding = edges(24.0f), .align_x = alignment_t::start});
    game::begin_panel(frame, {.id = "frame", .width = fixed(260.0f), .gap = points(10.0f), .padding = edges(14.0f)});
    game::label(frame, format(frame, "scale %.2f", (float64_t)scale(frame)), {.style = "game.text.title"});
    game::button(frame, "Rest", {.width = grow()});
    push_forced_state(frame, control_state_t::active);
    game::button(frame, "Held", {.width = grow()});
    pop_forced_state(frame);
    game::progress(frame, 0.55f, {.id = "bar", .width = grow(), .no_ghost = true});
    game::end_panel(frame);
    game::label(frame, "[ and ] step the display scale: 1, 1.5, 2");
    game::label(frame, "the text re-rasterises and the sprites' pixel scale rounds down - it is not a magnifier");
    PYCO_UNUSED(game);
    end_box(frame);
}

// Page 10 (key 0): an inventory and a crafting bench, which is the screen a game has that asks
// most of a control family - a grid of slots that carry a picture *and* a count, a second grid
// that takes what the first one hands it, and a result.
//
// Three things about it are the point rather than the decoration.
//
// **The pad walks it through spatial navigation alone.** Every slot is an ordinary
// `game::button` - a tab stop, nothing more - so the arrows and the d-pad move between them
// because the core's spatial navigation reads their rectangles, not because this page routes a
// single key. Two grids and a button, and the code below contains no navigation at all.
//
// **Nothing here knows what "carried" is.** Every slot is a `game::slot` - one item that is both
// ends of a carry - and the carry is the core's: a thing is dragged from a slot with the button
// held, or picked up by a click, Enter, Space or the pad's south and put down by the next, and
// either way it is one drag. The screen keeps no "what the hand holds": it reads the drag
// (`drag_data`) as it declares, a slot it came from wears `active` because the family asks the
// core whose drag is in flight, and `game::hand` - declared once, after the page, for every page -
// draws what is carried where it is.
//
// **One function moves a thing** (`_craft_move`), and it is called from a slot's `dropped` and
// from nowhere else: a move is carried out by what took it. Which of place, swap and add-to-a-pile
// it is comes out of what the two ends hold rather than out of a mode.
//
// **The recipes are data.** A recipe is three ingredient ids and a result, in a static array; the
// craft is a comparison of two arrays. Nothing in the page knows what a torch is.
static void _craft_move(game_t *game, craft_place_t from, craft_place_t onto)
{
    int32_t kind = _craft_kind(game, from);
    if (kind < 0 || !_craft_takes(game, from, onto) || (from.grid == onto.grid && from.index == onto.index))
    {
        return;
    }
    if (from.grid == CRAFT_SATCHEL && onto.grid == CRAFT_SATCHEL)
    {
        // a pile moves whole: placed on an empty slot, and changing places with another pile
        uint32_t kind_there = game->bag[onto.index];
        uint32_t count_there = game->bag_count[onto.index];
        game->bag[onto.index] = game->bag[from.index];
        game->bag_count[onto.index] = game->bag_count[from.index];
        game->bag[from.index] = kind_there;
        game->bag_count[from.index] = count_there;
    }
    else if (from.grid == CRAFT_SATCHEL)
    {
        // a cell holds one: one leaves the pile, and what the cell held goes back to the satchel
        int32_t was = game->bench[onto.index];
        game->bench[onto.index] = kind;
        game->bag_count[from.index]--;
        _craft_return(game, was);
    }
    else if (onto.grid == CRAFT_SATCHEL)
    {
        // added to the pile of its kind wherever that lies, else placed on the slot it was put
        // down on where that is empty, else on the first that is: one pile a kind
        game->bench[from.index] = -1;
        bool piled = false;
        for (uint32_t slot = 0; slot < CRAFT_BAG_COLUMNS * CRAFT_BAG_ROWS && !piled; slot++)
        {
            piled = game->bag_count[slot] > 0 && game->bag[slot] == (uint32_t)kind;
            if (piled)
            {
                game->bag_count[slot]++;
            }
        }
        if (!piled && game->bag_count[onto.index] == 0)
        {
            game->bag[onto.index] = (uint32_t)kind;
            game->bag_count[onto.index] = 1;
        }
        else if (!piled)
        {
            _craft_return(game, kind);
        }
    }
    else
    {
        game->bench[from.index] = game->bench[onto.index]; // two cells change places
        game->bench[onto.index] = kind;
    }
}

static void _page_crafting(ui::builder_t frame, game_t *game, bool skinned)
{
    using namespace ui;
    uint64_t first_slot = 0;
    // What is carried, read off the drag as the page declares - a frame behind, like every
    // decision made by content - and from it what each slot takes.
    craft_place_t carried = {};
    const void *carried_bytes = nullptr;
    size_t carried_size = 0;
    const drag_payload_t *payload = drag_payload(frame);
    bool carrying = payload && !payload->ended && drag_data(frame, CRAFT_FORMAT.text, &carried_bytes, &carried_size) && carried_size == sizeof(carried);
    if (carrying)
    {
        memcpy(&carried, carried_bytes, sizeof(carried));
    }
    int32_t in_hand = carrying ? _craft_kind(game, carried) : -1;
    // what this frame's slots report, acted on once every slot has been declared from one model
    craft_place_t moved_from = {}, moved_onto = {};
    bool moved = false;
    int32_t sent = -1; // a satchel slot whose second verb was used: one of its pile goes to the bench
    begin_box(frame, {.width = grow(), .height = grow(), .direction = direction_t::row, .gap = points(18.0f), .padding = edges(24.0f, 48.0f), .align_x = alignment_t::center, .align_y = alignment_t::center});

    // the satchel: a picture and how many of it there are
    game::begin_panel(frame, {.id = "satchel", .gap = points(10.0f), .padding = edges(18.0f)});
    game::banner(frame, "Satchel");
    game::begin_panel(frame, {.id = "grid", .style = "game.panel.inset", .gap = points(6.0f), .padding = edges(8.0f)});
    for (uint32_t row = 0; row < CRAFT_BAG_ROWS; row++)
    {
        begin_box(frame, {.id = format(frame, "row %u", row), .direction = direction_t::row, .gap = points(6.0f)});
        for (uint32_t column = 0; column < CRAFT_BAG_COLUMNS; column++)
        {
            uint32_t slot = row * CRAFT_BAG_COLUMNS + column;
            craft_place_t here = {CRAFT_SATCHEL, slot};
            game::slot_options_t options = {};
            options.id = format(frame, "bag %u", slot);
            options.width = fixed(CRAFT_SLOT);
            options.height = fixed(CRAFT_SLOT);
            if (game->bag_count[slot])
            {
                options.sprite = skinned ? _sprite(CRAFT_ICONS[game->bag[slot]]) : nullptr;
                options.detail = game->bag_count[slot] > 1 || !skinned ? format(frame, "%u", game->bag_count[slot]) : nullptr;
                options.tooltip = CRAFT_ITEMS[game->bag[slot]];
                options.format = CRAFT_FORMAT.text; // an empty slot carries nothing, which is what having no format says
                options.data = &here;
                options.size = sizeof(here);
            }
            options.takes = CRAFT_TAKES; // a satchel takes anything
            options.take_count = 1;
            game::slot_event_t event = game::slot(frame, format(frame, "##bag %u", slot), options);
            game->bag_id[slot] = element_id(frame, last(frame));
            if (slot == 0)
            {
                first_slot = game->bag_id[slot];
            }
            if (event.dropped && event.drop.data && event.drop.size == sizeof(craft_place_t))
            {
                memcpy(&moved_from, event.drop.data, sizeof(moved_from));
                moved_onto = here;
                moved = true;
            }
            if (event.refused)
            {
                game->refused_until = ui::time(frame) + 1.0;
                game->refused_kind = (int32_t)game->bag[slot];
                game->refusals++;
            }
            if (event.secondary && game->bag_count[slot])
            {
                sent = (int32_t)slot;
            }
        }
        end_box(frame);
    }
    game::end_panel(frame);
    // The line reads the drag, and for a second after a put-down nothing took, says so.
    const char *line = "Nothing in hand";
    if (ui::time(frame) < game->refused_until && game->refused_kind >= 0)
    {
        line = format(frame, "%s does not go there", CRAFT_ITEMS[game->refused_kind]);
    }
    else if (in_hand >= 0)
    {
        line = format(frame, "Carrying %s", CRAFT_ITEMS[in_hand]);
    }
    game::label(frame, line);
    game::end_panel(frame);

    // the bench: three by three, a result and a Craft button
    game::begin_panel(frame, {.id = "bench", .gap = points(10.0f), .padding = edges(18.0f)});
    game::banner(frame, "Bench");
    game::begin_panel(frame, {.id = "grid", .style = "game.panel.inset", .gap = points(6.0f), .padding = edges(8.0f)});
    for (uint32_t row = 0; row < 3; row++)
    {
        begin_box(frame, {.id = format(frame, "row %u", row), .direction = direction_t::row, .gap = points(6.0f)});
        for (uint32_t column = 0; column < 3; column++)
        {
            uint32_t cell = row * 3 + column;
            craft_place_t here = {CRAFT_BENCH, cell};
            game::slot_options_t options = {};
            options.id = format(frame, "cell %u", cell);
            options.width = fixed(CRAFT_SLOT);
            options.height = fixed(CRAFT_SLOT);
            if (game->bench[cell] >= 0)
            {
                options.sprite = skinned ? _sprite(CRAFT_ICONS[game->bench[cell]]) : nullptr;
                options.detail = skinned ? nullptr : "1";
                options.tooltip = CRAFT_ITEMS[game->bench[cell]];
                options.format = CRAFT_FORMAT.text;
                options.data = &here;
                options.size = sizeof(here);
            }
            // by content: only while what is carried is something the bench works
            if (carrying && _craft_takes(game, carried, here))
            {
                options.takes = CRAFT_TAKES;
                options.take_count = 1;
            }
            game::slot_event_t event = game::slot(frame, format(frame, "##cell %u", cell), options);
            game->bench_id[cell] = element_id(frame, last(frame));
            if (event.dropped && event.drop.data && event.drop.size == sizeof(craft_place_t))
            {
                memcpy(&moved_from, event.drop.data, sizeof(moved_from));
                moved_onto = here;
                moved = true;
            }
            if (event.refused)
            {
                game->refused_until = ui::time(frame) + 1.0;
                game->refused_kind = game->bench[cell];
                game->refusals++;
            }
        }
        end_box(frame);
    }
    game::end_panel(frame);
    if (moved)
    {
        _craft_move(game, moved_from, moved_onto);
    }
    else if (sent >= 0 && game->bag[sent] < CRAFT_INGREDIENTS)
    {
        // the second verb - the right button, the pad's north - sends one of the pile across,
        // to the bench's first empty cell
        for (uint32_t cell = 0; cell < 9; cell++)
        {
            if (game->bench[cell] < 0)
            {
                _craft_move(game, {CRAFT_SATCHEL, (uint32_t)sent}, {CRAFT_BENCH, cell});
                break;
            }
        }
    }

    int32_t result = _craft_result(game);
    begin_box(frame, {.width = grow(), .direction = direction_t::row, .gap = points(10.0f), .align_y = alignment_t::center});
    game::label(frame, result >= 0 ? format(frame, "Makes %s", CRAFT_ITEMS[result]) : "No recipe");
    spacer(frame);
    game::button_options_t craft = {};
    craft.id = "craft";
    craft.style = "game.button.primary";
    craft.width = fixed(110.0f);
    craft.disabled = result < 0;
    if (game::button(frame, "Craft", craft).clicked && result >= 0)
    {
        for (uint32_t cell = 0; cell < 9; cell++)
        {
            game->bench[cell] = -1;
        }
        _craft_return(game, result);
        game->crafted++;
    }
    end_box(frame);
    game::end_panel(frame);
    // **A screen arrives with its cursor on something**, and it has to be asked for: focus is the
    // core's and a page that has just replaced another inherits nothing at all. The satchel's
    // first slot is where a person starts, and from there the arrows are the whole of it.
    if (game->drawn_page != game->page && first_slot)
    {
        focus(frame, first_slot, focus_reason_t::keyboard);
    }
    end_box(frame);
}

// ---- the scene ---------------------------------------------------------------------------------
// A field of spinning cubes, and nothing more: what this example is about is the interface drawn
// over something that moves, in the game's own frame. Without the graphics module the same nine
// pages are drawn over a gradient through the software backend.

#if !defined(PYCO_NO_GRAPHICS)
constexpr float32_t SCENE_CUBES = 24.0f;

struct vertex_t
{
    float32_t x, y, z;
    float32_t r, g, b;
};
static const vertex_t CUBE_VERTICES[8] = {
    {-0.5f, -0.5f, -0.5f, 0.35f, 0.30f, 0.45f},
    {0.5f, -0.5f, -0.5f, 0.55f, 0.35f, 0.40f},
    {0.5f, 0.5f, -0.5f, 0.60f, 0.50f, 0.35f},
    {-0.5f, 0.5f, -0.5f, 0.30f, 0.40f, 0.55f},
    {-0.5f, -0.5f, 0.5f, 0.25f, 0.28f, 0.42f},
    {0.5f, -0.5f, 0.5f, 0.50f, 0.32f, 0.36f},
    {0.5f, 0.5f, 0.5f, 0.66f, 0.56f, 0.40f},
    {-0.5f, 0.5f, 0.5f, 0.28f, 0.36f, 0.50f},
};
static const uint16_t CUBE_INDICES[36] = {0, 1, 2, 0, 2, 3, 4, 6, 5, 4, 7, 6, 0, 4, 5, 0, 5, 1, 3, 2, 6, 3, 6, 7, 0, 3, 7, 0, 7, 4, 1, 5, 6, 1, 6, 2};
#endif

// ---- the pad selftest --------------------------------------------------------------------------
// Two halves, driven two ways, and the split is the library's rule rather than a shortcut.
//
// The context that takes a pad is the one whose window has the **keyboard focus** (a pad's
// events name no window, so something has to say which context they are for), and a
// hidden window never has it. So a real gamepad event cannot reach a menu here by design - and
// driving one anyway would be checking that a refusal refuses.
//
// What *can* be checked, and is: the half before the ui, with a **virtual pad** SDL attaches
// exactly as `pyco-base-tests` does - the hotplug, the open pyco base does for itself, and a
// button edge arriving at `application::gamepad_button_pressed`. And the half after it, with keys:
// south *is* Enter and east *is* Escape from `_resolve_key` onward, so the menus are walked down
// the very path a pad walks.

static void _push_key(application::window_t window, application::key_t key, bool down)
{
    SDL_Event event = {};
    event.type = down ? SDL_EVENT_KEY_DOWN : SDL_EVENT_KEY_UP;
    event.key.windowID = SDL_GetWindowID(application::sdl_window(window));
    event.key.scancode = (SDL_Scancode)key;
    event.key.down = down;
    SDL_PushEvent(&event);
}

struct selftest_t
{
    uint32_t checks, failures;
    vector2_t pointer; // where the pushed pointer events have put it, so each motion carries a real delta
};

// A real pointer at the hidden window, one event a frame as a hand makes them. The **deltas
// matter**: the core's drag threshold is a sum of the motion's deltas, not a difference of places.
static void _push_motion(application::window_t window, selftest_t *test, vector2_t to, bool held)
{
    SDL_Event event = {};
    event.type = SDL_EVENT_MOUSE_MOTION;
    event.motion.windowID = SDL_GetWindowID(application::sdl_window(window));
    event.motion.state = held ? SDL_BUTTON_LMASK : 0;
    event.motion.x = to.x;
    event.motion.y = to.y;
    event.motion.xrel = to.x - test->pointer.x;
    event.motion.yrel = to.y - test->pointer.y;
    SDL_PushEvent(&event);
    test->pointer = to;
}

static void _push_button(application::window_t window, const selftest_t &test, bool down, Uint8 button = SDL_BUTTON_LEFT)
{
    SDL_Event event = {};
    event.type = down ? SDL_EVENT_MOUSE_BUTTON_DOWN : SDL_EVENT_MOUSE_BUTTON_UP;
    event.button.windowID = SDL_GetWindowID(application::sdl_window(window));
    event.button.button = button;
    event.button.down = down;
    event.button.clicks = 1;
    event.button.x = test.pointer.x;
    event.button.y = test.pointer.y;
    SDL_PushEvent(&event);
}

// The middle of an element as the frame before solved it, in points - where a pointer is aimed.
static vector2_t _middle(ui::builder_t frame, uint64_t element)
{
    rectangle_t box = ui::element_result(frame, element).rectangle;
    float32_t device = ui::scale(frame) > 0.0f ? ui::scale(frame) : 1.0f;
    return {(box.x + box.width * 0.5f) / device, (box.y + box.height * 0.5f) / device};
}

static uint32_t _empty_cell(const game_t &game)
{
    for (uint32_t cell = 0; cell < 9; cell++)
    {
        if (game.bench[cell] < 0)
        {
            return cell;
        }
    }
    return 0;
}

static uint32_t _filled_cells(const game_t &game)
{
    uint32_t filled = 0;
    for (uint32_t cell = 0; cell < 9; cell++)
    {
        filled += game.bench[cell] >= 0 ? 1 : 0;
    }
    return filled;
}

static void _check(selftest_t *test, bool ok, const char *what)
{
    test->checks++;
    if (!ok)
    {
        test->failures++;
        log_error("game_ui selftest: %s", what);
    }
}

// The level the process is at and the rate the loop is held to there, in the log - as cube says it,
// and for the same reason: the read-out a hand would look at is on the very window it has just
// covered. The rate is asked of the library, so it is the row's where the settings said one and the
// level's own where they did not. Said once the loop has decided anything, and again whenever the
// level or the rate is another.
static const char *const ACTIVITY_NAMES[application::ACTIVITY_COUNT] = {"foreground", "background", "unseen"};

struct pacing_log_t
{
    bool logged;
    application::activity_t activity;
    float32_t rate;
};

static void _log_pacing(pacing_log_t *log)
{
    application::activity_t activity = application::activity();
    float32_t rate = application::maximum_rate(activity);
    if (log->logged && activity == log->activity && rate == log->rate)
    {
        return;
    }
    log->logged = true;
    log->activity = activity;
    log->rate = rate;
    uint32_t level = (uint32_t)activity;
    application::pacing_t row = application::pacing(activity);
    const char *waits = row.on_demand ? ", and a frame only when there is a reason for one" : "";
    if (rate <= 0.0f)
    {
        log_info("game_ui: activity %s - no cap%s: a frame as often as the present allows%s", ACTIVITY_NAMES[level], row.uncapped ? ", said by name (uncapped)" : "", waits);
    }
    else if (row.maximum_rate > 0.0f) // the row as the library keeps it: a number that is no rate is nothing said, and the rate is then the level's own
    {
        log_info("game_ui: activity %s - held to %.0f frames a second, the setting's%s", ACTIVITY_NAMES[level], (double)rate, waits);
    }
    else if (activity == application::activity_t::unseen)
    {
        log_info("game_ui: activity unseen - held to %.0f frames a second, the library's own (UNSEEN_RATE): nobody can see the window and nothing is presented%s", (double)rate, waits);
    }
    else
    {
        log_info("game_ui: activity %s - held to %.0f frames a second, the library's own (BACKGROUND_RATE): the window is on show behind another application%s", ACTIVITY_NAMES[level], (double)rate, waits);
    }
}

// What the frame reads besides the game's own state: the frame is a function `run` calls, so what
// was `main`'s is a struct's - the selftest's walk among it.
struct loop_t
{
    game_t *game;
    assets_t *assets;
    application::window_t window;
    ui::context_t panel;
#if !defined(PYCO_NO_GRAPHICS)
    graphics::context_t gpu;
    graphics::pipeline_t pipeline;
    graphics::buffer_t vertex_buffer;
    graphics::buffer_t index_buffer;
    float32_t angle; // the scene's spin: a build without graphics has no scene
#endif
    bool selftest;
    bool stage_quit;
    bool stage_carry;
    const char *theme_path;
    const char *screenshot_path;
    uint64_t screenshot_frame;
    uint32_t close_after;
    uint32_t skinned_for;     // which page's skin the table currently holds
    uint32_t said_background; // the settings row as it was last said to the library
    bool scripted;            // a run that is driven or counts frames: it says no pacing, and keeps no display awake
    bool played_said;         // the page was play when the display was last said
    bool played_known;        // it has been said: the first frame is no edge
    pacing_log_t pacing_log;
    selftest_t test;
    uint32_t step;
    uint64_t settled_cursor;
    uint32_t crafted_before; // the crafting screen's tally before the walk
    uint32_t carried_count;  // and the satchel count of the slot the hand picks from
    // what the selftest reads off each frame: whether a thing is carried and where, and where
    // the slots stand - asked inside the frame, of the ui, never of the page's own bookkeeping
    bool test_carried;
    bool test_hand; // the family's hand was drawn in the frame before
    ui::drag_place_t test_place;
    vector2_t test_bag[8], test_bench[9];
    uint32_t target_cell; // the bench cell a gesture of the selftest is aimed at
};

static void _frame(void *user_data)
{
    loop_t *loop = (loop_t *)user_data;
    game_t &game = *loop->game;
    assets_t &assets = *loop->assets;
    application::window_t window = loop->window;
    ui::context_t panel = loop->panel;
#if !defined(PYCO_NO_GRAPHICS)
    graphics::context_t gpu = loop->gpu;
    graphics::pipeline_t pipeline = loop->pipeline;
    graphics::buffer_t vertex_buffer = loop->vertex_buffer;
    graphics::buffer_t index_buffer = loop->index_buffer;
#endif
    bool selftest = loop->selftest;
    bool stage_quit = loop->stage_quit;
    bool &stage_carry = loop->stage_carry;
    const char *theme_path = loop->theme_path;
    const char *screenshot_path = loop->screenshot_path;
    uint64_t screenshot_frame = loop->screenshot_frame;
    uint32_t close_after = loop->close_after;
    uint32_t &skinned_for = loop->skinned_for;
    selftest_t &test = loop->test;
    uint32_t &step = loop->step;
    uint64_t &settled_cursor = loop->settled_cursor;
    uint32_t &crafted_before = loop->crafted_before;
    uint32_t &carried_count = loop->carried_count;
    bool &test_carried = loop->test_carried;
    bool &test_hand = loop->test_hand;
    ui::drag_place_t &test_place = loop->test_place;
    vector2_t(&test_bag)[8] = loop->test_bag;
    vector2_t(&test_bench)[9] = loop->test_bench;
    uint32_t &target_cell = loop->target_cell;
    _log_pacing(&loop->pacing_log);
    // The number keys pick a page, as examples/motion's transport does - a game would open
    // these from its own state machine, and examples/node_ui is that.
    // Keys 1 to 9, and **0 for the tenth** - which is where a tenth page goes on a keyboard
    // and is why the crafting screen joining them renumbered nothing.
    for (uint32_t index = 0; index + 1 < PAGE_COUNT; index++)
    {
        if (!ui::wants_keyboard(panel) && application::key_pressed(window, (application::key_t)((uint32_t)application::key_t::digit_1 + index)))
        {
            game.page = index;
        }
    }
    if (!ui::wants_keyboard(panel) && application::key_pressed(window, application::key_t::digit_0))
    {
        game.page = PAGE_COUNT - 1;
    }
    // `[` and `]` step the **display scale**, which is what page 9 is a demonstration of: not
    // a magnifier over one drawing, but the whole window re-solved at another scale - the text
    // shaped and rasterised at its new em, every point measure multiplied afresh, the sprites'
    // pixel scale rounded down again. `set_scale` takes effect at the next begin, like a theme.
    if (!ui::wants_keyboard(panel))
    {
        static const float32_t SCALES[3] = {1.0f, 1.5f, 2.0f};
        int32_t scale_direction = application::key_pressed(window, application::key_t::right_bracket) ? 1 : (application::key_pressed(window, application::key_t::left_bracket) ? -1 : 0);
        if (scale_direction)
        {
            game.scale_step = (uint32_t)clamp((int32_t)game.scale_step + scale_direction, 0, 2);
            ui::set_scale(panel, SCALES[game.scale_step]);
        }
    }
    // A key or a pad button damages, heals and scores, so every animation on the HUD can be
    // watched rather than taken on trust: the bar's ghost, its pulse under the threshold, and
    // the counter climbing.
    bool struck = !ui::wants_keyboard(panel) && application::key_pressed(window, application::key_t::space);
    for (uint32_t pad = 0; pad < application::gamepad_count() && !struck; pad++)
    {
        struck = !ui::wants_gamepad(panel) && application::gamepad_button_pressed(application::gamepad_at(pad), application::gamepad_button_t::west);
    }
    if (struck)
    {
        game.health_wanted = game.health_wanted > 0.15f ? game.health_wanted - 0.18f : 1.0f;
        game.score += 125;
        game.hotbar = (game.hotbar + 1) % HOTBAR_SLOTS;
    }

    // The skin is swapped **between frames**, which is all a skin swap is: the named-style
    // table is read at declaration, so the page that ran last frame decides nothing.
    uint32_t wants = game.page == 2 ? 2u : (game.page == 3 ? 3u : 1u);
    if (wants != skinned_for)
    {
        _clear_skin(panel);
        if (wants == 2)
        {
            _borders_skin(panel);
        }
        else if (wants == 1)
        {
            _adventure_skin(panel);
        }
        if (theme_path)
        {
            // A designer's own file, over whatever the page set: the last loader wins, which
            // is what "additive" means and why this comes after the page's own skin.
            if (!ui::styles_load(panel, theme_path))
            {
                log_error("%s", error());
            }
        }
        skinned_for = wants;
    }

    bool skinned = game.page != 3 && assets.adventure_ready;
    ui::builder_t frame = ui::begin(panel);
    // The values the HUD draws are the game's and move on the game's clock, which is what
    // makes the bar's ghost a *delay* rather than a second value: the bar follows at once and
    // the ghost is the family easing behind it. `ui::delta` is the clamped one, so a hitch
    // does not teleport the bar.
    float32_t step_seconds = game.pinned_time > 0.0 ? 0.0f : ui::delta(frame);
    game.health += (game.health_wanted - game.health) * minimum(step_seconds * 8.0f, 1.0f);
    game.dialogue_revealed = game.pinned_time > 0.0 ? (float32_t)clamp(game.pinned_time * 0.35, 0.0, 1.0) : minimum(game.dialogue_revealed + step_seconds * 0.35f, 1.0f);
    // **The page this frame declares**, remembered before the switch: a row on the menu moves
    // `game.page` *while* the menu is being declared, so "the page the game is on" and "the
    // page that was drawn" are different things for exactly one frame - and that is the frame
    // a screen would otherwise miss its own arrival on, and open with no cursor.
    uint32_t declared = game.page;
    // **A screen that is left while something is carried puts it back.** A carried thing
    // outlives the slot it came from - that is what lets it cross a tab - so nothing but the
    // game can say that leaving the screen ends it: asked on the frame the page changes, by
    // a number key or by the game itself. With nothing carried it is nothing.
    if (declared != game.drawn_page)
    {
        ui::drag_cancel(frame);
    }
    switch (declared)
    {
    case 0:
        _page_hud(frame, &game, skinned);
        break;
    case 1:
    case 2:
    case 3:
        _page_menu(frame, &game);
        break;
    case 4:
        _page_settings(frame, &game, stage_quit);
        break;
    case 5:
        _page_inventory(frame, &game, skinned);
        break;
    case 6:
        _page_dialogue(frame, &game, skinned);
        break;
    case 7:
        _page_shop(frame, &game);
        break;
    case 8:
        _page_scale(frame, &game);
        break;
    case 9:
    default:
        _page_crafting(frame, &game, skinned);
        break;
    }
    // **The hand, once, after the screen, for every page**: what is carried, drawn where it
    // is - beside the pointer, or lifted off the cursor's slot. It declares nothing unless a
    // thing from a slot is carried and somewhere in this window.
    ui::game::hand(frame, {.size = CRAFT_SLOT});
    game.cursor = ui::focused(frame); // asked inside the frame: it is what this resolve left
    if (selftest)
    {
        const ui::drag_payload_t *in_flight = ui::drag_payload(frame);
        test_carried = in_flight && !in_flight->ended;
        test_place = ui::drag_place(frame);
        test_hand = ui::element_result(frame, ui::id(frame, "game hand")).present;
        for (uint32_t slot = 0; slot < PYCO_COUNT_OF(test_bag); slot++)
        {
            test_bag[slot] = _middle(frame, game.bag_id[slot]);
        }
        for (uint32_t cell = 0; cell < PYCO_COUNT_OF(test_bench); cell++)
        {
            test_bench[cell] = _middle(frame, game.bench_id[cell]);
        }
    }
    ui::end(frame);
    if (stage_carry && declared == PAGE_COUNT - 1 && game.cursor != 0)
    {
        // --carry: one real key, once the screen has put its cursor on the first satchel
        // slot. Enter picks the thing up, and from the frame after the hand is on that slot.
        _push_key(window, application::key_t::enter, true);
        _push_key(window, application::key_t::enter, false);
        stage_carry = false;
    }
    game.drawn_page = declared; // the cursor is asked for on the frame a page first draws

    if (selftest)
    {
        // A key pushed on step N is resolved on step N + 1, and a **settling frame** follows
        // every transition: input is resolved at `begin` against the *previous* frame's tree.
        if (step == 9)
        {
            settled_cursor = game.cursor; // where the cursor was before the direction below
        }
        switch (step)
        {
        case 0:
            _check(&test, game.page == 1, "the selftest did not open on the adventure menu");
            break;
        case 3:
            _push_key(window, application::key_t::down, true); // the d-pad's down, by the time it reaches the core
            _push_key(window, application::key_t::down, false);
            break;
        case 5:
            _push_key(window, application::key_t::enter, true); // south
            _push_key(window, application::key_t::enter, false);
            break;
        case 7:
            _check(&test, game.page == 4, "south on Settings did not open the settings page");
            break;
        case 9:
            // The screen took the cursor when it arrived, which is what makes it walkable from
            // a pad at all - and the check is "something has the keyboard", not
            // `wants_keyboard`, which answers a different question: whether the ui *consumed*
            // input this frame.
            _check(&test, game.cursor != 0, "the settings page did not take the cursor when it arrived");
            break;
        case 10:
            _push_key(window, application::key_t::right, true); // the d-pad's right, on the tab strip
            _push_key(window, application::key_t::right, false);
            break;
        case 13:
            _check(&test, game.cursor != 0 && game.cursor != settled_cursor, "right did not move the cursor along the settings page");
            break;
        // ---- the crafting screen: carried by the keys a pad is, and by a real pointer --
        // Two grids of `game::slot`s and a button, every slot an ordinary tab stop, and
        // **not one line of navigation or of carrying** in the page: the arrows move between
        // the slots because the core's spatial navigation reads their rectangles, and a thing
        // goes with them because a carried drag is where the hand is.
        case 16:
            game.page = PAGE_COUNT - 1; // key 0
            break;
        case 18:
            _check(&test, game.cursor != 0, "the crafting page did not take the cursor when it arrived");
            crafted_before = game.crafted;
            carried_count = game.bag_count[0];
            _push_key(window, application::key_t::enter, true); // south on the first satchel slot: pick it up
            _push_key(window, application::key_t::enter, false);
            break;
        case 20:
        case 21:
        case 22:
        case 23:
            // **One press per frame**, which is what a person does and what the core's
            // one-frame rule is about: a direction is resolved against the tree the *previous*
            // frame solved. Four rights walk the satchel's row and cross into the bench, the
            // cursor never nowhere on the way and the thing on it at every step.
            _check(&test, test_carried && test_place.on_focus, step == 20 ? "south on a satchel slot did not pick the thing up onto the cursor" : "the thing was dropped walking right");
            _check(&test, game.cursor != 0 && test_place.element == game.cursor, "the hand is not on the cursor's slot");
            _check(&test, step == 20 || test_hand, "the hand is not drawn while the thing is carried");
            _push_key(window, application::key_t::right, true);
            _push_key(window, application::key_t::right, false);
            break;
        case 24:
            _check(&test, game.cursor != 0 && test_carried && test_place.element == game.cursor, "the hand did not follow the cursor into the bench");
            _check(&test, test_place.over == game.cursor, "the bench's cell under the cursor does not offer to take an ingredient");
            _push_key(window, application::key_t::enter, true); // south on a bench cell: put it down
            _push_key(window, application::key_t::enter, false);
            break;
        case 26:
        {
            bool placed = false;
            for (uint32_t cell = 0; cell < 9 && !placed; cell++)
            {
                placed = game.bench[cell] == 0;
            }
            _check(&test, placed, "south on a bench cell did not put the carried thing down");
            _check(&test, !test_carried && !test_hand, "the hand still holds what it put down");
            _check(&test, game.bag_count[0] + 1 == carried_count, "the satchel's count did not move when the thing left it");
            // ... and a real pointer from here. A click on the torch picks it up.
            _push_motion(window, &test, test_bag[4], false);
            break;
        }
        case 27:
            _push_button(window, test, true);
            break;
        case 28:
            _push_button(window, test, false);
            break;
        case 30:
            _check(&test, test_carried && !test_place.on_focus, "a click on a satchel slot did not pick the thing up at the pointer");
            _push_motion(window, &test, test_bench[4], false); // over the bench, which takes nothing that was made on it
            break;
        case 32:
            _check(&test, test_carried && test_place.over == 0, "the bench offers to take a torch");
            _push_button(window, test, true); // a put-down where nothing takes it
            break;
        case 33:
            _push_button(window, test, false);
            break;
        case 35:
            _check(&test, test_carried, "a put-down that was refused ended the carry");
            _check(&test, game.refusals == 1, "the slot the torch came from was not told its put-down was refused");
            _check(&test, _filled_cells(game) == 1 && game.bag_count[4] == 1, "a refused put-down moved something");
            _push_key(window, application::key_t::escape, true); // east: put it back
            _push_key(window, application::key_t::escape, false);
            break;
        case 37:
            _check(&test, !test_carried && game.bag_count[4] == 1, "Escape did not put the torch back where it was");
            // The keyboard's move again, made by a real drag: the sigil, held, onto the bench.
            target_cell = _empty_cell(game);
            _push_motion(window, &test, test_bag[1], false);
            break;
        case 38:
            _push_button(window, test, true);
            break;
        case 39:
            _push_motion(window, &test, {(test_bag[1].x + test_bench[target_cell].x) * 0.5f, (test_bag[1].y + test_bench[target_cell].y) * 0.5f}, true);
            break;
        case 40:
            _push_motion(window, &test, test_bench[target_cell], true);
            break;
        case 42:
            _check(&test, test_carried && test_place.over == game.bench_id[target_cell], "the bench's cell under a held sigil does not offer to take it");
            _push_button(window, test, false);
            break;
        case 44:
            _check(&test, game.bench[target_cell] == 1 && game.bag_count[1] == 2 && !test_carried, "a sigil dragged onto the bench did not move");
            // ... and by a click and a second click: the cord.
            target_cell = _empty_cell(game);
            _push_motion(window, &test, test_bag[2], false);
            break;
        case 45:
            _push_button(window, test, true);
            break;
        case 46:
            _push_button(window, test, false);
            break;
        case 48:
            _check(&test, test_carried, "a click on the cord did not pick it up");
            _push_motion(window, &test, test_bench[target_cell], false);
            break;
        case 50:
            _push_button(window, test, true); // the second click's press is the put-down
            break;
        case 51:
            _push_button(window, test, false);
            break;
        case 53:
            _check(&test, game.bench[target_cell] == 2 && game.bag_count[2] == 3 && !test_carried, "a cord clicked up and clicked down on the bench did not move");
            // Dragged a few points and let go on its own slot: it is where it was.
            _push_motion(window, &test, test_bag[3], false);
            break;
        case 54:
            _push_button(window, test, true);
            break;
        case 55:
            _push_motion(window, &test, {test_bag[3].x + 9.0f, test_bag[3].y}, true);
            break;
        case 56:
            _check(&test, test_carried, "a press that travelled on a satchel slot did not begin a drag");
            _push_button(window, test, false);
            break;
        case 58:
            _check(&test, !test_carried && game.bag_count[3] == 3 && _filled_cells(game) == 3, "a shard let go on its own slot is not where it was");
            _push_button(window, test, true); // ... and pressed twice: a click picks it up
            break;
        case 59:
            _push_button(window, test, false);
            break;
        case 61:
            _check(&test, test_carried, "a click on the shard did not pick it up");
            _push_button(window, test, true); // and the second, on the slot it came from, puts it back
            break;
        case 62:
            _push_button(window, test, false);
            break;
        case 64:
            _check(&test, !test_carried && game.bag_count[3] == 3 && _filled_cells(game) == 3, "a shard pressed twice is not where it was");
            // The second verb: the right button on the cords sends one of them across.
            _push_motion(window, &test, test_bag[2], false);
            break;
        case 65:
            _push_button(window, test, true, SDL_BUTTON_RIGHT);
            break;
        case 66:
            _push_button(window, test, false, SDL_BUTTON_RIGHT);
            break;
        case 68:
            _check(&test, !test_carried && game.bag_count[2] == 2 && _filled_cells(game) == 4, "the right button on a pile did not send one of it to the bench");
            _push_motion(window, &test, test_bag[3], false);
            break;
        case 69:
            _push_button(window, test, true); // picked up once more, and the screen left with it in the hand
            break;
        case 70:
            _push_button(window, test, false);
            break;
        case 72:
            _check(&test, test_carried, "a click on the shard did not pick it up");
            game.page = 4;
            break;
        case 74:
            _check(&test, !test_carried, "leaving the screen left the thing carried");
            _check(&test, game.bag_count[3] == 3 && _filled_cells(game) == 4, "leaving the screen while carrying moved something");
            break;
        case 76:
        {
            uint32_t diagnostics = 0;
            ui::diagnostics(panel, &diagnostics);
            _check(&test, diagnostics == 0, "the frame has diagnostics: a duplicate id, an anonymous item, a drop nobody declared, or a layer nobody answers");
            _check(&test, crafted_before == game.crafted, "nothing was crafted, and nothing should have been: an ember, a sigil and a cord are no recipe");
            application::request_quit();
            break;
        }
        default:
            break;
        }
        step++;
    }

    bool take_screenshot = screenshot_path && application::frame_index() == screenshot_frame;
#if !defined(PYCO_NO_GRAPHICS)
    if (ui::backend(panel) == ui::backend_t::gpu)
    {
        // The scene's step is the frame's delta cut to SCENE_STEP_LIMIT: behind another window,
        // paused, the frame that follows the pause is handed the whole of it, and the cubes would
        // jump by it.
        loop->angle += minimum(application::delta_time(), SCENE_STEP_LIMIT);
        float32_t angle = loop->angle;
        graphics::commands_t commands = graphics::begin_frame(gpu);
        if (!handle_is_valid(commands.handle))
        {
            return;
        }
        if (graphics::begin_window(commands, window))
        {
            int32_t pixels_x = 0, pixels_y = 0;
            application::pixel_size(window, &pixels_x, &pixels_y);
            matrix4_t projection = matrix4_perspective(radians(55.0f), (float32_t)pixels_x / (float32_t)maximum(pixels_y, 1), 0.1f, 120.0f);
            matrix4_t view = matrix4_look_at({0.0f, 2.0f, -9.0f}, {0.0f, 0.0f, 0.0f}, {0.0f, 1.0f, 0.0f});
            graphics::pass_description_t pass = {};
            pass.color_targets[0].clear = color(0.07f, 0.06f, 0.09f);
            pass.depth.texture = graphics::swapchain_depth(commands);
            pass.label = "scene";
            graphics::begin_pass(commands, pass);
            graphics::apply_pipeline(commands, pipeline);
            graphics::bindings_t bindings = {};
            bindings.vertex_buffers[0] = vertex_buffer;
            bindings.index_buffer = index_buffer;
            graphics::apply_bindings(commands, bindings);
            for (uint32_t index = 0; index < (uint32_t)SCENE_CUBES; index++)
            {
                float32_t fraction = (float32_t)index / SCENE_CUBES;
                float32_t radius = 2.5f + 3.5f * fraction;
                float32_t spin = angle * (0.4f + fraction);
                matrix4_t model = matrix4_translate({cosf(fraction * 6.283f + angle * 0.2f) * radius, sinf(fraction * 12.0f + angle * 0.3f) * 1.6f,
                                                     sinf(fraction * 6.283f + angle * 0.2f) * radius}) *
                                  matrix4_rotate_y(spin) * matrix4_rotate_x(spin * 0.6f);
                scene_shader::uniforms uniforms = {projection * view * model, {0.8f + 0.4f * fraction, 0.8f, 1.0f - 0.3f * fraction, 1.0f}};
                graphics::apply_uniforms(commands, graphics::shader_stage_t::vertex, scene_shader::uniforms_SLOT, &uniforms, sizeof(uniforms));
                graphics::draw_indexed(commands, 0, PYCO_COUNT_OF(CUBE_INDICES));
            }
            graphics::end_pass(commands);
            // **The interface, over the game, in the game's own frame.** Not literally inside
            // the pass above - the ui's pipeline has no depth target and one sample - but
            // against the backbuffer this window resolves to, which is the rule the core
            // states.
            ui::render(panel, commands);
            if (take_screenshot)
            {
                graphics::screenshot(gpu, screenshot_path);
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
            ui::screenshot(panel, screenshot_path);
        }
        ui::present(panel, color(0.07f, 0.06f, 0.09f));
    }
    if (screenshot_path && application::frame_index() > screenshot_frame)
    {
        application::request_quit();
    }
    if (close_after && application::frame_index() >= close_after)
    {
        application::request_quit();
    }
    // The settings row, said to the library where it moved: one `set_pacing` of the background row.
    if (game.background != loop->said_background)
    {
        application::set_pacing(application::activity_t::background, _background_row(game.background));
        loop->said_background = game.background;
    }
    // The display is kept awake on the pages that are play and let sleep on the rest, said where
    // the page moves between the two and on the first frame: a scripted run asks for nothing.
    bool played = _page_is_play(game.page);
    if (!loop->scripted && (!loop->played_known || played != loop->played_said))
    {
        application::keep_display_awake(played);
        loop->played_said = played;
        loop->played_known = true;
    }
}

int main(int argument_count, char **arguments)
{
    bool software = false;
    bool inspect = false;
    bool selftest = false;
    bool track_memory = false;
    bool stage_quit = false;
    bool stage_carry = false;
    const char *screenshot_path = nullptr;
    const char *theme_path = nullptr;
    uint64_t screenshot_frame = 8;
    uint32_t close_after = 0;
    int32_t width = 1100;
    int32_t height = 700;
    uint32_t page = 0;
    float32_t scale = 0.0f; // --scale: 0 = the window's own, which is what a display scale is
    float32_t health = 0.72f;
    float64_t pinned_time = 0.0;
    for (int index = 1; index < argument_count; index++)
    {
        const char *argument = arguments[index];
        if (strcmp(argument, "--software") == 0)
        {
            software = true;
        }
        else if (strcmp(argument, "--inspect") == 0)
        {
            inspect = true;
        }
        else if (strcmp(argument, "--pad-selftest") == 0)
        {
            selftest = true;
        }
        else if (strcmp(argument, "--track-memory") == 0)
        {
            track_memory = true;
        }
        else if (strcmp(argument, "--page") == 0 && index + 1 < argument_count)
        {
            // The flag says what the key says: 1 to 9 are the nine pages and 0 is the tenth, the
            // crafting screen - a flag that clamped 0 to the HUD disagreed with the keyboard.
            int32_t asked = atoi(arguments[++index]);
            page = asked == 0 ? PAGE_COUNT - 1 : (uint32_t)clamp(asked - 1, 0, (int32_t)PAGE_COUNT - 1);
        }
        else if (strcmp(argument, "--scale") == 0 && index + 1 < argument_count)
        {
            // The **display** scale the context is created at, which is what page 9 steps by hand:
            // a headless run has no `[` to press, and the whole point is that the window re-solves.
            scale = (float32_t)atof(arguments[++index]);
        }
        else if (strcmp(argument, "--screenshot") == 0 && index + 1 < argument_count)
        {
            screenshot_path = arguments[++index];
        }
        else if (strcmp(argument, "--theme") == 0 && index + 1 < argument_count)
        {
            theme_path = arguments[++index];
        }
        else if (strcmp(argument, "--frames") == 0 && index + 1 < argument_count)
        {
            screenshot_frame = (uint64_t)atoi(arguments[++index]);
        }
        else if (strcmp(argument, "--close-after") == 0 && index + 1 < argument_count)
        {
            close_after = (uint32_t)atoi(arguments[++index]);
        }
        else if (strcmp(argument, "--width") == 0 && index + 1 < argument_count)
        {
            width = atoi(arguments[++index]);
        }
        else if (strcmp(argument, "--height") == 0 && index + 1 < argument_count)
        {
            height = atoi(arguments[++index]);
        }
        else if (strcmp(argument, "--health") == 0 && index + 1 < argument_count)
        {
            health = (float32_t)atof(arguments[++index]);
        }
        else if (strcmp(argument, "--time") == 0 && index + 1 < argument_count)
        {
            pinned_time = atof(arguments[++index]);
        }
        else if (strcmp(argument, "--open") == 0 && index + 1 < argument_count)
        {
            stage_quit = strcmp(arguments[++index], "quit") == 0;
            page = 4; // the dialog belongs to the settings page
        }
        else if (strcmp(argument, "--carry") == 0)
        {
            stage_carry = true;
            page = PAGE_COUNT - 1; // a carry belongs to the crafting screen
        }
    }

    allocator_t *allocator = nullptr;
    tracking_allocator_t tracking = {};
    allocator_t tracked = {};
    if (track_memory)
    {
        tracking_init(&tracking);
        tracking_set_scope(&tracking, "game_ui");
        tracked = tracking_allocator(&tracking);
        allocator = &tracked;
    }
    allocator_t *art = allocator ? allocator : allocator_default();

    if (selftest)
    {
        // **A headless pad check needs this and a game must never set it.** SDL drops joystick and
        // gamepad events while the application is not focused, and a hidden window is never
        // focused - so without the hint the virtual pad below is attached, opened and silent.
        // `pyco-base-tests` does not need it because its gamepad case runs with no window at
        // all; this example has one, because the half after the pad is a real menu.
        SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");
    }
    if (!application::init({.allocator = allocator}))
    {
        log_error("%s", error());
        return 1;
    }
    application::window_t window = application::make_window({.title = "pyco base - game_ui", .width = width, .height = height, .hidden = selftest});
    if (!application::is_valid(window))
    {
        log_error("%s", error());
        return 1;
    }

#if defined(PYCO_NO_GRAPHICS)
    PYCO_UNUSED(software); // the software backend is the only one in this build
#else
    graphics::context_t gpu = {};
    graphics::shader_t shader = {};
    graphics::pipeline_t pipeline = {};
    graphics::buffer_t vertex_buffer = {};
    graphics::buffer_t index_buffer = {};
    if (!software && !selftest)
    {
        gpu = graphics::create({.debug = true, .allocator = allocator});
        // A depth buffer and 4x MSAA, because this is a *game's* window: the interface is drawn
        // over the scene afterwards, against the resolved texture, which is what the core's own
        // rule says to do with a multisample window.
        if (!graphics::is_valid(gpu) || !graphics::claim(gpu, window, {.depth_format = graphics::texture_format_t::depth32f, .sample_count = 4}))
        {
            log_error("%s", error());
            return 1;
        }
        shader = graphics::make_shader(gpu, scene_shader::description());
        graphics::pipeline_description_t description = {};
        description.shader = shader;
        description.vertex_buffers[0].pitch = sizeof(vertex_t);
        description.vertex_attributes[0] = {0, 0, graphics::vertex_format_t::float3, offsetof(vertex_t, x)};
        description.vertex_attributes[1] = {1, 0, graphics::vertex_format_t::float3, offsetof(vertex_t, r)};
        description.depth_test = true;
        description.depth_write = true;
        description.sample_count = 4;
        pipeline = graphics::make_pipeline(gpu, description);
        vertex_buffer = graphics::make_buffer(gpu, {.usage = graphics::BUFFER_USAGE_VERTEX, .data = CUBE_VERTICES, .data_size = sizeof(CUBE_VERTICES)});
        index_buffer = graphics::make_buffer(gpu, {.usage = graphics::BUFFER_USAGE_INDEX, .data = CUBE_INDICES, .data_size = sizeof(CUBE_INDICES)});
    }
    else
    {
        software = true;
    }
#endif

#if defined(PYCO_NO_GRAPHICS)
    ui::context_t panel = ui::create({.allocator = allocator, .window = window, .scale = scale, .gamepad_navigation = true});
#else
    ui::context_t panel = ui::create({.allocator = allocator, .graphics = gpu, .window = window, .scale = scale, .gamepad_navigation = true});
#endif
    if (!ui::is_valid(panel))
    {
        log_error("%s", error());
        return 1;
    }
    ui::show_inspector(panel, inspect);
    if (pinned_time > 0.0)
    {
        // **`--time` pins the game's own clock, and turns the family's off.** An example cannot
        // pin the *core's* clock: `_set_time` is private, deliberately, because "a golden image
        // must never read the clock" is a runner's concern and not an app's - so the reproducible
        // thing an app can do is drive its own values to where they are at that second and settle
        // everything the library animates. A scale of 0 is not a fast animation, it is the code
        // with no motion in it, so what the picture then shows is exactly the values below. What
        // it cannot show is the ghost or the counter *mid-flight*, which only `game_page` pins.
        ui::set_motion_scale(panel, 0.0f);
    }

    assets_t assets = {};
    _load_assets(&assets, art);
    _register_assets(panel, &assets);
#if !defined(PYCO_NO_GRAPHICS)
    if (ui::backend(panel) == ui::backend_t::gpu)
    {
        _register_textures(panel, &assets, gpu);
    }
#endif

    game_t game = {};
    game.health = health;
    game.health_wanted = health;
    game.stamina = 0.64f;
    // The satchel's starting contents and an empty bench: **one pile a kind** - enough of each
    // ingredient for a recipe to be made twice, so the counts visibly move - a torch already
    // made, which the bench will not take back, and three empty slots to put things down on.
    static const uint32_t STARTING[5] = {0, 1, 2, 3, 4};
    static const uint32_t STARTING_COUNT[5] = {4, 3, 4, 3, 1};
    for (uint32_t slot = 0; slot < PYCO_COUNT_OF(STARTING); slot++)
    {
        game.bag[slot] = STARTING[slot];
        game.bag_count[slot] = STARTING_COUNT[slot];
    }
    for (uint32_t cell = 0; cell < 9; cell++)
    {
        game.bench[cell] = -1;
    }
    game.refused_kind = -1;
    game.score = 1250; // a score already on the board, so the counter has somewhere to count from
    game.gold = 480;
    game.gold_wanted = 480;
    game.sound = true;
    game.subtitles = true;
    game.volume = 72.0f;
    game.music = 45.0f;
    game.brightness = 60.0f;
    game.page = page;
    game.pinned_time = pinned_time;

    static loop_t loop = {};
    loop.game = &game;
    loop.assets = &assets;
    loop.window = window;
    loop.panel = panel;
#if !defined(PYCO_NO_GRAPHICS)
    loop.gpu = gpu;
    loop.pipeline = pipeline;
    loop.vertex_buffer = vertex_buffer;
    loop.index_buffer = index_buffer;
#endif
    loop.selftest = selftest;
    loop.stage_quit = stage_quit;
    loop.stage_carry = stage_carry;
    loop.theme_path = theme_path;
    loop.screenshot_path = screenshot_path;
    loop.screenshot_frame = screenshot_frame;
    loop.close_after = close_after;
    loop.scripted = selftest || screenshot_path || close_after || pinned_time > 0.0;
    loop.skinned_for = PAGE_COUNT;
    selftest_t &test = loop.test;
    int32_t result = 0;

    if (selftest)
    {
        // The half keys cannot reach: a **virtual pad**, the same one pyco-base-tests attaches.
        // The ui will not take it - a hidden window has no keyboard focus, and the context that
        // takes a pad is the one that does - so what this checks is everything up to that rule.
        SDL_VirtualJoystickDesc description = {};
        SDL_INIT_INTERFACE(&description);
        description.type = SDL_JOYSTICK_TYPE_GAMEPAD;
        description.naxes = SDL_GAMEPAD_AXIS_COUNT;
        description.nbuttons = SDL_GAMEPAD_BUTTON_TOUCHPAD + 1;
        // The masks are what make the axes and buttons **exist**: without them the pad reports a
        // shape with nothing on it and every press is dropped before pyco base ever sees it.
        description.axis_mask = (Uint32)((1u << SDL_GAMEPAD_AXIS_LEFTX) | (1u << SDL_GAMEPAD_AXIS_LEFTY));
        description.button_mask = (Uint32)((1u << SDL_GAMEPAD_BUTTON_SOUTH) | (1u << SDL_GAMEPAD_BUTTON_EAST) | (1u << SDL_GAMEPAD_BUTTON_DPAD_DOWN));
        description.name = "game_ui virtual pad";
        SDL_JoystickID virtual_pad = SDL_AttachVirtualJoystick(&description);
        _check(&test, virtual_pad != 0, "the virtual pad could not be attached");
        application::poll(); // the add arrives as an event and pyco base opens the pad itself
        _check(&test, application::gamepad_count() > 0, "pyco base did not open the pad the OS reported");
        SDL_Joystick *joystick = SDL_OpenJoystick(virtual_pad);
        if (joystick)
        {
            SDL_SetJoystickVirtualButton(joystick, SDL_GAMEPAD_BUTTON_SOUTH, true);
            application::poll();
            _check(&test, application::gamepad_button_pressed(application::gamepad_at(0), application::gamepad_button_t::south), "south on a real pad did not reach application");
            SDL_SetJoystickVirtualButton(joystick, SDL_GAMEPAD_BUTTON_SOUTH, false);
            application::poll();
            SDL_CloseJoystick(joystick);
        }
        // ... and the rule itself, stated rather than assumed: this window has no keyboard focus,
        // so the ui refuses the pad and the menus below are walked with the keys it maps to.
        _check(&test, !application::has_focus(window), "a hidden window has the keyboard focus, so the window rule cannot be what refuses the pad");
        if (joystick)
        {
            SDL_DetachVirtualJoystick(virtual_pad);
            application::poll();
        }
        game.page = 1; // the adventure menu: three rows and a cursor, which is what the keys walk
    }

    // The game runs at the display's rate in front and at the settings' row behind another window,
    // which says nothing until a person picks another: the library's own is the row left as `{}`.
    // A screenshot or the selftest says no pacing of its own either (decision 9).
    application::run(_frame, &loop);

    if (selftest)
    {
        printf("game_ui selftest: %u check(s), %u failure(s)\n", test.checks, test.failures);
        result = test.failures ? 1 : 0;
    }

    ui::destroy(panel);
    _free_assets(&assets);
#if !defined(PYCO_NO_GRAPHICS)
    if (graphics::is_valid(gpu))
    {
        graphics::destroy(gpu, pipeline);
        graphics::destroy(gpu, shader);
        graphics::destroy(gpu, index_buffer);
        graphics::destroy(gpu, vertex_buffer);
        if (graphics::is_valid(gpu, assets.adventure_texture))
        {
            graphics::destroy(gpu, assets.adventure_texture);
        }
        for (uint32_t index = 0; index < BORDER_TILES; index++)
        {
            if (graphics::is_valid(gpu, assets.border_texture[index]))
            {
                graphics::destroy(gpu, assets.border_texture[index]);
            }
        }
        graphics::destroy(gpu);
    }
#endif
    application::destroy(window);
    application::shutdown();
    if (track_memory)
    {
        tracking_stats_t stats = tracking_stats(&tracking);
        log_info("game_ui: %llu live block(s), %llu byte(s); peak %llu", (unsigned long long)stats.live_count, (unsigned long long)stats.live_bytes,
                 (unsigned long long)stats.peak_bytes);
        result = (!tracking_check(&tracking) || stats.live_count != 0) ? 1 : result;
        tracking_free(&tracking);
    }
    return result;
}
