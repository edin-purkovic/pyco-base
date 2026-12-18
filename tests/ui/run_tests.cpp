// pyco-ui-tests - the golden-image runner. A case declares a tree on a headless context of a fixed size and
// scale; the runner renders it through the software backend and, when a graphics device
// exists, through the gpu backend into an offscreen target, reads both back and compares
// each to tests/ui/golden/<platform>/<case>.<backend>.png with a per-channel tolerance and a
// maximum count of differing pixels (gpu output differs between drivers, so each platform
// keeps its own set). A failing case writes the actual picture and a diff next to the golden.
//
//   pyco-ui-tests               run
//   pyco-ui-tests --update      rewrite the golden files from the current output
//   pyco-ui-tests --software    the software backend only (what the nographics build runs)
//   pyco-ui-tests --gpu         the gpu backend only
//   pyco-ui-tests --zoom        the zoom's property as well: every page it can
//                                  ask wrapped in a zoom against its reference - most of a run's time
//   pyco-ui-tests --page <name> one page, by its golden name - or by the name before a scale
//                                  suffix, so `game_scale_page` is all three - and with --update
//                                  that page is recorded and no other golden is touched
//   pyco-ui-tests --golden <directory>
//                               goldens read, recorded (--update) and a failing picture written in
//                                  <directory>, not the tree's (one step's pictures against
//                                  the step's before)
//   pyco-ui-tests --tolerance <n>
//                               every comparison held to <n> a channel and no differing pixel, in
//                                  place of each page's own tolerance and fraction
//   pyco-ui-tests --draw-time <repeats>
//                               the gpu half also times each page's draw: the uploaded frame
//                                  drawn <repeats> times into a target of its own, submitted, read back;
//                                  a page's figure is (the wait at <repeats> less the wait at 1) over
//                                  (<repeats> - 1). Run alone: it is a time

#include "pyco_base.h"
#include "../../pyco_base/src/internal.h"      // _begin_floating (a floating root outside the layers), _scroll_kind, _scroll_state_t
#include "../../pyco_base/src/ui/internal.h"   // the double: a frame's finished buffer and what the frame before left asked
#include "../../pyco_base/src/builtin_icons.h" // the text page's icons through add_icon
#include "diagram_symbols_icons.h"             // the diagram looks' own symbols and port marks, baked from tests/ui/assets/symbols
#include <stdio.h>
#include <stdlib.h> // strtoul
#include <string.h>
#include <math.h>
#include "../peak_memory.h"        // the line at exit with the run's peak memory, and the pages that raised it
#include "../refusing_allocator.h" // an allocator that refuses on cue: the gpu side's refused rooms

using namespace pyco;
namespace text = pyco::text;

#if defined(__APPLE__)
#define PYCO_UI_TESTS_PLATFORM "macos"
#elif defined(_WIN32)
#define PYCO_UI_TESTS_PLATFORM "windows"
#else
#define PYCO_UI_TESTS_PLATFORM "linux"
#endif

constexpr float32_t PAGE_WIDTH = 640.0f;
constexpr float32_t PAGE_HEIGHT = 480.0f;
constexpr uint32_t SOFTWARE_TOLERANCE = 0; // the CPU rasteriser is deterministic
// The gradient page's per-pixel read-back against gradient_evaluate: the software rasteriser calls
// that very function at the pixel centre, so it is off by the one rounding of the composite; the gpu
// walks the run in float32 in the shader, with fast math and a cube root through pow.
constexpr uint32_t GRADIENT_SOFTWARE_TOLERANCE = 1;
// The sampling page's linear reads: the software sampler weighs its taps in float32 and rounds the
// composite once; the gpu's filter weighs them at its own sub-texel precision. A nearest read is
// held to nothing on either - it is a texel, or it is wrong.
constexpr uint32_t SAMPLING_SOFTWARE_TOLERANCE = 1;
#if !defined(PYCO_NO_GRAPHICS)
constexpr uint32_t GPU_TOLERANCE = 3; // per channel, 0..255: rounding differs between drivers
constexpr float32_t GPU_DIFFERING_FRACTION = 0.002f;
constexpr uint32_t GRADIENT_GPU_TOLERANCE = 3;
constexpr uint32_t SAMPLING_GPU_TOLERANCE = 3;
#endif

struct runner_t
{
    bool update;
    bool software;
    bool gpu;
    bool zoom;        // --zoom: the zoom's property, which takes most of a run's time; its zoom of 1 runs always
    const char *page; // --page: null runs every page
    uint32_t passed;
    uint32_t failed;
    char golden_directory[filesystem::MAXIMUM_PATH];
    const char *golden;    // --golden: the directory in place of the tree's
    bool tolerance_set;    // --tolerance
    uint32_t tolerance;    // ... its <n>
    uint32_t draw_repeats; // --draw-time: 0 times nothing
    // the gpu half's weighing and draw time, summed over the pages it ran
    uint32_t weighed_pages;
    uint64_t records;
    uint64_t culled;
    uint64_t shaded_pixels;
    uint64_t clipped_pixels;
    uint64_t uploaded_bytes;
    float64_t draw_seconds;
    uint32_t timed_pages;
    // the verdicts the judge checked, at how many pixel centres, and the pages where one failed
    uint64_t judged_contained;
    uint64_t judged_dropped;
    uint64_t judged_centres;
    uint32_t judged_failures;
};

static void _fail(runner_t *runner, const char *name, const char *message)
{
    printf("FAIL %s: %s\n", name, message);
    runner->failed++;
}

// ---- the invariant, asked by a double -------------------------------------
// > Where a context said, after a frame, that it needs none before T, a frame run before T with
// > no input for it is that frame again: the same emitted buffer, byte for byte.
// The runner owns its pages' declarations, so it can run a frame twice: once a page has run its
// frames, and where its context then says it needs none, the page is declared **once more** -
// nothing queued for it, the clock a frame's time on - and that frame's finished buffer is
// compared with the one before it, table by table. Nothing is added to a page: a page that
// passes is drawn from the double's buffer, which is the one its golden was recorded from, byte
// for byte. A page whose context still asks for a frame after its last one is not at rest and
// is not asked - counted, and the rest run of the pages is where "reaches rest" is asked of
// each. And where the text atlas was repacked between the two frames the place of a glyph in
// its page has moved under the same picture: that pair is passed over, and counted.
struct frame_double_t
{
    uint32_t asked;     // pages at rest after their last frame: doubled, and compared
    uint32_t unrested;  // pages whose context still asked for a frame: not asked
    uint32_t repacked;  // pairs passed over for an atlas repack between them
    uint32_t differing; // pairs that differed: each a failure, said where it was found
    bool wanted;        // this page's double is to be compared
    uint32_t repacks;   // the atlas's count as the double began
    char found[512];    // the first difference of this page's pair, for the caller that knows its name
};
static frame_double_t g_double;

// Whether the context is at rest as the page's last frame left it - it asked for nothing, or
// for nothing before the double's own time - and, if so, the double made ready: nothing in its
// queue, and its clock a frame's time on. A frame's worth of what the last frame staged is for
// a frame that never comes, and would be the double's input.
static bool _double_begin(ui::context_t context, float64_t frame_seconds)
{
    ui::_context_t *state = ui::_context(context);
    const ui::_frame_request_t *asked = ui::_frame_asked(context);
    g_double.wanted = false;
    g_double.found[0] = 0;
    if (asked->asked && asked->by <= state->time + frame_seconds)
    {
        g_double.unrested++;
        return false;
    }
    list_clear(&state->events);
    list_clear(&state->event_text);
    ui::_set_time(context, state->time + frame_seconds);
    g_double.wanted = true;
    g_double.repacks = text::_repack_count(ui::text_context(context));
    return true;
}

template <typename T>
static bool _double_table(const char *table, const T *first, uint32_t first_count, const T *second, uint32_t second_count)
{
    if (first_count != second_count)
    {
        snprintf(g_double.found, sizeof(g_double.found), "%u %s in the frame and %u in its double", first_count, table, second_count);
        return false;
    }
    for (uint32_t index = 0; index < first_count; index++)
    {
        if (memcmp(&first[index], &second[index], sizeof(T)) != 0)
        {
            snprintf(g_double.found, sizeof(g_double.found), "%s %u of %u is not the one before's", table, index, first_count);
            return false;
        }
    }
    return true;
}

// The double has ended: its buffer against the frame before's. The four tables are plain data,
// zeroed before they are written, and compare as bytes; an image slot holds a texture's handle
// and a surface's address - the app's, or the context's own, never the frame's - and compares
// field by field.
static void _double_end(ui::context_t context)
{
    if (!g_double.wanted)
    {
        return;
    }
    g_double.wanted = false;
    ui::_context_t *state = ui::_context(context);
    if (text::_repack_count(ui::text_context(context)) != g_double.repacks)
    {
        g_double.repacked++;
        return;
    }
    const ui::_frame_t *doubled = &state->frames[state->frame & 1];
    const ui::_frame_t *before = &state->frames[(state->frame + 1) & 1];
    g_double.asked++;
    bool same = _double_table("primitive(s)", before->primitives, before->primitive_count, doubled->primitives, doubled->primitive_count) &&
                _double_table("clip(s)", before->clips, before->clip_count, doubled->clips, doubled->clip_count) &&
                _double_table("transform(s)", before->transforms, before->transform_count, doubled->transforms, doubled->transform_count) &&
                _double_table("gradient record(s)", before->gradients, before->gradient_count, doubled->gradients, doubled->gradient_count);
    if (same && before->image_count != doubled->image_count)
    {
        snprintf(g_double.found, sizeof(g_double.found), "%u image slot(s) in the frame and %u in its double", before->image_count, doubled->image_count);
        same = false;
    }
    for (uint32_t index = 0; same && index < before->image_count; index++)
    {
#if !defined(PYCO_NO_GRAPHICS)
        bool one_texture = before->images[index].texture.handle.value == doubled->images[index].texture.handle.value;
#else
        bool one_texture = true;
#endif
        if (!one_texture || before->images[index].surface != doubled->images[index].surface)
        {
            snprintf(g_double.found, sizeof(g_double.found), "image slot %u of %u is not the one before's", index, before->image_count);
            same = false;
        }
    }
    if (!same)
    {
        g_double.differing++;
        size_t length = strlen(g_double.found);
        snprintf(g_double.found + length, sizeof(g_double.found) - length, " (frame %u at %.4f s, its double at %.4f s, the context having said it needed none)", before->number, state->previous_time - 1.0 / 60.0, state->time);
    }
}

// ---- the page's image sources -------------------------------------------------------------
// Drawn in code, so the page needs no files: a picture (a hue ramp with a transparent corner)
// and an atlas holding a nine-slice panel whose edges carry dots (stretched and tiled edges
// look different) and a 16 x 16 stripe tile.

struct assets_t
{
    shapes::surface_t picture;
    shapes::surface_t atlas;
    shapes::surface_t texels; // SAMPLING_TEXELS a side, every texel a color of its own
    shapes::surface_t canvas; // the canvas page's image, CANVAS_IMAGE_WIDTH x CANVAS_IMAGE_HEIGHT with a hole in its alpha
    // The game family's skin: a sheet document and the vendored Kenney image
    // it names. A subset is a subset of the *names* - a sheet is a name to a region - so nothing
    // is packed or copied and the pages need no image of their own.
    ui::sheet_t sheet;
    shapes::surface_t sheet_image;
    bool sheet_ready;
    // the color fonts of tests/fonts - the Noto Color Emoji subset (CBDT) and Bungee Color (COLR v0) -
    // read once; each run's text context loads its faces from these bytes
    void *emoji_bytes;
    size_t emoji_size;
    void *bungee_bytes;
    size_t bungee_size;
    void *japanese_bytes; // the Noto Sans JP subset, behind JetBrains Mono on the editor's grid page
    size_t japanese_size;
#if !defined(PYCO_NO_GRAPHICS)
    graphics::texture_t picture_texture;
    graphics::texture_t atlas_texture;
    graphics::texture_t sheet_texture;
    graphics::texture_t texels_texture;
    graphics::texture_t canvas_texture;
#endif
};

static void _set_pixel(shapes::surface_t *surface, uint32_t x, uint32_t y, uint8_t red, uint8_t green, uint8_t blue, uint8_t alpha)
{
    uint8_t *pixel = surface->pixels + ((size_t)y * surface->width + x) * 4;
    pixel[0] = red;
    pixel[1] = green;
    pixel[2] = blue;
    pixel[3] = alpha;
}

// The sampling page's image: five texels a side, each a color of its own, far enough from its
// neighbours that a blend is never mistaken for a texel. One function, so the page's read-back asks
// for exactly what was uploaded.
constexpr uint32_t SAMPLING_TEXELS = 5;

static void _sampling_texel(uint32_t column, uint32_t row, uint8_t out[3])
{
    out[0] = (uint8_t)(30 + 50 * column);
    out[1] = (uint8_t)(30 + 50 * row);
    out[2] = (uint8_t)(60 + 35 * ((column * 2 + row) % SAMPLING_TEXELS));
}

// The canvas page's image: every pixel a color of its own - red climbs by three a column and blue
// moves by seven, so the column a pixel was drawn from is readable off it - over a hole in the alpha
// with a half-transparent ring round it, which is what the checkerboard under an image is for.
constexpr uint32_t CANVAS_IMAGE_WIDTH = 64;
constexpr uint32_t CANVAS_IMAGE_HEIGHT = 48;
constexpr float32_t CANVAS_HOLE_X = 46.0f, CANVAS_HOLE_Y = 30.0f; // the hole's centre, image pixels
constexpr float32_t CANVAS_HOLE_RADIUS = 6.0f, CANVAS_RING_RADIUS = 8.5f;

static void _canvas_texel(uint32_t x, uint32_t y, uint8_t out[4])
{
    out[0] = (uint8_t)(30 + 3 * x);
    out[1] = (uint8_t)(40 + 4 * y);
    out[2] = (uint8_t)(30 + (x * 7 + y * 13) % 200);
    float32_t dx = (float32_t)x + 0.5f - CANVAS_HOLE_X;
    float32_t dy = (float32_t)y + 0.5f - CANVAS_HOLE_Y;
    float32_t distance = sqrtf(dx * dx + dy * dy);
    out[3] = distance < CANVAS_HOLE_RADIUS ? 0 : (distance < CANVAS_RING_RADIUS ? 128 : 255);
}

static void _make_assets(assets_t *assets, allocator_t *allocator)
{
    shapes::surface_init(&assets->canvas, allocator, CANVAS_IMAGE_WIDTH, CANVAS_IMAGE_HEIGHT);
    for (uint32_t y = 0; y < CANVAS_IMAGE_HEIGHT; y++)
    {
        for (uint32_t x = 0; x < CANVAS_IMAGE_WIDTH; x++)
        {
            uint8_t texel[4];
            _canvas_texel(x, y, texel);
            _set_pixel(&assets->canvas, x, y, texel[0], texel[1], texel[2], texel[3]);
        }
    }
    shapes::surface_init(&assets->texels, allocator, SAMPLING_TEXELS, SAMPLING_TEXELS);
    for (uint32_t row = 0; row < SAMPLING_TEXELS; row++)
    {
        for (uint32_t column = 0; column < SAMPLING_TEXELS; column++)
        {
            uint8_t texel[3];
            _sampling_texel(column, row, texel);
            _set_pixel(&assets->texels, column, row, texel[0], texel[1], texel[2], 255);
        }
    }
    shapes::surface_init(&assets->picture, allocator, 32, 32);
    for (uint32_t y = 0; y < 32; y++)
    {
        for (uint32_t x = 0; x < 32; x++)
        {
            float32_t hue = (float32_t)x / 32.0f * 6.0f;
            float32_t red = clamp(fabsf(hue - 3.0f) - 1.0f, 0.0f, 1.0f);
            float32_t green = clamp(2.0f - fabsf(hue - 2.0f), 0.0f, 1.0f);
            float32_t blue = clamp(2.0f - fabsf(hue - 4.0f), 0.0f, 1.0f);
            float32_t shade = 0.5f + 0.5f * (float32_t)y / 31.0f;
            bool transparent = x >= 20 && y >= 20;
            _set_pixel(&assets->picture, x, y, (uint8_t)(red * shade * 255.0f), (uint8_t)(green * shade * 255.0f), (uint8_t)(blue * shade * 255.0f), transparent ? 0 : 255);
        }
    }
    shapes::surface_init(&assets->atlas, allocator, 64, 24);
    for (uint32_t y = 0; y < 24; y++)
    {
        for (uint32_t x = 0; x < 48; x++)
        {
            uint32_t edge = minimum(minimum(x, 47 - x), minimum(y, 23 - y));
            bool corner = (x < 8 || x >= 40) && (y < 8 || y >= 16);
            bool dot = !corner && edge >= 2 && edge < 6 && ((x / 4 + y / 4) % 2 == 0) && (x < 8 || x >= 40 || y < 8 || y >= 16);
            if (edge < 2)
            {
                _set_pixel(&assets->atlas, x, y, 40, 40, 60, 255); // the frame
            }
            else if (corner)
            {
                _set_pixel(&assets->atlas, x, y, edge < 4 ? 220 : 160, edge < 4 ? 120 : 80, 60, 255); // a corner bracket
            }
            else if (dot)
            {
                _set_pixel(&assets->atlas, x, y, 250, 250, 250, 255);
            }
            else
            {
                _set_pixel(&assets->atlas, x, y, 90, 130, 170, 255);
            }
        }
        for (uint32_t x = 48; x < 64; x++)
        {
            bool stripe = ((x - 48 + y) / 4) % 2 == 0;
            _set_pixel(&assets->atlas, x, y, stripe ? 230 : 60, stripe ? 200 : 70, stripe ? 90 : 90, 255);
        }
    }
}

static void _load_sheet(assets_t *assets, allocator_t *allocator)
{
    if (!ui::sheet_load(PYCO_UI_TESTS_DIR "/assets/game.pdoc", &assets->sheet, allocator))
    {
        printf("pyco-ui-tests: the game sheet could not be loaded: %s\n", error());
        return;
    }
    image_t image = {};
    if (!assets->sheet.image_path || !image_load(&image, allocator, assets->sheet.image_path))
    {
        printf("pyco-ui-tests: the game sheet's image could not be read: %s\n", error());
        ui::sheet_free(&assets->sheet);
        return;
    }
    if (shapes::surface_init(&assets->sheet_image, allocator, image.width, image.height))
    {
        memcpy(assets->sheet_image.pixels, image.pixels, (size_t)image.width * image.height * 4);
        assets->sheet_ready = true;
    }
    image_free(&image);
}

static void _free_assets(assets_t *assets)
{
    shapes::surface_free(&assets->picture);
    shapes::surface_free(&assets->atlas);
    shapes::surface_free(&assets->texels);
    shapes::surface_free(&assets->canvas);
    shapes::surface_free(&assets->sheet_image);
    ui::sheet_free(&assets->sheet);
}

static void _load_color_fonts(assets_t *assets, allocator_t *allocator)
{
    if (!filesystem::read(allocator, PYCO_UI_TESTS_DIR "/../fonts/NotoColorEmoji-Subset.ttf", &assets->emoji_bytes, &assets->emoji_size) || !filesystem::read(allocator, PYCO_UI_TESTS_DIR "/../fonts/BungeeColor-Subset.ttf", &assets->bungee_bytes, &assets->bungee_size) ||
        !filesystem::read(allocator, PYCO_UI_TESTS_DIR "/../fonts/NotoSansJP-Subset.otf", &assets->japanese_bytes, &assets->japanese_size))
    {
        printf("pyco-ui-tests: the color test fonts could not be read: %s\n", error());
    }
}

static void _free_color_fonts(assets_t *assets, allocator_t *allocator)
{
    free(allocator, assets->emoji_bytes, assets->emoji_size);
    free(allocator, assets->bungee_bytes, assets->bungee_size);
    free(allocator, assets->japanese_bytes, assets->japanese_size);
}

// ---- the render page -----------------------------------------------------------------------

// One case per page. The name is the golden file's.
enum class page_kind_t : uint32_t
{
    render = 0,        // rects, images, strokes, clips, paths, layers, the overlay
    text,              // the faces, wrapping, truncation, decorations, icons
    interaction,       // the layers in their order, the modal dimmer, the focus ring
    inspector,         // the inspector over a small tree, an element picked
    components,        // the controls in every state
    fields,            // the field frame, its decorations and its states
    text_areas,        // the same frame with rows, scrolled, wrapped, grown and holding the keyboard
    numbers,           // the numbers - a scrub, a run of them, a track with one handle and with two
    menus,             // an open menu, an open dropdown list, and a dropdown by the five states
    pickers,           // the combo field with its list filtered, and the color picker whole
    dates,             // the segment runs, a calendar in its four views, and a range picked across two months
    tooltips,          // a tooltip under its anchor, one flipped above, and the open-ended form
    dialogs,           // a modal over a dimmed page, its title, its copy and its button row with the ring on the primary action
    chrome,            // the four strips around a body, both toolbar variants, and a command set folded into its overflow
    panes,             // a split beside a split, a proportional three-way, and a sash under the pointer
    tree,              // the rows and their guides, a range taken with the keyboard, a filtered tree, and a rename in place
    table,             // the header with its sort mark, the stripes, a selection, and a column held at its floor
    properties,        // the two columns and their divider, a modified row, a shut group, and the revert under a forced hover
    dock,              // a workspace of panels - the tabs, their silhouettes, the dividers, and a bar folded into its overflow
    dock_detail,       // a tab's second text, dimmer after its label, on the selected tab and on another, and giving way first in a tab at its widest
    editor,            // a .psl document in color - the gutter with its marks, a folded block, a selection and three carets - beside a wrapped, a read-only and a disabled one
    editor_layers,     // what a language provider opens over it - the completion list, a hover tooltip, a signature tooltip
    editor_sections,   // rows between the lines that the app owns - a peek with a whole view in it, a deleted hunk above its line, and a pane with buttons
    editor_minimap,    // the strip down the far edge - a short file whole on it, and a long one with the window slid
    editor_remote,     // others' carets with their name tags - one on the first visible row, its tag inside it, one with a selection, its tag half above, one slid left at the right edge
    markup,            // a markdown text colored by a provider's syntax layer, markup's seven kinds and its marks, under the dark preset
    markup_light,      // ... the same under the light preset: the colors are what the eye judges, in both
    editor_grid,       // the editor on JetBrains Mono's cells - CJK, emoji, a flag, a family, ☺︎ and ☺️, Ambiguous and Fullwidth - each row's bar in one column, guides and the strip beside
    editor_lines,      // an app's range styles drawn with the text - a straight, a wavy and a dotted underline, a strike-through, and an underline and a strike on one run
    charts,            // the frame and its marks - axes, a calendar ladder, a legend, and eleven marks on one page
    charts_scale,      // a few chart panels at a scale of 2: a chart measures in its element's own points and a solved rectangle is pixels, which agree only at 1 - so every other page could not see a chart laid out at twice its size and clipped to a quarter
    charts3,           // in space - a surface from two azimuths, a point cloud and a bar field. A still picture is the
                       // only check for the drawing order, and the second azimuth is the half that catches a quadrant getting it wrong
    grid,              // the sheet whole, which is the half of this component no headless case reaches - a style is a fill, an
                       // alignment, a rotation and four borders, and every one of those is a picture. Headers on both axes, a frozen leading
                       // column, stripes under gridlines, two ranges with the active cell's outline in the second, a merge across four cells,
                       // a right-aligned column, a rotated header, a wrapped cell, a value spilling over two empty neighbours, one cell per
                       // border style, a pending cell and a column the app draws itself
    grid_panes,        // the same component split on both axes and scrolled so all four quadrants show a different region.
                       // The picture that proves the band link - two panes over one scrolling band share its offset, so a broken one shows as
                       // rows that do not line up across a seam, which no headless assertion states as clearly
    grid_editing,      // a cell mid-edit - the editor spilling past its column over the cells beside it, a selection
                       // behind it, and a second grid whose editor is the *app's* `code_field`, which is the one picture that proves the seam
    game,              // the game family's ten controls in their five states, the same screen skinned on the left and
                       // drawn from the flat defaults on the right, with a list holding its cursor, a bar mid-pulse and a dialog over it
    game_layers,       // the family's two floating sheets - a dialog over a short screen, and a tooltip under a forced
                       // `hovered` scope. They are here and not on `game_page` because a modal dims the window it is over, and a wash
                       // across ten controls in five states is a picture of the wash
    game_scale,        // the stage-0 seam measurement kept as a picture - one sliced panel, button and bar at the page's
                       // own scale, drawn three times at 1, 1.5 and 2, which is the only check that a corner still lands on whole pixels
    game_drag,         // the family's slot and hand under a drag made with the button held - the same screen skinned and
                       // flat, a slot's five faces in each, and in the skinned half a thing dragged from its slot (pressed, its picture
                       // dimmed) over a slot that takes it (lit), beside one that takes nothing, with the hand beside the pointer
    game_carry,        // ... and carried by the keyboard, in the flat half: picked up by Enter, walked by Tab onto the slot that takes it,
                       // the hand lifted off that slot's upper far corner. Two pages because one pointer carries one drag
    levels,            // the histogram and the five handles under it - one channel, three overlaid, one logarithmic with its
                       // clipping marks, the control on the master and on a channel, and Photoshop's Curves (the curve editor with `square`,
                       // `lock_ends` and a backdrop, which is the whole of what that dialog is). The overlay's mix, the handle marks and the
                       // backdrop behind a grid are all pictures and nothing else
    ribbons,           // add_ribbon, pictured and then read back per pixel - rings of five hundred segments opaque and
                       // translucent, whole fans with their apex on a pixel centre, a band whose shared sides all fall exactly on pixel
                       // centres and one whose sides fall anywhere. Every pixel well inside a shape must be that shape's one color: a
                       // pinhole or a doubled pixel along a shared side is exactly what the gpu's 0.2 % tolerance would let through
    strokes,           // add_stroke's pieces - a segment's quad, the join after it and a cap - read back per pixel on
                       // both backends at 1 and at 2, every vertex on a pixel centre so the sides the pieces share pass exactly through
                       // pixel centres: translucent strokes whose segments share their inner corners, and opaque ones too short to
                       // share them, under every join and cap. A sliver along a shared side is one pixel, which a tolerance cannot see.
                       // The curve is the one exception: the violin's outline, its vertices wherever a sampled curve's fall - a
                       // fractional y and an x every 2.5 points - because the speck it pins was a quad's winding decided in absolute
                       // coordinates, where fractional products round and cancel; whole and half pixels multiply exactly
    gradients,         // the gradient editor and its field - one with a stop selected under a forced `focused`, its
                       // midpoints showing; one editing alpha over a transparent stop; the same stops in sRGB and in OKLab, which is the
                       // reason the space exists; a repeat and a radial laid by the editor's own geometry; a disabled one; the field shut
                       // and staged open. The marks, the diamonds and the rows are the half of this component no headless case reaches
    gradient_render,   // a run of stops as a paint - one run linear, radial and angular, a repeat and a reflect, red
                       // to transparent and red to blue in each space, a probe on a transparent stop meeting an opaque one, and a run on a
                       // border (beside a solid border it must match), a ribbon and a word. A page of its own so every golden recorded before
                       // the run existed stays byte for byte, and read back per pixel against gradient_evaluate on both backends, at the
                       // stops and at the hints
    canvas,            // the canvas - the page's image at 6 with the pixel grid, rulers, a guide dragged out of a
                       // ruler by a staged pointer and one set, and a selection; the same image at 0.5 with its margins, one with
                       // nothing on it, and one at a fractional zoom above the grid's threshold with a cross the page draws through
                       // the overlay door - that last one read back per pixel: the grid lines on the columns the drawn pixels change at
    sampling,          // the core's two additions to a paint - `sampling` forced both ways on a stretched image and on
                       // a tile, a forced nearest off the grid snapped onto it, and `checkerboard_paint` at two squares and rounded - read
                       // back per pixel on both backends at scale 1 and at 2, because a sampler's choice is invisible inside a tolerance
    waveform,          // the waveform - one generated stereo sound whole in two lanes under its ruler, zoomed into a
                       // tenth of a second with a staged pointer's mark in the ruler, zoomed to where the samples themselves are drawn,
                       // mixed to one lane in decibels with a selection and a pinned playhead, and disabled. The envelope's two
                       // opacities, the line through the samples and the ruler's words at four rungs are pictures and nothing else
    curves,            // the curve editor - a tone curve, an easing with its handles, a step, an RGB overlay with two
                       // channels faded behind the active one, a read-out under a staged pointer, and the field both shut and open. The
                       // handles and the selected marks are the half of this component no headless case reaches: a mark's color, its
                       // ring, the stalks and the shape of the line between the points are all pictures
    motion,            // the one page drawn *mid-flight*. Every other page here runs with motion_scale 0, because a golden image
    ramp,              // a control's ramp alone, mid-flight - the invariant's first row, and a page for the runner's double to fail on
                       // must never read the clock - this one pins the clock instead and drives it by hand, which is the only way a still
                       // picture can check an animation at all: a control between two states, a layer part-way through its entrance, a
                       // revealed() height, a string drawn in part, and an element easing into the place the solve gave it
    drag,              // a payload dragged over the item that takes it - the image that follows the pointer with its
                       // picture, label, count and copy badge, the highlight inside the target's own edge, and a well beside it that does
                       // not take the drag and so says nothing. One pointer carries one drag, so the tree's half is a picture of its own
    drag_tree,         // ... the same page with a tree row held over another row's middle: the image without a badge - a move - no
                       // highlight on the row, which says "here" its own way, and the caller's indicator where the row's pointer says
    drop_fields,       // the reference field in its states, one with its picker staged open and filtered, and a path field
    drop_fields_drag,  // ... the same page with an asset dragged over a field that takes it, beside one that shows nothing
    drop_fields_text,  // ... and with text dragged over a text field that had the keyboard: its frame lit, one mark at the drop point
    tiles,             // the tile view - pictures of three shapes fitted into their squares, icons, a badge, a dimmed tile,
                       // names of one, two and more lines, a selection of three with the cursor's outline, and a rename in place
    tiles_marquee,     // ... the same view with a marquee staged mid-drag over four of its tiles
    tiles_drag,        // ... and with its selection of three dragged over a folder that takes it: the three dimmed, the folder lit, the image's count
    clocks,            // every clock of the components' own that asks for its frames, drawn at the runner's pinned clock - a
                       // tooltip brought by a pointer at rest and the clock past its delay, a caret in a field that holds the keyboard, a
                       // sprite that loops and one that plays once, and a bar under its pulse
    diagram,           // two diagram views side by side - nodes holding fields, two selected, one hovered by a forced state,
                       // one collapsed, a frame with members, the ground's lines with the overview, and its dots
    diagram_marquee,   // ... a marquee staged from the ground over two nodes
    diagram_move,      // ... a node dragged into a frame, the frame lit
    diagram_guides,    // a node held in a drag, lined up with a row's top and its gap - a line and two gap marks
    diagram_detail,    // ... zoomed out: every node its header alone, the minor lines gone
    diagram_wires,     // a graph across and one down - rows, spaced and `at` ports, a part turned and mirrored, a junction, a collapsed node, kinds, a run, arrows, a marker, a wire hovered
    diagram_gathered,  // ... the graph at its header's detail, and expanded with two nodes collapsed: ports gathered
    diagram_routed,    // orthogonal wires routed round the nodes - a shared channel nudged apart, a wire through a joint, hops and a dot
    diagram_runs,      // a run the person drew beside a routed wire - its bends unseen, a junction on it with a loose end, the routed wire's hop on it
    diagram_flow,      // wires in their own looks over their kinds', each pattern of a flow at phase 0, one run back, one selected, a run lining up at its bends with a hop on it
    diagram_connect,   // ... a connecting drag held over a port that takes it: lit, the preview to it
    diagram_separated, // a held move inside a frame, the separation's preview - what letting go would move, and the frame it would grow
    diagram_joined,    // ... a held move into a frame from outside it: the preview with the membership the release would leave (decided at the build O)
    diagram_substance, // the looks as style files: a material graph in Substance Designer's manner - accents, kind-colored ports on the border, curves, a frame, a node selected
    diagram_blueprint, // ... a Blueprint graph: pins inside, each its kind's figure, hollow until it holds a wire; exec and data wires; headers a wash of their kind; two weights of line
    diagram_schematic, // ... a schematic: an LED turned and mirrored all eight ways with its label, a resistor and an op-amp routed with a dot - and the op-amp close in at a zoom of 4, past one atlas entry at 2
    diagram_light,     // ... the flat look under the light preset: the wires page's graph across
    diagram_flowchart, // every outline a shaped node round its words - turned, mirrored, held to a width - a decision selected along its outline, routed wires with arrows to ports on the outlines
    inline_code,       // prose with inline code - a span's room and a run's fill behind it, one cut by a wrap (square at the cut)
    inline_code_light, // ... the same under the light preset
    code_block,        // code blocks - a psl block with a comment over two lines, a pdoc block, a plain one wider than its box at 0 and the same scrolled sideways
    code_block_light,  // ... the same under the light preset
    color_text,        // color glyphs - Noto's CBDT emoji borrowed by Inter at several sizes, fitted to the line, at full and half opacity; Bungee Color's COLR layers as their own style
    clip_verdict,      // records against clips, the gpu's weighing's cases - a rect, a bordered and rounded rect, a word
                       // and an image against a whole-pixel and a fractional clip, placed inside, flush with each side, across each side,
                       // just outside by 0.5 and 0.6 and at quarter-pixel offsets; a shadowed rect and a stroke against a rounded, a
                       // turned and a nested clip. Laid out in device pixels, so a whole pixel is one at 1.5 too
    join_sweep,        // stroke joins from 10 to 170 degrees in each join kind, a miter under a limit of 20, and thin
                       // triangles through add_convex: what the strokes and ribbons pages do not already hold
    nodes,             // a node tree's outline - a selected row, a dimmed one, a type's badge, #slot for no name - and a
                       // light's properties beside it: a range, a value's names, a color, a structure's members, read-only matrices
    anchor,            // marks placed by a function against this frame's rectangles (box_t::anchor) - one beside each row of a
                       // card, straddling its border; the same beside a card whose body is half revealed, held to its closing edge; and a dot
                       // half way along a line between two of them
};
// The pages, and the scale each is drawn at. Every page but one is at scale 1; `game_scale_page`
// is three entries over the same declaration, because what it pictures is what a nine-slice's
// corners do at a fractional scale - and that is a property of the *context*, not of the tree.
struct page_entry_t
{
    page_kind_t kind;
    const char *name; // the golden file's
    float32_t scale;
    vector2_t size; // points; {} = PAGE_WIDTH x PAGE_HEIGHT. A page whose subject does not fit that says so here rather than crowding it
};
static const page_entry_t PAGES[] = {
    {page_kind_t::render, "render_page", 1.0f},
    {page_kind_t::text, "text_page", 1.0f},
    {page_kind_t::interaction, "interaction_page", 1.0f},
    {page_kind_t::inspector, "inspector_page", 1.0f},
    {page_kind_t::components, "components_page", 1.0f},
    {page_kind_t::fields, "fields_page", 1.0f},
    {page_kind_t::text_areas, "text_areas_page", 1.0f},
    {page_kind_t::numbers, "numbers_page", 1.0f},
    {page_kind_t::menus, "menus_page", 1.0f},
    {page_kind_t::pickers, "pickers_page", 1.0f},
    {page_kind_t::dates, "dates_page", 1.0f},
    {page_kind_t::tooltips, "tooltips_page", 1.0f, {640.0f, 700.0f}},
    {page_kind_t::dialogs, "dialogs_page", 1.0f},
    {page_kind_t::chrome, "chrome_page", 1.0f},
    {page_kind_t::panes, "panes_page", 1.0f},
    {page_kind_t::tree, "tree_page", 1.0f},
    {page_kind_t::table, "table_page", 1.0f},
    {page_kind_t::properties, "properties_page", 1.0f},
    {page_kind_t::nodes, "nodes_page", 1.0f, {760.0f, 760.0f}}, // the transform's rows and both matrices under the light's own
    {page_kind_t::dock, "dock_page", 1.0f},
    {page_kind_t::dock_detail, "dock_detail_page", 1.0f},
    {page_kind_t::editor, "editor_page", 1.0f},
    {page_kind_t::editor_layers, "editor_layers_page", 1.0f},
    {page_kind_t::editor_sections, "editor_sections_page", 1.0f},
    {page_kind_t::editor_minimap, "editor_minimap_page", 1.0f},
    {page_kind_t::editor_lines, "editor_lines_page", 1.0f},
    {page_kind_t::editor_grid, "editor_grid_page.1", 1.0f, {520.0f, 240.0f}},
    {page_kind_t::editor_grid, "editor_grid_page.2", 2.0f, {520.0f, 240.0f}},
    {page_kind_t::editor_remote, "editor_remote_page", 1.0f},
    {page_kind_t::markup, "markup_page", 1.0f},
    {page_kind_t::markup_light, "markup_light_page", 1.0f},
    {page_kind_t::charts, "charts_page", 1.0f},
    {page_kind_t::charts3, "charts3_page", 1.0f},
    {page_kind_t::charts_scale, "charts_scale_page.2", 2.0f},
    {page_kind_t::grid, "grid_page", 1.0f},
    {page_kind_t::grid_panes, "grid_panes_page", 1.0f},
    {page_kind_t::grid_editing, "grid_editing_page", 1.0f},
    {page_kind_t::game, "game_page", 1.0f},
    {page_kind_t::game_layers, "game_layers_page", 1.0f},
    {page_kind_t::game_scale, "game_scale_page.1", 1.0f},
    {page_kind_t::game_scale, "game_scale_page.1_5", 1.5f},
    {page_kind_t::game_scale, "game_scale_page.2", 2.0f},
    {page_kind_t::game_drag, "game_drag_page.1", 1.0f},
    {page_kind_t::game_drag, "game_drag_page.2", 2.0f},
    {page_kind_t::game_carry, "game_carry_page.1", 1.0f},
    {page_kind_t::game_carry, "game_carry_page.2", 2.0f},
    {page_kind_t::curves, "curves_page", 1.0f},
    {page_kind_t::levels, "levels_page", 1.0f},
    {page_kind_t::ribbons, "ribbons_page", 1.0f},
    {page_kind_t::strokes, "strokes_page.1", 1.0f},
    {page_kind_t::strokes, "strokes_page.2", 2.0f},
    {page_kind_t::gradient_render, "gradient_render_page", 1.0f},
    {page_kind_t::canvas, "canvas_page.1", 1.0f},
    {page_kind_t::canvas, "canvas_page.2", 2.0f},
    {page_kind_t::sampling, "sampling_page.1", 1.0f},
    {page_kind_t::sampling, "sampling_page.2", 2.0f},
    {page_kind_t::waveform, "waveform_page.1", 1.0f},
    {page_kind_t::waveform, "waveform_page.2", 2.0f},
    {page_kind_t::gradients, "gradients_page", 1.0f, {640.0f, 760.0f}},
    {page_kind_t::motion, "motion_page", 1.0f},
    {page_kind_t::ramp, "ramp_page", 1.0f, {240.0f, 96.0f}},
    {page_kind_t::clocks, "clocks_page", 1.0f, {360.0f, 240.0f}},
    {page_kind_t::drag, "drag_page.1", 1.0f},
    {page_kind_t::drag, "drag_page.2", 2.0f},
    {page_kind_t::drag_tree, "drag_tree_page.1", 1.0f},
    {page_kind_t::drag_tree, "drag_tree_page.2", 2.0f},
    {page_kind_t::drop_fields, "drop_fields_page.1", 1.0f},
    {page_kind_t::drop_fields, "drop_fields_page.2", 2.0f},
    {page_kind_t::drop_fields_drag, "drop_fields_drag_page.1", 1.0f},
    {page_kind_t::drop_fields_drag, "drop_fields_drag_page.2", 2.0f},
    {page_kind_t::drop_fields_text, "drop_fields_text_page.1", 1.0f},
    {page_kind_t::drop_fields_text, "drop_fields_text_page.2", 2.0f},
    {page_kind_t::tiles, "tile_page.1", 1.0f},
    {page_kind_t::tiles, "tile_page.2", 2.0f},
    {page_kind_t::tiles_marquee, "tile_marquee_page.1", 1.0f},
    {page_kind_t::tiles_marquee, "tile_marquee_page.2", 2.0f},
    {page_kind_t::tiles_drag, "tile_drag_page.1", 1.0f},
    {page_kind_t::tiles_drag, "tile_drag_page.2", 2.0f},
    {page_kind_t::diagram, "diagram_page.1", 1.0f},
    {page_kind_t::diagram, "diagram_page.2", 2.0f},
    {page_kind_t::diagram_marquee, "diagram_marquee_page.1", 1.0f},
    {page_kind_t::diagram_marquee, "diagram_marquee_page.2", 2.0f},
    {page_kind_t::diagram_move, "diagram_move_page.1", 1.0f},
    {page_kind_t::diagram_move, "diagram_move_page.2", 2.0f},
    {page_kind_t::diagram_guides, "diagram_guides_page.1", 1.0f},
    {page_kind_t::diagram_guides, "diagram_guides_page.2", 2.0f},
    {page_kind_t::diagram_detail, "diagram_detail_page.1", 1.0f},
    {page_kind_t::diagram_detail, "diagram_detail_page.2", 2.0f},
    {page_kind_t::diagram_wires, "diagram_wires_page.1", 1.0f},
    {page_kind_t::diagram_wires, "diagram_wires_page.2", 2.0f},
    {page_kind_t::diagram_gathered, "diagram_gathered_page.1", 1.0f},
    {page_kind_t::diagram_gathered, "diagram_gathered_page.2", 2.0f},
    {page_kind_t::diagram_connect, "diagram_connect_page.1", 1.0f},
    {page_kind_t::diagram_connect, "diagram_connect_page.2", 2.0f},
    {page_kind_t::diagram_routed, "diagram_routed_page.1", 1.0f},
    {page_kind_t::diagram_routed, "diagram_routed_page.2", 2.0f},
    {page_kind_t::diagram_runs, "diagram_runs_page.1", 1.0f},
    {page_kind_t::diagram_runs, "diagram_runs_page.2", 2.0f},
    {page_kind_t::diagram_flow, "diagram_flow_page.1", 1.0f, {640.0f, 600.0f}},
    {page_kind_t::diagram_flow, "diagram_flow_page.2", 2.0f, {640.0f, 600.0f}},
    {page_kind_t::diagram_separated, "diagram_separated_page.1", 1.0f},
    {page_kind_t::diagram_separated, "diagram_separated_page.2", 2.0f},
    {page_kind_t::diagram_joined, "diagram_joined_page.1", 1.0f},
    {page_kind_t::diagram_joined, "diagram_joined_page.2", 2.0f},
    {page_kind_t::diagram_substance, "diagram_substance_page.1", 1.0f},
    {page_kind_t::diagram_substance, "diagram_substance_page.2", 2.0f},
    {page_kind_t::diagram_blueprint, "diagram_blueprint_page.1", 1.0f},
    {page_kind_t::diagram_blueprint, "diagram_blueprint_page.2", 2.0f},
    {page_kind_t::diagram_schematic, "diagram_schematic_page.1", 1.0f, {900.0f, 520.0f}},
    {page_kind_t::diagram_schematic, "diagram_schematic_page.2", 2.0f, {900.0f, 520.0f}},
    {page_kind_t::diagram_light, "diagram_light_page.1", 1.0f},
    {page_kind_t::diagram_light, "diagram_light_page.2", 2.0f},
    {page_kind_t::diagram_flowchart, "diagram_flowchart_page.1", 1.0f, {900.0f, 560.0f}},
    {page_kind_t::diagram_flowchart, "diagram_flowchart_page.2", 2.0f, {900.0f, 560.0f}},
    {page_kind_t::inline_code, "inline_code_page.1", 1.0f, {420.0f, 200.0f}},
    {page_kind_t::inline_code, "inline_code_page.2", 2.0f, {420.0f, 200.0f}},
    {page_kind_t::inline_code_light, "inline_code_light_page", 1.0f, {420.0f, 200.0f}},
    {page_kind_t::code_block, "code_block_page.1", 1.0f, {420.0f, 340.0f}},
    {page_kind_t::code_block, "code_block_page.2", 2.0f, {420.0f, 340.0f}},
    {page_kind_t::code_block_light, "code_block_light_page", 1.0f, {420.0f, 340.0f}},
    {page_kind_t::color_text, "color_text_page.1", 1.0f, {520.0f, 260.0f}},
    {page_kind_t::color_text, "color_text_page.2", 2.0f, {520.0f, 260.0f}},
    {page_kind_t::anchor, "anchor_page.1", 1.0f},
    {page_kind_t::anchor, "anchor_page.2", 2.0f},
    {page_kind_t::clip_verdict, "clip_verdict_page.1", 1.0f},
    {page_kind_t::clip_verdict, "clip_verdict_page.1_5", 1.5f},
    {page_kind_t::join_sweep, "join_sweep_page.1", 1.0f},
    {page_kind_t::join_sweep, "join_sweep_page.1_5", 1.5f},
};
constexpr uint32_t PAGE_COUNT = PYCO_COUNT_OF(PAGES);

static vector2_t _page_size(const page_entry_t &entry)
{
    return {entry.size.x > 0.0f ? entry.size.x : PAGE_WIDTH, entry.size.y > 0.0f ? entry.size.y : PAGE_HEIGHT};
}

// Whether `--page` asked for this page: its golden name, or that name before a scale suffix.
static bool _page_selected(const runner_t &runner, const page_entry_t &entry)
{
    if (!runner.page)
    {
        return true;
    }
    size_t length = strlen(runner.page);
    return strncmp(entry.name, runner.page, length) == 0 && (entry.name[length] == 0 || entry.name[length] == '.');
}

// A scripted language provider for the editor page. A golden image has to be
// able to picture a squiggle, a gutter mark and a semantic color without a compiler or a language
// server behind it, and the seam is exactly the shape that makes that possible: answers with the
// version they were computed at. This one publishes inside `analyse` at the version it was handed,
// which is what the `.pdoc` provider does for real.
struct page_provider_t
{
    pyco::text::language_provider_t provider;
    pyco::text::diagnostic_t diagnostics[2];
    uint32_t diagnostic_count;
    pyco::text::token_span_t semantic[1]; // the semantic layer, in bytes of the version it publishes
    uint32_t semantic_count;
    uint64_t version;
    uint32_t hover_line_begin, hover_line_end; // the bytes of the one line a hover answers on, and of its word
    uint32_t hover_begin, hover_end;
};

// The markup page's provider: one syntax layer, the spans a markdown parser would give, published at its
// first analysis - which goes at once.
struct markup_provider_t
{
    pyco::text::language_provider_t provider;
    pyco::text::token_span_t spans[32];
    uint32_t span_count;
    uint64_t version;
};

struct game_state_t
{
    bool sound_off, sound_on;
    float32_t volume;
    float32_t health;
    uint32_t tab;
    uint64_t row_id[2]; // the middle row of each half, so the runner can put the cursor on it
    // the slot pages. The slot a staged drag begins on and the one it is taken
    // to, in each half (0 skinned, 1 flat) - their ids, read off the declaration - and whether
    // the cursor has carried the thing onto the second yet.
    uint64_t slot_from[2], slot_onto[2];
    bool carry_arrived;
};

// The gradient render page's runs. A paint holds a pointer to its run and the
// run is read when the frame is emitted, so the runs live on the page, beside every other value a
// page draws from.
enum class gradient_page_run_t : uint32_t
{
    five = 0,      // five opaque stops, two of their hints moved off the middle
    three_repeat,  // three stops, tiled
    three_reflect, // and tiled mirrored
    fade_srgb,     // red to transparent black in each space - the premultiplied check: no dark band in any
    fade_linear,
    fade_oklab,
    ramp_srgb, // red to blue in each space - what the space changes, which only a picture shows
    ramp_linear,
    ramp_oklab,
    probe, // opaque, transparent, transparent, opaque: a stop on a pixel centre, and the closed form's 0 / 0 between two
    count,
};

// what one of the anchor page's marks reads - its function's user_data, kept in
// the page so that it outlives the frame (the solve being inside `end`).
struct anchor_mark_t
{
    uint64_t parent; // the mark's parent: its answer is in its points
    uint64_t across; // its centre on this element's right edge,
    uint64_t level;  // level with this one's middle, held into its clip where `clamp` is;
    uint64_t other;  // or, where set, half way between `across`'s centre and this one's
    float32_t half;  // half the mark's side, points
    bool clamp;
};

// What the diagram wires pages' builder made of the across graph, for the
// declaration and the staging to name.
struct diagram_wires_t
{
    diagram::port_t value, color, levels_in, gamma, levels_out, mix_a, mix_b, amount, mix_out, part_left, part_right, part_top, image, mask;
    diagram::wire_t color_wire, gamma_wire, junction_wire;
};

struct page_t
{
    const assets_t *assets;
    game_state_t game;      // the game family's values, which are the caller's as everything there is
    allocator_t *allocator; // the runner is leak-checked, and a grid put back to `= {}` has to be given it again
    ui::theme_t theme;      // the tokens the page draws with
    ui::paint_t picture;
    ui::paint_t atlas;
    ui::paint_t texels; // the sampling page's image
    // the color page's faces, loaded into the text context of the run that holds them - each run's is its own
    text::context_t color_context;
    text::face_t emoji_face, bungee_face;
    // the canvas page's four views, put back at every run's first frame - a staged
    // drag writes a guide into the first, and a second backend started from the first one's guide
    // would be a different picture
    ui::canvas_t canvas_detail, canvas_small, canvas_plain, canvas_probe;
    rectangle_t canvas_probe_box; // the probe view's element, pixels, as the last frame solved it: what its read-back is measured from
    // the waveform page's sound, generated once, and its five views' windows - put back at every run's first frame
    float32_t *waveform_sound;
    uint32_t waveform_frames;
    ui::waveform_t waveform_whole, waveform_zoomed, waveform_samples, waveform_mixed, waveform_disabled;
#if !defined(PYCO_NO_GRAPHICS)
    graphics::texture_t canvas_texture;
#endif
    uint64_t scroll_id;
    page_kind_t kind;
    ui::tag_input_t tags; // the components page's tag input, with the keyboard
    // the curves page's own values. Every one is the app's, as the editor's
    // first rule says - the editor writes them in place and keeps no copy of its own.
    ui::curve_t curve_tone, curve_easing_shape, curve_step, curve_field_value;
    ui::curve_t curve_red, curve_green, curve_blue;
    // the histogram is measured from an image the page **generates** - a golden
    // must never depend on a file, and a seeded gradient with noise in it has exactly the shape
    // this component exists to show.
    ui::histogram_t histogram;
    ui::levels_value_t levels_master, levels_channel, levels_disabled; // set at the page's first frame, since a staged drag writes one
    ui::curve_t curve_photoshop;                                       // the tone curve over the backdrop
    ui::tag_input_t empty_tags;                                        // and one showing its placeholder
    gradient_t gradient_runs[(uint32_t)gradient_page_run_t::count];
    gradient_t editor_five, editor_alpha, editor_srgb, editor_oklab; // the gradients page's values, set at its first frame
    gradient_t editor_radial, editor_repeat, editor_disabled, editor_field;
    ui::gradient_geometry_t geometry_radial, geometry_repeat;
    char field_text[64]; // the fields page's values
    char field_focused[64];
    char field_empty[64];
    char field_password[64];
    char area_text[256]; // the text areas page's values
    char area_focused[256];
    char area_growing[256];
    float64_t number; // the numbers page's values
    float64_t states_number[5];
    vector3_t vector;
    float32_t slider_value;
    float32_t range_low, range_high;
    char group_text[64];
    uint32_t format; // the menus page's dropdown
    bool word_wrap;
    char combo_text[64]; // the pickers page
    char empty_text[64];
    date_time_t due; // the dates page
    date_time_t span_start, span_end;
    date_time_t month_page;
    float32_t sidebar, log_height, thirds; // the panes page's split sizes
    // the charts pages. Every number is generated from a fixed seed and every date is
    // pinned: a golden image must never read the clock, nor anything else the machine answers
    // differently tomorrow - the lesson the dates page's today marker taught.
    ui::chart_t chart_lines, chart_bars, chart_time, chart_scatter, chart_histogram, chart_candles, chart_box, chart_heat, chart_pie;
    ui::chart3_t chart_surface, chart_surface_turned, chart_cloud, chart_field;
    ui::chart_t chart_scale_lines, chart_scale_pie; // the scale-2 page's own, so nothing the other pages left in a chart_t is drawn here
    ui::chart3_t chart_scale_surface;
    float32_t chart_x[96], chart_a[96], chart_b[96], chart_c[96];
    float32_t chart_bar_values[7], chart_bar_second[7];
    float32_t chart_scatter_x[160], chart_scatter_y[160], chart_scatter_size[160];
    int64_t chart_times[96];
    float32_t chart_over_time[96];
    float32_t chart_spread[120];
    float32_t chart_open[48], chart_close[48], chart_low[48], chart_high[48];
    float32_t chart_heat_values[6 * 10];
    float32_t chart_shares[5];
    float32_t chart_surface_values[25 * 25];
    float32_t chart_cloud_x[220], chart_cloud_y[220], chart_cloud_z[220];
    float32_t chart_field_values[6 * 6];
    bool chart_data_ready;
    color_t picked;
    color_t picked_before;
    color_t field_color;
    ui::tree_t tree_main;       // the tree page's three: the one holding the keyboard,
    ui::tree_t tree_filtered;   // the one showing what a filter leaves,
    ui::tree_t tree_rename;     // and the one with a row being renamed
    ui::tree_t drag_tree;       // the drag page's movable tree
    ui::tile_view_t tiles;      // the tile pages' view
    ui::grid_t grid_sheet;      // the grid page's sheet, whole
    ui::grid_t grid_split;      // the panes page's, split on both axes
    char grid_page_text[32];    // the sheet's pull scratch
    char grid_panes_text[16];   // the panes page's: a cell there is its own A1 name, which is what makes a seam legible
    ui::grid_t grid_plain;      // the grid editing page's two: one edited through the library's own editor,
    ui::grid_t grid_formula;    // and one through the app's, which is what the seam is for
    char grid_cell_text[32];    // the pull's scratch, as every grid source has
    char grid_formula_text[64]; // the app editor's array, which is the grid's buffer handed over
    ui::table_t table_wide;     // the table page's two: one with room for its columns,
    ui::table_t table_narrow;   // and one with less room than their floors need
    ui::dock_t dock_wide;       // the dock page's two workspaces: the split one,
    ui::dock_t dock_narrow;     // and the one whose bar folds into its overflow
    ui::dock_t dock_detail;     // the second texts' page
    vector2_t size;             // the page's own size in points, which is the context's - or, wrapped, the zoom box's (below)

    diagram::graph_t diagram;                      // the diagram pages' graph,
    ui::diagram_view_t diagram_lines;              // the view on its lines,
    ui::diagram_view_t diagram_dots;               // and the one on its dots
    diagram::graph_t diagram_down;                 // the wires page's second graph, its flow down,
    diagram_wires_t diagram_wires;                 // and what the first's builder made
    uint64_t diagram_flow_wires[6];                // the flow page's wires that have a look of their own,
    ui::diagram_wire_look_t diagram_flow_looks[6]; // and their looks
    char diagram_texts[6][24];                     // what each node's field holds
    anchor_mark_t anchor_marks[9];                 // the anchor page's marks: four beside the open card's rows, four beside the closing one's, and the dot
    float64_t diagram_values[6];                   // and its number

    // the page declared inside an anonymous zoom box - anonymous, so every id,
    // store entry and focus target is what it is unwrapped - `zoom` (0 = no box, the page as it
    // is), `size` of its own points, absolute at `offset` where `moved`. What the zoom's two runs
    // set and put back.
    struct
    {
        float32_t zoom;
        vector2_t offset;
        bool moved;
        float32_t from; // the zoom of every frame but the last, the last at `zoom`: a zoom that moves; 0 = it holds
    } wrap;
    vector2_t drag_from;      // where a staged drag presses (a dock tab, a levels handle), window points, from last frame's solve
    vector2_t drop_at;        // and where it travels to
    vector2_t staged_pointer; // where the staged events have moved it, so each carries a real delta
    // the drop fields pages' values - what each reference field refers to, the path and the two typed fields
    uint64_t reference_albedo, reference_normal, reference_sound, reference_missing, reference_mixed, reference_locked, reference_picked;
    char drop_path[64];
    char drop_name[64];
    float64_t drop_gain;
    ui::properties_t properties_main;    // the property page's two grids: the plain one,
    ui::properties_t properties_hovered; // and the same rows under a forced hover
    nodes::tree_t nodes_tree;            // the nodes page's seeded tree, made again for each backend's run
    nodes::node_t nodes_shown;           // ... the light its properties show
    ui::nodes_outline_t nodes_outline;
    ui::properties_t nodes_properties;
    ui::code_document_t code;          // the editor page's five: the one with the keyboard,
    ui::code_document_t code_found;    // one with its find strip open over lit matches,
    ui::code_document_t code_wrapped;  // one wrapping a line too long for it,
    ui::code_document_t code_readonly; // one that refuses edits,
    ui::code_document_t code_disabled; // and one that is disabled
    ui::code_document_t code_sections; // the sections page's file,
    ui::code_document_t code_peek;     // and the document its peek shows
    ui::code_document_t code_short;    // the minimap page's two: a file whole on the strip,
    ui::code_document_t code_long;     // and one long enough that the window slides inside it
    // The change bars of the editor page and of the minimap page's long file: a source each, which
    // publishes the page's table of lines once, as it is seeded.
    ui::code_source_t code_changes;
    ui::code_change_range_t code_change_ranges[4];
    ui::code_source_t code_long_changes;
    ui::code_change_range_t code_long_change_ranges[5];
    // The views they are drawn in: a view holds its own carets, scroll and find, so the
    // long file's three views on the minimap page are three views, each given the same selection.
    ui::code_view_t code_view;
    ui::code_view_t code_found_view;
    ui::code_view_t code_wrapped_view;
    ui::code_view_t code_readonly_view;
    ui::code_view_t code_disabled_view;
    ui::code_view_t code_sections_view;
    ui::code_view_t code_peek_view;
    ui::code_view_t code_long_small_view;
    ui::code_view_t code_long_big_view;
    ui::code_view_t code_long_wrapped_view;
    ui::code_view_t code_layers_view;
    bool section_accepted;           // what a control inside a pane reported: the app's to keep
    page_provider_t code_provider;   // the scripted answers the squiggles and the gutter marks come from
    char code_snippet[256];          // the code field's value on the text areas page
    ui::code_document_t code_layers; // and the layers page's own document, under a provider that answers all four
    // The lines page's document and its view, and the source whose styles it draws: published once,
    // as the page is seeded, the ranges read where they lie.
    ui::code_document_t code_lines;
    ui::code_view_t code_lines_view;
    ui::code_source_t code_lines_source;
    ui::code_style_range_t code_line_styles[5];
    // The grid page's document and view, and the text context its faces were chained in.
    ui::code_document_t code_grid;
    ui::code_view_t code_grid_view;
    text::context_t grid_context;
    // The remote page's document, its view, and three others' caret sets of its editor.
    ui::code_document_t code_remote;
    ui::code_view_t code_remote_view;
    pyco::text::caret_set_t code_remote_sets[3];
    page_provider_t layers_provider;
    ui::code_document_t code_markup; // the markup pages' document, colored by its provider alone
    ui::code_view_t code_markup_view;
    markup_provider_t markup_provider;
    vector2_t hover_at; // where the staged pointer rests: worked out from the view's own geometry, never a pair of numbers
    // what animates on a page by design, which run B names by its asker's line and
    // then stops - `resting` - to see that everything else on the page comes to rest
    char clocks_text[64];
    ui::source_t pulse_source; // a pulsing bar's call
    ui::source_t loop_source;  // a looping sprite's call
    ui::source_t flow_source;  // the flow page's begin_diagram, which asks the frames its flows move in
    bool animates;             // the page draws one of the two
    bool resting;              // run B has stopped them
    // Run A has stopped the pulse: a clock that asks for every frame leaves the invariant asked of
    // nothing beside it - on clocks_page, 180 frames asked and none doubled. The pulse's own asking is
    // asked where it is the only asker: by the double on game_page, which is another picture without
    // it, and by run B, which names it by its line and carries the page on with it stopped.
    bool pulse_still;
    char property_name[64];
    char property_notes[128];
    float32_t property_mass;
    int32_t property_layer;
    bool property_visible;
};

// **A staged point is the window's**: an element's pixels over the
// **context's** scale, which is what an event is in at any zoom. `ui::scale(frame)` is the scope's,
// and inside the zoom property's wrap that is the zoomed one - so a page that adds a length of its
// own points to a staged point turns it into pixels by `ui::scale(frame)` first, and only then
// into the window's points by this.
static float32_t _window_scale(ui::builder_t frame) { return ui::_context_scale(ui::_context(ui::context(frame))); }

static vector2_t _window_point(ui::builder_t frame, vector2_t pixels)
{
    float32_t scale = _window_scale(frame);
    return {pixels.x / scale, pixels.y / scale};
}

static ui::paint_t _image_paint(const assets_t *assets, bool atlas)
{
    ui::paint_t paint = ui::image(atlas ? &assets->atlas : &assets->picture);
#if !defined(PYCO_NO_GRAPHICS)
    paint.texture = atlas ? assets->atlas_texture : assets->picture_texture;
#endif
    return paint;
}

static ui::paint_t _texels_paint(const assets_t *assets)
{
    ui::paint_t paint = ui::image(&assets->texels);
#if !defined(PYCO_NO_GRAPHICS)
    paint.texture = assets->texels_texture;
#endif
    return paint;
}

static ui::element_t _cell(ui::builder_t frame, float32_t width, float32_t height, const ui::style_t &style)
{
    return ui::box(frame, {.width = ui::fixed(width), .height = ui::fixed(height), .style = style});
}

static void _declare_rects(ui::builder_t frame, const page_t *page)
{
    const ui::theme_t &theme = page->theme;
    ui::begin_box(frame, {.width = ui::grow(), .direction = ui::direction_t::row, .gap = ui::points(12.0f)});
    _cell(frame, 64.0f, 48.0f, {.fill = ui::solid(theme.accent)});
    _cell(frame, 64.0f, 48.0f, {.fill = ui::solid(theme.surface), .corner_radius = ui::corners(10.0f)});
    _cell(frame, 64.0f, 48.0f, {.fill = ui::solid(theme.success), .corner_radius = {ui::points(0.0f), ui::points(12.0f), ui::points(24.0f), ui::points(6.0f)}});
    _cell(frame, 64.0f, 48.0f, {.border = ui::solid(theme.border), .border_width = ui::points(2.0f), .corner_radius = ui::corners(8.0f)});
    _cell(frame, 64.0f, 48.0f, {.fill = ui::solid(theme.surface_hovered), .border = ui::solid(theme.accent), .border_width = ui::points(3.0f), .corner_radius = ui::corners(4.0f)});
    _cell(frame, 64.0f, 48.0f, {.fill = ui::gradient(theme.accent, theme.danger), .corner_radius = ui::corners(8.0f)});
    _cell(frame, 64.0f, 48.0f, {.fill = ui::gradient(theme.warning, theme.link, {0.0f, 0.0f}, {1.0f, 0.0f}), .border = ui::solid(theme.text), .border_width = ui::pixels(1.0f)});
    // the two shadows: a blurred one, a hard one with a spread; an explicit fill, since the Default theme's raised surface is the page color
    _cell(frame, 64.0f, 48.0f, {.fill = ui::solid(color(0.24f, 0.26f, 0.30f)), .corner_radius = ui::corners(6.0f), .shadow = {.blur = ui::points(8.0f), .offset = {3.0f, 3.0f}, .color = {0.0f, 0.0f, 0.0f, 0.6f}}});
    _cell(frame, 64.0f, 48.0f, {.fill = ui::solid(color(0.24f, 0.26f, 0.30f)), .corner_radius = ui::corners(6.0f), .shadow = {.offset = {4.0f, 4.0f}, .spread = ui::points(2.0f), .color = {0.0f, 0.0f, 0.0f, 0.5f}}});
    ui::end_box(frame);
}

static void _declare_images(ui::builder_t frame, const page_t *page)
{
    ui::paint_t picture = page->picture;
    ui::paint_t atlas = page->atlas;
    ui::begin_box(frame, {.width = ui::grow(), .direction = ui::direction_t::row, .gap = ui::points(12.0f), .align_y = ui::alignment_t::center});
    // stretched, rounded
    _cell(frame, 64.0f, 48.0f, {.fill = picture, .corner_radius = ui::corners(8.0f)});
    // a region of the picture tiled at one pixel per source pixel
    ui::paint_t tiled = picture;
    tiled.source = {0.0f, 0.0f, 16.0f, 16.0f};
    tiled.center_fit = ui::image_fit_t::tile;
    tiled.pixel_scale = 1.0f;
    _cell(frame, 96.0f, 48.0f, {.fill = tiled});
    // the nine-sliced panel at two sizes, stretched edges
    ui::paint_t panel = atlas;
    panel.source = {0.0f, 0.0f, 48.0f, 24.0f};
    panel.slices = ui::edges(8.0f);
    panel.pixel_scale = 1.0f;
    _cell(frame, 72.0f, 40.0f, {.fill = panel});
    _cell(frame, 120.0f, 64.0f, {.fill = panel});
    // tiled edges and centre
    ui::paint_t tiled_panel = panel;
    tiled_panel.edge_fit = ui::image_fit_t::tile;
    tiled_panel.center_fit = ui::image_fit_t::tile;
    _cell(frame, 120.0f, 64.0f, {.fill = tiled_panel});
    // the stripe tile as a background, then the picture upscaled nearest and bilinear
    ui::paint_t stripes = atlas;
    stripes.source = {48.0f, 0.0f, 16.0f, 16.0f};
    stripes.center_fit = ui::image_fit_t::tile;
    stripes.pixel_scale = 2.0f;
    _cell(frame, 64.0f, 64.0f, {.fill = stripes});
    ui::paint_t crisp = picture;
    crisp.pixel_scale = 2.0f;
    crisp.source = {0.0f, 0.0f, 16.0f, 16.0f};
    crisp.center_fit = ui::image_fit_t::tile; // one tile, exactly the box: nearest at an integer scale
    _cell(frame, 32.0f, 32.0f, {.fill = crisp});
    ui::paint_t smooth = picture;
    smooth.source = {0.0f, 0.0f, 16.0f, 16.0f};
    _cell(frame, 32.0f, 32.0f, {.fill = smooth});
    ui::end_box(frame);
    // A row of its own: the row above is already the width of the page, and a fixed cell that does
    // not fit is simply drawn past the edge - which is how the first cut of this added three cells
    // and moved not one pixel of the golden.
    ui::begin_box(frame, {.width = ui::grow(), .direction = ui::direction_t::row, .gap = ui::points(12.0f), .align_y = ui::alignment_t::center});
    // **A paint's rotation**: the source turned clockwise before it is sampled,
    // which is not a transform on the box - the drawn rectangle keeps its axes and a nine-slice's
    // cells are mapped through the turn, which is what lets art drawn along one axis be used along
    // the other. The picture is asymmetric on both axes, so a wrong quarter is obvious; and the
    // sliced panel beside it is the case that matters, since the cells have to follow the turn or
    // its corners land on the wrong sides.
    ui::paint_t turned = picture;
    turned.source = {0.0f, 0.0f, 16.0f, 16.0f};
    turned.pixel_scale = 2.0f;
    turned.center_fit = ui::image_fit_t::tile;
    turned.rotation = rotation_t::quarter;
    _cell(frame, 32.0f, 32.0f, {.fill = turned});
    turned.rotation = rotation_t::three_quarters;
    _cell(frame, 32.0f, 32.0f, {.fill = turned});
    ui::paint_t turned_panel = panel;
    turned_panel.rotation = rotation_t::quarter;
    _cell(frame, 64.0f, 40.0f, {.fill = turned_panel});
    ui::end_box(frame);
}

static void _polyline(ui::render_buffer_t buffer, float32_t x, float32_t y, const ui::stroke_t &stroke)
{
    vector2_t points[5] = {{x, y + 24.0f}, {x + 18.0f, y + 4.0f}, {x + 30.0f, y + 40.0f}, {x + 44.0f, y + 8.0f}, {x + 60.0f, y + 36.0f}};
    ui::add_stroke(buffer, points, 5, stroke);
}

static void _declare_strokes(ui::builder_t frame, const page_t *page)
{
    const ui::theme_t &theme = page->theme;
    ui::element_t canvas = ui::box(frame, {.width = ui::grow(), .height = ui::fixed(56.0f)});
    ui::render_buffer_t buffer = ui::element_render(frame, canvas);
    _polyline(buffer, 4.0f, 6.0f, {.width = ui::points(6.0f), .join = shapes::join_t::miter, .paint = ui::solid(theme.text)});
    _polyline(buffer, 74.0f, 6.0f, {.width = ui::points(6.0f), .join = shapes::join_t::round, .paint = ui::solid(theme.accent)});
    _polyline(buffer, 144.0f, 6.0f, {.width = ui::points(6.0f), .join = shapes::join_t::bevel, .paint = ui::solid(theme.success)});
    vector2_t caps[2] = {{220.0f, 12.0f}, {270.0f, 12.0f}};
    ui::add_stroke(buffer, caps, 2, {.width = ui::points(8.0f), .cap = shapes::cap_t::butt, .paint = ui::solid(theme.warning)});
    caps[0].y = caps[1].y = 28.0f;
    ui::add_stroke(buffer, caps, 2, {.width = ui::points(8.0f), .cap = shapes::cap_t::round, .paint = ui::solid(theme.warning)});
    caps[0].y = caps[1].y = 44.0f;
    ui::add_stroke(buffer, caps, 2, {.width = ui::points(8.0f), .cap = shapes::cap_t::square, .paint = ui::solid(theme.warning)});
    vector2_t triangle[3] = {{300.0f, 46.0f}, {324.0f, 6.0f}, {348.0f, 46.0f}};
    ui::add_stroke(buffer, triangle, 3, {.width = ui::points(4.0f), .join = shapes::join_t::miter, .paint = ui::solid(theme.danger), .closed = true});
    vector2_t curve[24];
    for (uint32_t point_index = 0; point_index < 24; point_index++)
    {
        float32_t t = (float32_t)point_index / 23.0f;
        curve[point_index] = {364.0f + t * 100.0f, 28.0f + sinf(t * 6.0f) * 18.0f};
    }
    ui::add_stroke(buffer, curve, 24, {.width = ui::points(5.0f), .cap = shapes::cap_t::round, .join = shapes::join_t::round, .paint = ui::gradient(theme.accent, theme.success, {0.0f, 0.0f}, {1.0f, 0.0f})});
    vector2_t hairline[2] = {{476.0f, 8.5f}, {600.0f, 48.5f}};
    ui::add_stroke(buffer, hairline, 2, {.width = ui::pixels(1.0f), .paint = ui::solid(theme.text)});
    vector2_t thin[2] = {{476.0f, 48.0f}, {600.0f, 8.0f}};
    ui::add_stroke(buffer, thin, 2, {.width = ui::points(2.0f), .paint = ui::solid(theme.text_muted)});
    // a dot: one point under a round cap
    vector2_t dot = {610.0f, 28.0f};
    ui::add_stroke(buffer, &dot, 1, {.width = ui::points(10.0f), .cap = shapes::cap_t::round, .paint = ui::solid(theme.link)});
}

static void _star(shapes::path_t *path, vector2_t center, float32_t outer, float32_t inner)
{
    for (uint32_t point_index = 0; point_index < 10; point_index++)
    {
        float32_t angle = -PI * 0.5f + (float32_t)point_index * PI / 5.0f;
        float32_t radius = (point_index % 2 == 0) ? outer : inner;
        vector2_t point = {center.x + cosf(angle) * radius, center.y + sinf(angle) * radius};
        if (point_index == 0)
        {
            shapes::move_to(path, point);
        }
        else
        {
            shapes::line_to(path, point);
        }
    }
    shapes::close(path);
}

static void _declare_clips_and_paths(ui::builder_t frame, page_t *page)
{
    const ui::theme_t &theme = page->theme;
    ui::begin_box(frame, {.width = ui::grow(), .height = ui::fixed(96.0f), .direction = ui::direction_t::row, .gap = ui::points(12.0f)});

    // a rounded clip with an oversized gradient child, and a rounded clip inside it
    ui::begin_box(frame, {.width = ui::fixed(120.0f), .height = ui::fixed(88.0f), .overflow = ui::overflow_t::clip, .style = {.fill = ui::solid(theme.surface), .corner_radius = ui::corners(16.0f)}});
    ui::box(frame, {.width = ui::fixed(200.0f), .height = ui::fixed(120.0f), .position = ui::position_t::absolute, .offset = {-30.0f, -20.0f}, .style = {.fill = ui::gradient(theme.accent, theme.warning, {0.0f, 0.0f}, {1.0f, 1.0f})}});
    ui::begin_box(frame, {.width = ui::fixed(80.0f), .height = ui::fixed(50.0f), .position = ui::position_t::absolute, .offset = {50.0f, 40.0f}, .overflow = ui::overflow_t::clip, .style = {.corner_radius = ui::corners(12.0f)}});
    ui::box(frame, {.width = ui::fixed(120.0f), .height = ui::fixed(80.0f), .position = ui::position_t::absolute, .offset = {-10.0f, -10.0f}, .style = {.fill = ui::solid(theme.danger)}});
    ui::end_box(frame);
    ui::end_box(frame);

    // a transform root: rotated and scaled children, a stroke in local units
    static const ui::transform_t rotated = {.scale = {1.2f, 1.2f}, .translation = {18.0f, 10.0f}, .rotation = 0.25f};
    ui::element_t root = ui::begin_box(frame, {.width = ui::fixed(140.0f), .height = ui::fixed(88.0f), .transform = &rotated});
    ui::box(frame, {.width = ui::fixed(70.0f), .height = ui::fixed(36.0f), .style = {.fill = ui::solid(theme.link), .border = ui::solid(theme.text), .border_width = ui::points(2.0f), .corner_radius = ui::corners(6.0f)}});
    ui::box(frame, {.width = ui::fixed(40.0f), .height = ui::fixed(14.0f), .style = {.fill = ui::solid(theme.success)}});
    ui::end_box(frame);
    ui::render_buffer_t local = ui::element_render(frame, root);
    vector2_t diagonal[3] = {{0.0f, 60.0f}, {50.0f, 20.0f}, {110.0f, 60.0f}};
    ui::add_stroke(local, diagonal, 3, {.width = ui::points(3.0f), .join = shapes::join_t::round, .paint = ui::solid(theme.danger)});

    // paths: a star filled solid, a ring under even_odd with a gradient, both cached in the atlas
    ui::element_t canvas = ui::box(frame, {.width = ui::fixed(100.0f), .height = ui::fixed(88.0f), .style = {.fill = ui::solid(theme.background_recessed)}});
    ui::render_buffer_t paths = ui::element_render(frame, canvas);
    shapes::path_t star = {};
    _star(&star, {28.0f, 44.0f}, 24.0f, 10.0f);
    ui::add_path(paths, star, ui::solid(theme.warning));
    shapes::path_free(&star);
    shapes::path_t ring = {};
    shapes::add_circle(&ring, {72.0f, 44.0f}, 22.0f);
    shapes::add_circle(&ring, {72.0f, 44.0f}, 12.0f);
    ui::add_path(paths, ring, ui::gradient(theme.accent, theme.success), shapes::fill_rule_t::even_odd);
    shapes::path_free(&ring);
    // a local clip and transform: a rotated square clipped to a rounded box, over the paths
    ui::clip_push(paths, {4.0f, 4.0f, 40.0f, 30.0f}, ui::corners(8.0f));
    ui::transform_push(paths, {.translation = {24.0f, 19.0f}, .rotation = 0.6f});
    ui::add_rect(paths, {-12.0f, -12.0f, 24.0f, 24.0f}, {.fill = ui::solid({1.0f, 1.0f, 1.0f, 0.7f})});
    ui::transform_pop(paths);
    ui::clip_pop(paths);

    // a scroll container with both tracks, scrolled: the thumbs
    page->scroll_id = ui::id(frame, "scroll");
    ui::begin_box(frame, {.id = "scroll", .width = ui::fixed(140.0f), .height = ui::fixed(88.0f), .overflow = ui::overflow_t::scroll, .scrollbars = true, .style = {.fill = ui::solid(theme.background_recessed), .border = ui::solid(theme.border), .border_width = ui::pixels(1.0f)}});
    for (uint32_t row = 0; row < 12; row++)
    {
        ui::box(frame, {.key = row + 1, .width = ui::fixed(260.0f), .height = ui::fixed(18.0f), .style = {.fill = ui::solid(row % 2 ? theme.surface : theme.surface_hovered)}});
    }
    ui::end_box(frame);

    // opacity: a translucent group over a filled box
    ui::begin_box(frame, {.width = ui::fixed(80.0f), .height = ui::fixed(88.0f), .style = {.fill = ui::solid(theme.surface)}});
    ui::begin_box(frame, {.width = ui::fixed(60.0f), .height = ui::fixed(60.0f), .position = ui::position_t::absolute, .offset = {10.0f, 14.0f}, .style = {.fill = ui::solid(theme.accent), .opacity = ui::points(0.5f)}});
    ui::box(frame, {.width = ui::fixed(30.0f), .height = ui::fixed(30.0f), .position = ui::position_t::absolute, .offset = {20.0f, 20.0f}, .style = {.fill = ui::solid(theme.danger)}});
    ui::end_box(frame);
    ui::end_box(frame);

    ui::end_box(frame);
}

// One paragraph in three colors with a squiggle under the middle word and an underline in a
// paint of its own at its end: a line of code as a highlighter will hand it
// over, which is the whole reason `add_text` takes runs.
static void _declare_text_runs(ui::context_t context, ui::builder_t frame, page_t *page)
{
    const ui::theme_t &theme = page->theme;
    text::context_t atlas = ui::text_context(context);
    ui::element_t canvas = ui::box(frame, {.width = ui::fixed(280.0f), .height = ui::fixed(30.0f), .style = {.fill = ui::solid(theme.background_recessed), .corner_radius = ui::corners(4.0f)}});
    ui::render_buffer_t buffer = ui::element_render(frame, canvas);
    text::text_style_t style = {text::builtin_face(atlas, text::font_t::jetbrains_mono), 15.0f * ui::scale(frame)};
    const char *line = "for (auto misspelt : items)";
    text::paragraph_t paragraph = text::layout(atlas, style, string(line), {}, ui::allocator(context));
    // The tokens are the ones this preset makes visibly different - it is monochrome by design,
    // so `accent` is a grey and would say nothing here.
    const ui::text_run_t runs[4] = {
        {0, 3, ui::solid(theme.warning), ui::text_decoration_t::none, {}},                        // the keyword
        {5, 9, ui::solid(theme.success), ui::text_decoration_t::none, {}},                        // the type
        {10, 18, {}, ui::text_decoration_t::squiggle, ui::solid(theme.danger)},                   // the word the compiler complained about: the base paint under a squiggle of its own
        {21, 26, ui::solid(theme.link), ui::text_decoration_t::underline, ui::solid(theme.error)} // and one underlined in a paint that is neither the base's nor its own
    };
    ui::add_text(buffer, paragraph, {8.0f, 7.0f}, ui::solid(theme.text), runs, PYCO_COUNT_OF(runs));
    text::free_paragraph(&paragraph, ui::allocator(context));
}

// The code editor, which is the one component whose picture is mostly *text*: a .psl document
// with every token kind the theme names in view, its gutter with a breakpoint and a bookmark
// beside the numbers, a folded block with its chevron, the current line's wash, a selection and
// three carets, and a language provider's error and warning - a squiggle under each with its
// mark in the gutter, and one of the two words in the color the provider's semantic token gives
// it, which is a run carrying a paint and a decoration at once - and beside it the three
// treatments a page cannot show any other way: a line wrapped at the width it was given, a
// read-only view (no caret at all) and a disabled one.
// Nothing here reads a clock: the runner pins the frame's time, so the caret is solid, and the
// provider is asked once before the first frame rather than by a delay the pinned time never
// reaches. The scripted provider's struct is above `page_t`, which holds one.

static bool _page_analyse(void *user_data, const pyco::text::analysis_request_t &request)
{
    page_provider_t *provider = (page_provider_t *)user_data;
    pyco::text::analysis_request_t taken = request;
    provider->version = taken.version;
    pyco::text::free_analysis_request(&taken);
    return true;
}

static uint32_t _page_diagnostics(void *user_data, uint64_t document, const pyco::text::diagnostic_t **out, uint64_t *version)
{
    PYCO_UNUSED(document);
    page_provider_t *provider = (page_provider_t *)user_data;
    *out = provider->diagnostics;
    *version = provider->version;
    return provider->version ? provider->diagnostic_count : 0;
}

static uint32_t _page_tokens(void *user_data, uint64_t document, pyco::text::token_layer_t layer, const pyco::text::token_span_t **out, uint64_t *version)
{
    PYCO_UNUSED(document);
    page_provider_t *provider = (page_provider_t *)user_data;
    if (layer != pyco::text::token_layer_t::semantic)
    {
        return 0; // a syntax layer is a parser's, and the lexer colors this page
    }
    *out = provider->semantic;
    *version = provider->version;
    return provider->version ? provider->semantic_count : 0;
}

static const ui::code_marker_t _EDITOR_MARKERS[] = {
    {.kind = ui::code_marker_kind_t::breakpoint, .line = 2}, // on a visible line: a mark on a folded one is hidden with it
    {.kind = ui::code_marker_kind_t::bookmark, .line = 12},
};

// The gutter's other lanes, which are the one thing about them a still picture is the only check
// for: the change bar against the text in its three states - a bar for a line that is there and a
// wedge at the top edge for lines that are not - and an app's own lane left of the numbers, laid
// out in the view's face and truncated to the width it was given, which is what a blame column is.
struct _line_change_t
{
    uint32_t line;
    ui::code_change_t kind;
};
static const _line_change_t _EDITOR_CHANGES[] = {
    {1, ui::code_change_t::added},
    {2, ui::code_change_t::added},
    {9, ui::code_change_t::modified},
    {11, ui::code_change_t::removed},
};
static const _line_change_t _MINIMAP_CHANGES[] = {
    {60, ui::code_change_t::added},
    {61, ui::code_change_t::added},
    {84, ui::code_change_t::modified},
    {120, ui::code_change_t::removed},
    {150, ui::code_change_t::modified},
};

// A table of lines published as change ranges of the document as it is: a line
// added or modified as the whole of its bytes, a removal as an empty range at its line's start.
// `ranges` is the page's own, read where it lies, so it lives as long as the page does.
static ui::code_source_t _publish_line_changes(ui::code_document_t *document, const _line_change_t *lines, uint32_t count, ui::code_change_range_t *ranges)
{
    ui::code_source_t source = ui::add_code_source(document);
    uint64_t version = 0;
    ui::take_code_version(document, source, &version); // the version alone: the ranges are said in the text as it is
    const pyco::text::buffer_t &buffer = document->editor.buffer;
    for (uint32_t index = 0; index < count; index++)
    {
        uint32_t begin = pyco::text::buffer_line_offset(buffer, lines[index].line);
        uint32_t end = lines[index].kind == ui::code_change_t::removed ? begin : pyco::text::buffer_line_offset(buffer, lines[index].line + 1);
        ranges[index] = {begin, end, lines[index].kind, {}};
    }
    ui::publish_code_changes(document, source, version, ranges, count);
    return source;
}

static const char *_editor_blame(void *user_data, uint32_t line)
{
    PYCO_UNUSED(user_data);
    static const char *WHO[] = {"ada 2d", "edin 3w", "ada 2d", "grace 1y", "edin 3w", "grace 1y"};
    return line == 0 ? "grace, an age ago" : WHO[line % PYCO_COUNT_OF(WHO)]; // the first is longer than the lane, so the truncation is in the picture
}

// Sections: rows between the lines that the app owns. Three of them, because
// the three are what the API was shaped around and each proves something a still picture is the
// only check for - a **whole code_editor** inside a pane (a virtual container declared inside
// another one's solve), a deletion hanging **above** its line, and a pane with real controls in
// it. The line numbers jumping over all three is the thing to look at.
static void _declare_section_pane(void *user_data, ui::builder_t frame, const ui::code_section_t &section, rectangle_t area)
{
    page_t *page = (page_t *)user_data;
    const ui::theme_t &theme = ui::theme(frame); // the live tokens, not the copy the page was built with
    PYCO_UNUSED(area);
    if (strcmp(section.id, "peek") == 0)
    {
        ui::begin_box(frame, {.id = "peek",
                              .width = ui::grow(),
                              .height = ui::grow(),
                              .style = {.fill = ui::solid(theme.surface), .border = ui::solid(theme.border), .border_width = ui::pixels(1)},
                              .overflow = ui::overflow_t::clip});
        ui::begin_box(frame, {.id = "bar", .width = ui::grow(), .direction = ui::direction_t::row, .padding = ui::edges(8.0f, 2.0f), .gap = ui::points(6.0f), .align_y = ui::alignment_t::center, .style = {.fill = ui::solid(theme.background_recessed)}});
        ui::icon(frame, ui::builtin_icons(), "file", {.size = 11.0f, .paint = ui::solid(theme.text_muted)});
        ui::text_muted(frame, "lighting.psl");
        ui::end_box(frame);
        ui::code_editor(frame, "definition", &page->code_peek, &page->code_peek_view, {.read_only = true, .no_find = true, .no_line_numbers = true, .height = ui::grow()});
        ui::end_box(frame);
        return;
    }
    if (strcmp(section.id, "removed") == 0)
    {
        color_t ground = theme.editor.change_removed.a > 0.0f ? theme.editor.change_removed : theme.text;
        ground.a *= 0.12f;
        ui::begin_box(frame, {.id = "removed", .width = ui::grow(), .height = ui::grow(), .padding = ui::edges(8.0f, 1.0f), .style = {.fill = ui::solid(ground)}});
        ui::text(frame, "-    float3 light = float3(1.0, 1.0, 1.0);", {.style = {.text = ui::solid(theme.text_muted)}});
        ui::end_box(frame);
        return;
    }
    color_t ground = theme.surface;
    ground.a *= 0.7f;
    ui::begin_box(frame, {.id = "pane",
                          .width = ui::grow(),
                          .height = ui::grow(),
                          .padding = ui::edges(8.0f, 4.0f),
                          .gap = ui::points(2.0f),
                          .style = {.fill = ui::solid(ground), .border = ui::solid(theme.accent), .border_width = ui::pixels(1), .corner_radius = ui::corners(4.0f)}});
    ui::begin_box(frame, {.id = "head", .width = ui::grow(), .direction = ui::direction_t::row, .gap = ui::points(6.0f), .align_y = ui::alignment_t::center});
    ui::icon(frame, ui::builtin_icons(), "info-circle", {.size = 12.0f, .paint = ui::solid(theme.accent)});
    ui::text_muted(frame, "Suggested for this line");
    ui::spacer(frame);
    ui::push_control_size(frame, ui::control_size_t::small);
    page->section_accepted = ui::button(frame, "Accept", {.kind = ui::button_kind_t::primary}) || page->section_accepted;
    PYCO_UNUSED(ui::button(frame, "Cancel"));
    ui::pop_control_size(frame);
    ui::end_box(frame);
    ui::text(frame, "    return float4(color * light, 1.0);", {.style = {.text = ui::solid(theme.syntax.string.a > 0.0f ? theme.syntax.string : theme.text)}});
    ui::end_box(frame);
}

static void _declare_editor_sections_page(ui::builder_t frame, page_t *page)
{
    const ui::theme_t &theme = page->theme;
    ui::begin_box(frame, {.width = ui::grow(), .height = ui::grow(), .gap = ui::points(8.0f), .padding = ui::edges(12.0f, 10.0f), .style = {.fill = ui::solid(theme.background)}});
    ui::text_muted(frame, "code_editor: a peek, a deleted hunk, and a pane with buttons");
    float32_t row = ui::code_row_height(frame);
    ui::code_section_t sections[3] = {};
    sections[0] = {.id = "peek", .line = 4, .side = ui::code_section_side_t::below, .height = row * 6.0f, .declare = _declare_section_pane, .user_data = page};
    sections[1] = {.id = "removed", .line = 5, .side = ui::code_section_side_t::above, .height = row, .declare = _declare_section_pane, .user_data = page};
    sections[2] = {.id = "suggestion", .line = 5, .side = ui::code_section_side_t::below, .height = row * 3.0f, .declare = _declare_section_pane, .user_data = page};
    // The line the suggestion is about, washed: a pane that points at nothing leaves the eye to
    // find the line for itself, and the wash is the app's statement about *where*.
    color_t pointed = theme.warning.a > 0.0f ? theme.warning : theme.accent;
    pointed.a *= 0.14f;
    ui::code_line_wash_t wash = {.line = 5, .paint = ui::solid(pointed)};
    ui::begin_box(frame, {.id = "well", .width = ui::grow(), .height = ui::grow(), .style = {.fill = ui::solid(theme.surface), .border = ui::solid(theme.border), .border_width = ui::pixels(1), .corner_radius = ui::corners(theme.corner_radius)}, .overflow = ui::overflow_t::clip});
    ui::code_editor(frame, "source", &page->code_sections, &page->code_sections_view,
                    {.indent_guides = true, .marker_column = true, .sections = sections, .section_count = PYCO_COUNT_OF(sections), .washes = &wash, .wash_count = 1});
    ui::end_box(frame);
    ui::end_box(frame);
}

// The minimap. Two views, because the strip has two states and only one of
// them is the interesting one: a file that fits on it whole, where nothing slides, and a file long
// enough that the window is a *slice* of it - scrolled into the middle, so the strip shows neither
// the start nor the end of the document and the picture is what says the window moved with it.
//
// A picture is the only check there is for whether a minimap reads as a map, which is why this
// page exists at all: everything about *where* the window sits is arithmetic and is checked
// headlessly in `pyco-base-tests`.
static void _declare_editor_minimap_page(ui::builder_t frame, page_t *page, uint32_t frame_index)
{
    const ui::theme_t &theme = page->theme;
    ui::begin_box(frame, {.width = ui::grow(), .height = ui::grow(), .gap = ui::points(8.0f), .padding = ui::edges(12.0f, 10.0f), .style = {.fill = ui::solid(theme.background)}});
    ui::begin_box(frame, {.id = "row", .width = ui::grow(), .height = ui::grow(), .direction = ui::direction_t::row, .gap = ui::points(10.0f)});

    ui::begin_box(frame, {.id = "short", .width = ui::grow(), .height = ui::grow(), .gap = ui::points(6.0f)});
    ui::text_muted(frame, "floating over the code");
    ui::begin_box(frame, {.id = "well", .width = ui::grow(), .height = ui::grow(), .style = {.fill = ui::solid(theme.surface), .border = ui::solid(theme.border), .border_width = ui::pixels(1), .corner_radius = ui::corners(theme.corner_radius)}, .overflow = ui::overflow_t::clip});
    // The **floating** variant: below full opacity the strip takes no width out of the text, so the
    // code runs under it and it is drawn over - the way the core's own scrollbar track is. A
    // picture is the only check for whether that reads as an overlay rather than as a smear, and
    // the long line here is what it has to be legible over.
    uint64_t small_view = ui::child_id(ui::id(frame, "small"), "view");
    ui::set_scroll_offset(frame, small_view, {0.0, 300.0});
    ui::code_editor(frame, "small", &page->code_long, &page->code_long_small_view,
                    {.indent_guides = true, .highlight_budget = 100000, .minimap = {.enabled = true, .opacity = 0.75f}});
    ui::end_box(frame);
    ui::end_box(frame);

    ui::begin_box(frame, {.id = "long", .width = ui::grow(), .height = ui::grow(), .gap = ui::points(6.0f)});
    ui::text_muted(frame, "changes, carets, a selection");
    ui::begin_box(frame, {.id = "well", .width = ui::grow(), .height = ui::grow(), .style = {.fill = ui::solid(theme.surface), .border = ui::solid(theme.border), .border_width = ui::pixels(1), .corner_radius = ui::corners(theme.corner_radius)}, .overflow = ui::overflow_t::clip});
    // Scrolled into the middle, and set every frame so the picture does not depend on which one
    // it was taken at. The budget is the page's own: the highlighter advances a bounded number of
    // lines a frame, so a page that took its picture before the chain reached the window would
    // record however far a budgeted walk happened to get - which is a flaky golden by
    // construction, not a slow one.
    uint64_t big_view = ui::child_id(ui::id(frame, "big"), "view");
    ui::set_scroll_offset(frame, big_view, {0.0, 1400.0});
    // The changes and the selection are what the strip carries besides the code, and a picture is
    // the only check for whether they read as columns rather than as noise: the changes lead, the
    // diagnostics and the find matches trail, and a selected line is washed across.
    ui::code_editor(frame, "big", &page->code_long, &page->code_long_big_view,
                    {.indent_guides = true,
                     .highlight_budget = 100000,
                     .change_sources = &page->code_long_changes,
                     .change_source_count = 1,
                     .minimap = {.enabled = true, .width = 84.0f}});
    // This view holds the keyboard and the other two do not: its strip's marks and
    // its selection's bands in `selection`, the same selection in the views beside it in
    // `selection_inactive` - both paints in one picture. Gaining the keyboard moves no caret, so the
    // view stays at its scroll though its caret is below the window.
    if (frame_index == 0)
    {
        ui::focus(frame, big_view);
    }
    ui::end_box(frame);
    ui::end_box(frame);

    ui::begin_box(frame, {.id = "wrapped", .width = ui::grow(), .height = ui::grow(), .gap = ui::points(6.0f)});
    ui::text_muted(frame, "wrapped");
    ui::begin_box(frame, {.id = "well", .width = ui::grow(), .height = ui::grow(), .style = {.fill = ui::solid(theme.surface), .border = ui::solid(theme.border), .border_width = ui::pixels(1), .corner_radius = ui::corners(theme.corner_radius)}, .overflow = ui::overflow_t::clip});
    // Wrapping is the one case where the strip's two possible formulations part company: the
    // window is derived from the box rather than taken proportionally from the scroll, and the
    // two are the same number exactly while rows and lines agree. Here they do not, and what
    // says which one is running is where the box sits against the code beside it.
    uint64_t wrapped_view = ui::child_id(ui::id(frame, "wrapped source"), "view");
    ui::set_scroll_offset(frame, wrapped_view, {0.0, 900.0});
    ui::code_editor(frame, "wrapped source", &page->code_long, &page->code_long_wrapped_view,
                    {.wrap = true, .highlight_budget = 100000, .minimap = {.enabled = true, .width = 60.0f}});
    ui::end_box(frame);
    ui::end_box(frame);

    ui::end_box(frame);
    ui::end_box(frame);
}

static void _declare_editor_page(ui::builder_t frame, page_t *page, uint32_t frame_index)
{
    const ui::theme_t &theme = page->theme;
    ui::begin_box(frame, {.width = ui::grow(), .height = ui::grow(), .gap = ui::points(8.0f), .padding = ui::edges(12.0f, 10.0f), .style = {.fill = ui::solid(theme.background)}});
    ui::begin_box(frame, {.id = "top", .width = ui::grow(), .height = ui::grow(), .direction = ui::direction_t::row, .gap = ui::points(10.0f)});

    ui::begin_box(frame, {.id = "main", .width = ui::grow(), .height = ui::grow(), .gap = ui::points(6.0f)});
    ui::text_muted(frame, "code_editor: .psl, folded, three carets");
    ui::begin_box(frame, {.id = "well", .width = ui::grow(), .height = ui::grow(), .style = {.fill = ui::solid(theme.surface), .border = ui::solid(theme.border), .border_width = ui::pixels(1), .corner_radius = ui::corners(theme.corner_radius)}, .overflow = ui::overflow_t::clip});
    uint64_t view = ui::child_id(ui::id(frame, "source"), "view");
    ui::code_gutter_lane_t blame = {};
    blame.id = "blame";
    blame.width = 62.0f;
    blame.side = ui::code_lane_side_t::leading;
    blame.text = _editor_blame;
    blame.interactive = true;
    ui::code_editor(frame, "source", &page->code, &page->code_view,
                    {.folding = true,
                     .indent_guides = true,
                     .whitespace = true,
                     .markers = _EDITOR_MARKERS,
                     .marker_count = PYCO_COUNT_OF(_EDITOR_MARKERS),
                     .marker_column = true,
                     .change_sources = &page->code_changes,
                     .change_source_count = 1,
                     .lanes = &blame,
                     .lane_count = 1});
    // The keyboard is handed to this view **after** the find strip below has opened:
    // the strip's query asks for it on frame 1, and a request made in the same frame as that one
    // would be the earlier of the two and lose. So the view asks on frame 2 and frame 3 is drawn
    // with it holding the keyboard - the carets, the focused gutter number, the word highlight and
    // the selections in `selection` - beside the strip, still open, whose current match is a
    // selection in a view without the keyboard and is drawn in `selection_inactive`.
    if (frame_index == 2)
    {
        ui::focus(frame, view);
    }
    ui::end_box(frame);
    ui::end_box(frame);

    ui::begin_box(frame, {.id = "side", .width = ui::fixed(210.0f), .height = ui::grow(), .gap = ui::points(6.0f)});
    ui::text_muted(frame, "wrap");
    ui::begin_box(frame, {.id = "wrapped", .width = ui::grow(), .height = ui::fixed(96.0f), .style = {.fill = ui::solid(theme.surface), .border = ui::solid(theme.border), .border_width = ui::pixels(1)}, .overflow = ui::overflow_t::clip});
    ui::code_editor(frame, "wrapped", &page->code_wrapped, &page->code_wrapped_view, {.wrap = true, .no_line_numbers = true});
    ui::end_box(frame);
    ui::text_muted(frame, "read-only");
    ui::begin_box(frame, {.id = "readonly", .width = ui::grow(), .height = ui::fixed(84.0f), .style = {.fill = ui::solid(theme.surface), .border = ui::solid(theme.border), .border_width = ui::pixels(1)}, .overflow = ui::overflow_t::clip});
    ui::code_editor(frame, "readonly", &page->code_readonly, &page->code_readonly_view, {.read_only = true});
    ui::end_box(frame);
    ui::text_muted(frame, "disabled");
    ui::begin_box(frame, {.id = "disabled", .width = ui::grow(), .height = ui::fixed(84.0f), .style = {.fill = ui::solid(theme.surface), .border = ui::solid(theme.border), .border_width = ui::pixels(1)}, .overflow = ui::overflow_t::clip});
    ui::code_editor(frame, "disabled", &page->code_disabled, &page->code_disabled_view, {.disabled = true});
    ui::end_box(frame);
    ui::end_box(frame);
    ui::end_box(frame); // the top row

    // The find strip over its own document, across the page: the query field with the keyboard
    // and its text selected, every match lit and the one the person is on lit differently, a
    // bracket pair boxed around the caret, and the guides and whitespace marks under them.
    ui::text_muted(frame, "find: the strip, the matches, the current one, a bracket pair");
    ui::begin_box(frame, {.id = "found", .width = ui::grow(), .height = ui::fixed(136.0f), .style = {.fill = ui::solid(theme.surface), .border = ui::solid(theme.border), .border_width = ui::pixels(1)}, .overflow = ui::overflow_t::clip});
    ui::code_editor(frame, "found", &page->code_found, &page->code_found_view, {.indent_guides = true, .whitespace = true});
    if (frame_index == 0)
    {
        ui::run_code_command(&page->code_found_view, ui::code_command_t::find); // as a Find item in a menu would, and seeded the same way
    }
    ui::end_box(frame);

    ui::end_box(frame);
}

// The layers page. Three floating layers over one editor, which are the three
// things a language provider opens and the three a still picture is the only check for: the
// completion list with its filtered rows and the matched characters lit, a hover tooltip over the
// word the pointer is resting on, and a signature tooltip above the caret with the active
// parameter lit. Nothing here reads a clock either - the runner drives the frame's time, so the
// hover's dwell is reached at a moment the page decides rather than one the machine does.
static bool _layers_hover(void *user_data, uint64_t document, uint32_t at, pyco::text::hover_t *out, uint64_t *version, allocator_t *scratch)
{
    PYCO_UNUSED(document);
    PYCO_UNUSED(scratch);
    page_provider_t *provider = (page_provider_t *)user_data;
    *version = provider->version;
    // One word, so the picture is the same wherever the pointer happens to land inside it - asked
    // and answered in bytes of the text, which the page wrote and so knows.
    if (at < provider->hover_line_begin || at >= provider->hover_line_end)
    {
        return false;
    }
    out->begin = provider->hover_begin; // `view_projection`, where the pointer is staged
    out->end = provider->hover_end;
    out->text = string("float4x4 view_projection\n\nuniform frame, offset 0, 64 byte(s)");
    return true;
}

static bool _layers_signature(void *user_data, uint64_t document, uint32_t at, pyco::text::signature_t *out, uint64_t *version, allocator_t *scratch)
{
    PYCO_UNUSED(document);
    PYCO_UNUSED(at);
    PYCO_UNUSED(scratch);
    page_provider_t *provider = (page_provider_t *)user_data;
    *version = provider->version;
    out->text = string("mix(float4 a, float4 b, float t)");
    out->parameter_count = 3;
    out->parameters[0] = {{0, 4}, {0, 12}};
    out->parameters[1] = {{0, 14}, {0, 22}};
    out->parameters[2] = {{0, 24}, {0, 31}};
    out->active_parameter = 1; // the second: a picture of the middle one lit says more than the first
    return true;
}

static const char *_LAYERS_COMPLETIONS[] = {"saturate", "smoothstep", "step", "sample", "sample_level"};

static uint32_t _layers_completions(void *user_data, uint64_t document, uint32_t at, string_t prefix, pyco::text::completion_t *out, uint32_t capacity, uint64_t *version,
                                    allocator_t *scratch)
{
    PYCO_UNUSED(document);
    PYCO_UNUSED(at);
    PYCO_UNUSED(prefix);
    PYCO_UNUSED(scratch);
    page_provider_t *provider = (page_provider_t *)user_data;
    *version = provider->version;
    uint32_t count = minimum((uint32_t)PYCO_COUNT_OF(_LAYERS_COMPLETIONS), capacity);
    for (uint32_t index = 0; index < count; index++)
    {
        out[index] = {};
        out[index].label = string(_LAYERS_COMPLETIONS[index]);
        out[index].detail = string(index < 3 ? "float" : "float4");
        out[index].kind = index < 3 ? pyco::text::completion_kind_t::function : pyco::text::completion_kind_t::method;
    }
    return count;
}

// The lines a range style draws with the text, one to a line so each is seen on
// its own: the three underlines, a strike-through, and the two on one run - drawn from the face's
// own metrics, which a still picture is the only check for.
static void _declare_editor_lines_page(ui::builder_t frame, page_t *page)
{
    const ui::theme_t &theme = page->theme;
    ui::begin_box(frame, {.width = ui::grow(), .height = ui::grow(), .gap = ui::points(8.0f), .padding = ui::edges(12.0f, 10.0f), .style = {.fill = ui::solid(theme.background)}});
    ui::text_muted(frame, "an app's range styles drawn with the text: three underlines and a strike-through");
    ui::begin_box(frame, {.id = "well", .width = ui::grow(), .height = ui::grow(), .style = {.fill = ui::solid(theme.surface), .border = ui::solid(theme.border), .border_width = ui::pixels(1)}, .overflow = ui::overflow_t::clip});
    ui::code_editor(frame, "lines", &page->code_lines, &page->code_lines_view, {.no_current_line = true, .style_sources = &page->code_lines_source, .style_source_count = 1});
    ui::end_box(frame);
    ui::end_box(frame);
}

// **The editor's grid**, from the vendored faces only - JetBrains Mono, the Noto Sans JP subset and the
// Noto Color Emoji subset behind it, no system: each row ends in a bar at column 7, so a bar out of line is a glyph that
// took the wrong number of columns. What the picture checks that no case can: the glyphs centred in their cells, an emoji
// held inside its two, ① drawn past its one, and the guides and the strip's columns beside the text.
static void _declare_editor_grid_page(ui::context_t context, ui::builder_t frame, page_t *page)
{
    const ui::theme_t &theme = page->theme;
    text::context_t atlas = ui::text_context(context);
    if (!handle_equals(page->grid_context.handle, atlas.handle))
    {
        text::face_t japanese = text::load_face(atlas, page->assets->japanese_bytes, page->assets->japanese_size);
        text::set_fallback(atlas, text::builtin_face(atlas, text::font_t::jetbrains_mono), japanese);
        text::set_fallback(atlas, japanese, text::load_face(atlas, page->assets->emoji_bytes, page->assets->emoji_size));
        page->grid_context = atlas;
    }
    ui::begin_box(frame, {.width = ui::grow(), .height = ui::grow(), .gap = ui::points(8.0f), .padding = ui::edges(12.0f, 10.0f), .style = {.fill = ui::solid(theme.background)}});
    ui::text_muted(frame, "the editor on its cells: every bar in one column");
    ui::begin_box(frame, {.id = "well", .width = ui::grow(), .height = ui::grow(), .style = {.fill = ui::solid(theme.surface), .border = ui::solid(theme.border), .border_width = ui::pixels(1)}, .overflow = ui::overflow_t::clip});
    ui::code_editor(frame, "grid", &page->code_grid, &page->code_grid_view, {.no_current_line = true, .indent_guides = true, .minimap = {.enabled = true, .width = 60.0f}});
    ui::end_box(frame);
    ui::end_box(frame);
}

// Others' carets, each with its tag shown: steady carets in their own paints, a
// selection washed under the text, and the three places a tag can stand - half above its row, inside
// the first visible row, and slid left to end where the text area does.
// The markup pages: a markdown text with no lexer, colored by its provider's syntax layer alone - a heading,
// emphasis, strong, a link and where it goes, inline code and a quote, each in its preset's color, and the marks
// round them (`#`, `*`, brackets, a backtick, `>`, a list's marker, a rule) in `punctuation`'s.
static bool _markup_analyse(void *user_data, const pyco::text::analysis_request_t &request)
{
    markup_provider_t *provider = (markup_provider_t *)user_data;
    pyco::text::analysis_request_t taken = request;
    provider->version = taken.version;
    pyco::text::free_analysis_request(&taken);
    return true;
}

static uint32_t _markup_tokens(void *user_data, uint64_t document, pyco::text::token_layer_t layer, const pyco::text::token_span_t **out, uint64_t *version)
{
    PYCO_UNUSED(document);
    markup_provider_t *provider = (markup_provider_t *)user_data;
    if (layer != pyco::text::token_layer_t::syntax)
    {
        return 0;
    }
    *out = provider->spans;
    *version = provider->version;
    return provider->version ? provider->span_count : 0;
}

// One span over the next `piece` at or after `from` in `text`: -> the offset after it.
static uint32_t _markup_mark(markup_provider_t *provider, const char *text, uint32_t from, const char *piece, pyco::text::token_kind_t kind)
{
    const char *at = strstr(text + from, piece);
    if (!at || provider->span_count == PYCO_COUNT_OF(provider->spans))
    {
        return from;
    }
    uint32_t begin = (uint32_t)(at - text);
    uint32_t end = begin + (uint32_t)strlen(piece);
    provider->spans[provider->span_count++] = {begin, end, kind, 0};
    return end;
}

static void _declare_editor_markup_page(ui::builder_t frame, page_t *page)
{
    const ui::theme_t &theme = ui::theme(frame); // the context's: the light page set its own
    ui::begin_box(frame, {.width = ui::grow(), .height = ui::grow(), .gap = ui::points(8.0f), .padding = ui::edges(12.0f, 10.0f), .style = {.fill = ui::solid(theme.background)}});
    ui::text_muted(frame, "markup's colors, from a provider's syntax layer alone");
    ui::begin_box(frame, {.id = "well", .width = ui::grow(), .height = ui::grow(), .style = {.fill = ui::solid(theme.surface), .border = ui::solid(theme.border), .border_width = ui::pixels(1)}, .overflow = ui::overflow_t::clip});
    ui::code_editor(frame, "markup", &page->code_markup, &page->code_markup_view, {.no_current_line = true});
    ui::end_box(frame);
    ui::end_box(frame);
}

static void _declare_editor_remote_page(ui::builder_t frame, page_t *page)
{
    const ui::theme_t &theme = page->theme;
    ui::begin_box(frame, {.width = ui::grow(), .height = ui::grow(), .gap = ui::points(8.0f), .padding = ui::edges(12.0f, 10.0f), .style = {.fill = ui::solid(theme.background)}});
    ui::text_muted(frame, "others' carets, steady, with their name tags");
    ui::begin_box(frame, {.id = "well", .width = ui::grow(), .height = ui::grow(), .style = {.fill = ui::solid(theme.surface), .border = ui::solid(theme.border), .border_width = ui::pixels(1)}, .overflow = ui::overflow_t::clip});
    ui::code_remote_caret_t remote[3] = {
        {page->code_remote_sets[0], "Ada", ui::solid({0.90f, 0.55f, 0.20f, 1.0f}), true},
        {page->code_remote_sets[1], "Claude Agent", ui::solid({0.55f, 0.35f, 0.95f, 1.0f}), true},
        {page->code_remote_sets[2], "Lin", ui::solid({0.25f, 0.70f, 0.55f, 1.0f}), true},
    };
    ui::code_editor(frame, "remote", &page->code_remote, &page->code_remote_view, {.no_current_line = true, .remote_carets = remote, .remote_caret_count = 3});
    ui::end_box(frame);
    ui::end_box(frame);
}

static void _declare_editor_layers_page(ui::builder_t frame, page_t *page, uint32_t frame_index)
{
    const ui::theme_t &theme = page->theme;
    ui::begin_box(frame, {.width = ui::grow(), .height = ui::grow(), .gap = ui::points(8.0f), .padding = ui::edges(12.0f, 10.0f), .style = {.fill = ui::solid(theme.background)}});
    ui::text_muted(frame, "a language provider's three layers: the completion list, a hover, a signature");
    ui::begin_box(frame, {.id = "well", .width = ui::grow(), .height = ui::grow(), .style = {.fill = ui::solid(theme.surface), .border = ui::solid(theme.border), .border_width = ui::pixels(1)}, .overflow = ui::overflow_t::clip});
    ui::code_editor(frame, "layers", &page->code_layers, &page->code_layers_view, {.indent_guides = true});
    // Where `view_projection` is on screen, from the same arithmetic the view places it with -
    // the face's row height and one monospace advance over the view's own corner - so the staging
    // follows the layout rather than a pair of numbers that drift the moment a token changes.
    {
        pyco::text::context_t text = ui::text_context(ui::context(frame));
        pyco::text::text_style_t style = {};
        style.face = pyco::text::builtin_face(text, pyco::text::font_t::jetbrains_mono);
        style.pixel_size = ui::font_size(frame) * ui::scale(frame);
        pyco::text::face_metrics_t metrics = pyco::text::metrics(text, style.face, style.pixel_size);
        float32_t row = (metrics.ascent + metrics.descent + metrics.line_gap) / ui::scale(frame);
        float32_t advance = pyco::text::measure(text, style, string("0")).x / ui::scale(frame);
        float32_t gutter = 16.0f + 2.0f * advance; // two digits of line number: the document is fourteen lines long
        ui::element_result_t solved = ui::element_result(frame, ui::child_id(ui::id(frame, "layers"), "view"));
        // Line 2, inside `view_projection`, which begins at column 30.
        page->hover_at = _window_point(frame, {solved.rectangle.x + (gutter + 6.0f + 36.0f * advance) * ui::scale(frame), solved.rectangle.y + 2.5f * row * ui::scale(frame)});
    }
    if (frame_index == 0)
    {
        ui::focus(frame, ui::child_id(ui::id(frame, "layers"), "view"));
    }
    // The three doors an app's menu items use, and the only way a headless run opens any of them:
    // it can neither hold a chord nor rest a pointer. The hover is the pointer's, though - it is
    // staged with a real one in `_run_page`, because the dwell is the thing being pictured.
    if (frame_index == 1)
    {
        ui::run_code_command(&page->code_layers_view, ui::code_command_t::trigger_completion);
        ui::run_code_command(&page->code_layers_view, ui::code_command_t::trigger_signature);
    }
    ui::end_box(frame);
    ui::end_box(frame);
}

// ---- the charts pages -----------------------------------------------------------
// Every number here comes from a fixed seed and the time axis is pinned to a chosen instant with
// a chosen UTC offset. A golden image must never read the clock nor anything else the machine
// answers differently tomorrow: the dates page learned that the hard way, when a today marker
// read from the clock passed on the day the PNG was recorded and failed the next morning.
static uint32_t _chart_next(uint32_t *state)
{
    *state = *state * 1664525u + 1013904223u;
    return *state;
}

static float32_t _chart_unit(uint32_t *state)
{
    return (float32_t)(_chart_next(state) % 10000u) / 10000.0f;
}

static void _chart_fill(page_t *page)
{
    if (page->chart_data_ready)
    {
        return;
    }
    page->chart_data_ready = true;
    uint32_t state = 20260913u;
    int64_t start = 0;
    if (!date_time_to_epoch({.year = 2026, .month = 1, .day = 1}, &start))
    {
        return; // no instant for the date: no series (a date int64 nanoseconds cannot hold - this one always has one)
    }
    float32_t walk = 45.0f;
    for (uint32_t index = 0; index < 96; index++)
    {
        float32_t t = (float32_t)index / 95.0f;
        page->chart_x[index] = t * 10.0f;
        page->chart_a[index] = sinf(t * 6.2831853f) * 28.0f + 50.0f;
        page->chart_b[index] = cosf(t * 4.0f) * 18.0f + 44.0f;
        walk += (_chart_unit(&state) - 0.48f) * 7.0f;
        page->chart_c[index] = walk;
        page->chart_times[index] = start + (int64_t)index * 12ll * 3600ll * 1000000000ll; // twelve-hourly over 48 days
        page->chart_over_time[index] = 100.0f + sinf(t * 7.0f) * 22.0f + _chart_unit(&state) * 6.0f;
    }
    for (uint32_t index = 0; index < 7; index++)
    {
        page->chart_bar_values[index] = 20.0f + _chart_unit(&state) * 55.0f;
        page->chart_bar_second[index] = 12.0f + _chart_unit(&state) * 35.0f;
    }
    for (uint32_t index = 0; index < 160; index++)
    {
        page->chart_scatter_x[index] = _chart_unit(&state) * 10.0f;
        page->chart_scatter_y[index] = page->chart_scatter_x[index] * 3.5f + _chart_unit(&state) * 30.0f;
        page->chart_scatter_size[index] = _chart_unit(&state);
    }
    for (uint32_t index = 0; index < 120; index++)
    {
        page->chart_spread[index] = (_chart_unit(&state) + _chart_unit(&state) + _chart_unit(&state) + _chart_unit(&state)) * 25.0f;
    }
    float32_t price = 100.0f;
    for (uint32_t index = 0; index < 48; index++)
    {
        float32_t open = price;
        price += (_chart_unit(&state) - 0.46f) * 8.0f;
        page->chart_open[index] = open;
        page->chart_close[index] = price;
        page->chart_high[index] = (open > price ? open : price) + _chart_unit(&state) * 2.5f;
        page->chart_low[index] = (open < price ? open : price) - _chart_unit(&state) * 2.5f;
    }
    for (uint32_t index = 0; index < 6 * 10; index++)
    {
        uint32_t row = index / 10;
        uint32_t column = index % 10;
        page->chart_heat_values[index] = sinf((float32_t)column * 0.6f) * 28.0f + cosf((float32_t)row * 0.8f) * 18.0f + 50.0f;
    }
    for (uint32_t index = 0; index < 5; index++)
    {
        page->chart_shares[index] = 6.0f + _chart_unit(&state) * 34.0f;
    }
    for (uint32_t row = 0; row < 25; row++)
    {
        for (uint32_t column = 0; column < 25; column++)
        {
            float32_t x = ((float32_t)column - 12.0f) * 0.42f;
            float32_t y = ((float32_t)row - 12.0f) * 0.42f;
            float32_t r = sqrtf(x * x + y * y) + 0.0001f;
            page->chart_surface_values[row * 25 + column] = sinf(r * 2.0f) / r * 2.2f;
        }
    }
    for (uint32_t index = 0; index < 220; index++)
    {
        page->chart_cloud_x[index] = _chart_unit(&state) * 10.0f;
        page->chart_cloud_y[index] = _chart_unit(&state) * 10.0f;
        page->chart_cloud_z[index] = sinf((float32_t)index * 0.08f) * 3.0f + _chart_unit(&state) * 3.0f;
    }
    for (uint32_t index = 0; index < 36; index++)
    {
        uint32_t row = index / 6;
        uint32_t column = index % 6;
        page->chart_field_values[index] = 2.0f + sinf((float32_t)column) * 1.8f + cosf((float32_t)row * 0.7f) * 1.4f;
    }
}

static void _chart_card(ui::builder_t frame, const char *name, page_t *page)
{
    ui::begin_box(frame, {.id = name,
                          .direction = ui::direction_t::column,
                          .width = ui::grow(),
                          .height = ui::grow(),
                          .padding = ui::edges(8.0f, 6.0f),
                          .style = {.fill = ui::solid(page->theme.background_raised),
                                    .border = ui::solid(page->theme.border),
                                    .border_width = ui::pixels(1),
                                    .corner_radius = ui::corners(page->theme.corner_radius)}});
}

// ---- the motion page -----------------------------------------------------------
// The one page in this file drawn while things are still moving. Every other page runs with
// `motion_scale` 0 - a golden image must never read the clock, and an animation is a clock by
// another name - so this one takes the opposite route and makes the clock a *constant*: the
// runner pins `_set_time` to a fixed value per frame, so every duration divides an exact number
// of exact steps and the picture is a function of the frame count alone.
//
// Five things, each of which a headless case can only check as a number and only a picture can
// check as a drawing:
//
//   - a control between two states, which is a color that is in neither `by_state` entry
//   - a layer part-way through its entrance: faded, scaled about its anchor's corner, **and its
//     rows still padded** - the case that would have caught the transform-root origin
//   - a `revealed()` height, whose whole point is that the content inside is laid out at its
//     natural size and clipped rather than squashed, which only a picture distinguishes
//   - a string measured whole and drawn in part, with a soft edge over its last few graphemes
//   - an element easing into the place the solve gave it, its subtree and its fill along with it
//
// The eased scroll is deliberately not here. Mid-flight it is a scroll offset like any other, and
// `test_ui_scroll_motion` checks the number exactly; a picture of it would be a picture of a
// container scrolled a bit.
// **A control's ramp alone, mid-flight** - and what it is for is not its
// picture. A ramp of color moves nothing the next frame reads, so nothing but its own asking
// brings its next step: it is the one kind of clock a missing asking of which the settle cannot
// hide. The page ends with the ramp two steps along and its context asking for the next frame,
// so the runner's double does not run on it and the page asks nothing but its golden. With the
// asking taken out of `animated_state`, the context says it needs no frame; the double then runs
// - the same declaration, a frame's time on - the ramp steps, and the double's buffer is not the
// frame before's: the suite fails at the invariant with no check of this page's own. Every other
// page runs with motion off, and the motion page has a layer's entrance and a placement in
// flight to its last frame, each of which moves the solve: neither has a frame to see it in.
static void _declare_ramp_page(ui::builder_t frame, page_t *page, uint32_t frame_index)
{
    ui::begin_box(frame, {.width = ui::grow(), .height = ui::grow(), .padding = ui::edges(14.0f, 12.0f), .style = {.fill = ui::solid(page->theme.background)}});
    // Under a forced `hovered` from its first frame on, with the button inside it only from the
    // third: the tree is one shape through every frame the ramp runs in, so that the ramp is the
    // only thing in flight. A control appearing is in the state it is in, so it is declared at
    // rest first and the state arrives after.
    bool ramping = frame_index >= 2;
    ui::push_forced_state(frame, ramping ? ui::control_state_t::hovered : ui::control_state_t::normal);
    ui::button(frame, "A ramp, alone", {.kind = ui::button_kind_t::secondary, .width = 140.0f});
    ui::pop_forced_state(frame);
    ui::end_box(frame);
}

static void _declare_motion_page(ui::builder_t frame, page_t *page, uint32_t frame_index)
{
    const ui::theme_t &theme = page->theme;
    ui::begin_box(frame, {.width = ui::grow(),
                          .height = ui::grow(),
                          .direction = ui::direction_t::row,
                          .gap = ui::points(16.0f),
                          .padding = ui::edges(14.0f, 12.0f),
                          .style = {.fill = ui::solid(theme.background)}});

    ui::begin_box(frame, {.id = "left", .width = ui::fixed(280.0f), .gap = ui::points(10.0f)});

    // A control mid-ramp. The state has to *change* under it, because a control appearing is in
    // the state it is in and not ramping into it - so the first frames are declared plain and the
    // forced state arrives after, leaving the rest of the run as the ramp. The three buttons are
    // the same widget at three phases, one frame apart, which is what makes the ramp legible in a
    // still picture: they are a strip of film rather than one moment.
    ui::text(frame, "A control between two states", {.style = {.text = ui::solid(theme.text_muted)}});
    ui::begin_box(frame, {.id = "ramp", .width = ui::grow(), .direction = ui::direction_t::row, .gap = ui::points(8.0f)});
    for (uint32_t step = 0; step < 3; step++)
    {
        // Each starts its ramp on a different frame, so at the frame this page is pictured at
        // they are at three different points along one curve.
        bool ramping = frame_index >= 1 + step * 2;
        if (ramping)
        {
            ui::push_forced_state(frame, ui::control_state_t::hovered);
        }
        ui::button(frame, ui::format(frame, "Step %u", step + 1), {.kind = ui::button_kind_t::secondary, .width = 82.0f});
        if (ramping)
        {
            ui::pop_forced_state(frame);
        }
    }
    ui::end_box(frame);

    // A revealed() height: solved as fit, occupying a fraction of it, clipping. The fraction is
    // stated rather than animated, because what wants picturing is the *extent*, not the clock -
    // the content inside is laid out at its natural width and height and cut, which is the whole
    // difference from a fixed height that squashes. The well behind it shows where the natural
    // size ends, so the picture says how much is being held back.
    ui::spacer(frame, 4.0f);
    ui::text(frame, "revealed(0.55): cut, never squashed", {.style = {.text = ui::solid(theme.text_muted)}});
    ui::begin_box(frame, {.id = "accordion",
                          .width = ui::grow(),
                          .height = ui::revealed(0.55f),
                          .padding = ui::edges(10.0f, 8.0f),
                          .gap = ui::points(6.0f),
                          .style = {.fill = ui::solid(theme.surface), .corner_radius = ui::corners(theme.corner_radius)}});
    ui::text(frame, "The section's own content, laid out at the size it would have had if it were open the whole way - so the words never re-break as it opens.",
             {.wrap = text::wrap_t::word, .width = ui::grow()});
    ui::button(frame, "Inside the fold", {.kind = ui::button_kind_t::secondary});
    ui::end_box(frame);

    // A string measured whole and drawn in part, with a soft edge. The box around it is the size
    // of the *whole* string, which is the point: a typewriter effect that grew its box each frame
    // would reflow everything beside it.
    ui::spacer(frame, 4.0f);
    ui::text(frame, "A string drawn in part", {.style = {.text = ui::solid(theme.text_muted)}});
    ui::begin_box(frame, {.id = "dialogue",
                          .width = ui::grow(),
                          .padding = ui::edges(10.0f, 8.0f),
                          .style = {.fill = ui::solid(theme.surface), .corner_radius = ui::corners(theme.corner_radius)}});
    ui::text(frame, "The box is the whole string's, and always was. Only the glyphs arrive.",
             {.wrap = text::wrap_t::word, .width = ui::grow(), .reveal = ui::points(0.62f), .reveal_fade = ui::points(4.0f)});
    ui::end_box(frame);

    // A fill arriving from **nothing**, which is the case a blend gets wrong quietly. A rest fill
    // of `color_t{}` is transparent *black*, so a blend that interpolated straight alpha gave the
    // hover color at half brightness as well as half alpha, and the middle of the ramp
    // composited darker than the page behind it - a dark dip on the way in, on every list row in
    // the library. Premultiplied, the color holds and only the alpha moves. The three rows are
    // the same ramp two frames apart, so the picture is the *shape* of the fade: if it ever goes
    // through black again, the middle row is the one that says so.
    ui::spacer(frame, 4.0f);
    ui::text(frame, "A fill arriving from nothing", {.style = {.text = ui::solid(theme.text_muted)}});
    static const char *FADING[3] = {"fade one", "fade two", "fade three"};
    const color_t BY_STATE[ui::CONTROL_STATE_COUNT] = {{}, theme.surface_hovered, theme.surface_active, {}, {}};
    // On a `surface` well, which is where a list row lives - and which is the only ground the
    // fade reads against: `surface_hovered` is a few percent off the *surface*, so over the page
    // background the whole ramp would be two values wide and the picture would say nothing.
    ui::begin_box(frame, {.id = "fading",
                          .width = ui::grow(),
                          .gap = ui::points(3.0f),
                          .padding = ui::edges(4.0f),
                          .style = {.fill = ui::solid(theme.surface), .corner_radius = ui::corners(theme.corner_radius)}});
    for (uint32_t step = 0; step < 3; step++)
    {
        uint64_t row = ui::id(frame, FADING[step]);
        ui::control_state_t state = frame_index >= 1 + step * 2 ? ui::control_state_t::hovered : ui::control_state_t::normal;
        color_t fill = ui::blend_color(ui::animated_state(frame, row, state), BY_STATE);
        ui::begin_box(frame, {.id = FADING[step],
                              .width = ui::grow(),
                              .height = ui::fixed(24.0f),
                              .padding = ui::edges(8.0f, 0.0f),
                              .align_y = ui::alignment_t::center,
                              .style = {.fill = ui::solid(fill), .corner_radius = ui::corners(theme.corner_radius)}});
        ui::text(frame, FADING[step], {.style = {.text = ui::solid(theme.text)}});
        ui::end_box(frame);
    }
    ui::end_box(frame);
    ui::end_box(frame); // left

    ui::begin_box(frame, {.id = "right", .width = ui::grow(), .gap = ui::points(10.0f)});

    // A layer part-way through its entrance: opened in the run's second frame - beside the first
    // of the ramps, which begins there - and pictured five frames later, so it is drawn faded and
    // scaled about its anchor's corner. Its rows carry the sheet's
    // padding while it arrives, which is the thing to look at - a transform root laid its children
    // flush against its own corner once, and this is the picture of it not doing that.
    ui::text(frame, "A layer arriving", {.style = {.text = ui::solid(theme.text_muted)}});
    ui::button(frame, "Format", {.kind = ui::button_kind_t::secondary});
    if (frame_index == 1)
    {
        ui::open_popup(frame, "format menu");
    }
    if (ui::begin_popup(frame, "format menu"))
    {
        ui::menu_item(frame, "Bold", "Cmd B");
        ui::menu_item(frame, "Italic", "Cmd I");
        ui::menu_separator(frame);
        ui::menu_item(frame, "Clear formatting");
        ui::end_popup(frame);
    }

    // An element easing into the place the solve gave it. The chip's place in the well flips on a
    // frame partway through the run, so it is pictured **between** the two - drawn at an offset
    // the solve applies to its position before its children are placed, which is what carries its
    // fill and its label along with it and what makes the pointer hit it where it is drawn.
    //
    // A chip on a track rather than two rows swapping places, which is what this was first: two
    // adjacent rows that trade places *cross*, so for most of the travel they are drawn on top of
    // one another and the picture shows one row and a sliver. That is an honest drawing of a
    // reorder and a useless golden. The mechanism is the same either way; the difference is only
    // whether a person can see it.
    ui::spacer(frame, 116.0f); // the menu is a layer and takes no room, so the space under it is reserved by hand
    ui::text(frame, "Easing into the place the solve gave it", {.style = {.text = ui::solid(theme.text_muted)}});
    ui::begin_box(frame, {.id = "track",
                          .width = ui::grow(),
                          .height = ui::fixed(46.0f),
                          .padding = ui::edges(8.0f),
                          .style = {.fill = ui::solid(theme.background_recessed), .corner_radius = ui::corners(theme.corner_radius)}});
    ui::begin_box(frame, {.id = "chip",
                          .width = ui::fixed(94.0f),
                          .height = ui::grow(),
                          .position = ui::position_t::absolute,
                          .offset = {frame_index >= 3 ? 168.0f : 0.0f, 0.0f},
                          .padding = ui::edges(10.0f, 0.0f),
                          .align_y = ui::alignment_t::center,
                          .motion = {.enabled = true, .duration = ui::points(0.5f)},
                          .style = {.fill = ui::solid(theme.accent), .corner_radius = ui::corners(theme.corner_radius)}});
    ui::text(frame, "In flight", {.style = {.text = ui::solid(theme.text_on_accent)}});
    ui::end_box(frame);
    ui::end_box(frame);
    ui::end_box(frame); // right
    ui::end_box(frame);
}

// the curve editor. What a still picture is the only check for here is the half
// a headless case cannot reach - the *shape* of the line between the points, which is the whole
// product of the tangent modes; a selected mark against an unselected one, which is a color and a
// ring and not a number; the stalks, which exist only for a selected point with a `free` side; and
// the two curves faded behind an active one, which is what an RGB tone editor looks like.
//
// Every panel is a different set of modes on purpose, because the modes are the type: a tone curve
// is every point `automatic`, an easing is two `free` handles, and a step is `constant`.
// the histogram and the levels. What only a picture checks here is the overlay's
// **mix** - three channels at HISTOGRAM_OVERLAY_OPACITY crossing, which is a color and not a
// number - the three handle marks under the strip (filled, hollow, filled), the clipping wedges,
// a control showing a channel's own histogram and numbers under its own dropdown, and the backdrop
// sitting *behind* a curve editor's grid, which is what makes Photoshop's Curves this editor with
// `square`, `lock_ends` and a histogram and no code of its own.
// The ribbons page's shapes, and what `_check_ribbons` reads back of each. A ring's and a fan's
// centre sit on a pixel centre and their 512 sides include the horizontal, vertical and diagonal
// ones, so the shared sides pass exactly through pixel centres - the tie a watertight edge has to
// give to exactly one of its two quads; the first band's sides are all on pixel centres too.
enum class ribbon_shape_kind_t : uint32_t
{
    ring = 0, // an outer arc over an inner one, closed
    fan,      // an arc over its centre, closed: every piece a triangle, all meeting at the centre
    band,     // a strip of equal pieces between two horizontal lines
};

struct ribbon_shape_t
{
    ribbon_shape_kind_t kind;
    vector2_t centre;       // a ring's and a fan's
    float32_t outer, inner; // radii
    float32_t left, right, top, bottom;
    uint32_t pieces;
    color_t color;
};

static const ribbon_shape_t RIBBON_SHAPES[] = {
    {.kind = ribbon_shape_kind_t::ring, .centre = {110.5f, 110.5f}, .outer = 100.0f, .inner = 40.0f, .pieces = 512, .color = {0.2f, 0.6f, 1.0f, 1.0f}},
    {.kind = ribbon_shape_kind_t::ring, .centre = {320.5f, 110.5f}, .outer = 100.0f, .inner = 40.0f, .pieces = 512, .color = {1.0f, 0.8f, 0.2f, 0.5f}},
    {.kind = ribbon_shape_kind_t::fan, .centre = {530.5f, 110.5f}, .outer = 100.0f, .pieces = 512, .color = {0.4f, 0.9f, 0.5f, 1.0f}},
    {.kind = ribbon_shape_kind_t::fan, .centre = {110.5f, 350.5f}, .outer = 100.0f, .pieces = 512, .color = {0.9f, 0.5f, 1.0f, 0.5f}},
    {.kind = ribbon_shape_kind_t::band, .left = 230.5f, .right = 486.5f, .top = 250.0f, .bottom = 330.0f, .pieces = 256, .color = {0.9f, 0.3f, 0.5f, 0.5f}},
    {.kind = ribbon_shape_kind_t::band, .left = 230.0f, .right = 620.0f, .top = 350.0f, .bottom = 450.0f, .pieces = 300, .color = {0.3f, 0.9f, 0.9f, 0.5f}},
};

static void _declare_ribbons_page(ui::builder_t frame, page_t *page)
{
    ui::element_t element = ui::box(frame, {.id = "ribbons", .width = ui::fixed(PAGE_WIDTH), .height = ui::fixed(PAGE_HEIGHT), .style = {.fill = ui::solid(page->theme.background)}});
    ui::render_buffer_t buffer = ui::element_render(frame, element);
    allocator_t *scratch = allocator_temporary();
    for (uint32_t shape_index = 0; shape_index < PYCO_COUNT_OF(RIBBON_SHAPES); shape_index++)
    {
        const ribbon_shape_t &shape = RIBBON_SHAPES[shape_index];
        uint32_t pairs = shape.pieces + 1;
        vector2_t *first = allocate_array<vector2_t>(scratch, pairs);
        vector2_t *second = allocate_array<vector2_t>(scratch, pairs);
        if (!first || !second)
        {
            continue;
        }
        for (uint32_t pair = 0; pair < pairs; pair++)
        {
            if (shape.kind == ribbon_shape_kind_t::band)
            {
                float32_t x = shape.left + (shape.right - shape.left) * (float32_t)pair / (float32_t)shape.pieces;
                first[pair] = {x, shape.top};
                second[pair] = {x, shape.bottom};
                continue;
            }
            // closed by copying the first pair, which is the ribbon's rule for a ring
            float32_t angle = 6.2831853f * (float32_t)(pair % shape.pieces) / (float32_t)shape.pieces;
            first[pair] = {shape.centre.x + cosf(angle) * shape.outer, shape.centre.y + sinf(angle) * shape.outer};
            second[pair] = shape.kind == ribbon_shape_kind_t::fan ? shape.centre : vector2_t{shape.centre.x + cosf(angle) * shape.inner, shape.centre.y + sinf(angle) * shape.inner};
        }
        ui::add_ribbon(buffer, first, second, pairs, ui::solid(shape.color));
    }
}

// Every pixel well inside each shape - a pixel and a half clear of its outline, where only its own
// fill is - must be one color, the color most of them are. A pinhole is the page showing through
// a shared side and a doubled pixel is a translucent fill blended twice there; either is a pixel
// away from that color by far more than any rounding.
static bool _check_ribbons(runner_t *runner, const char *name, const char *backend, const image_t &image, const color_t &ground)
{
    bool ok = true;
    for (uint32_t shape_index = 0; shape_index < PYCO_COUNT_OF(RIBBON_SHAPES); shape_index++)
    {
        const ribbon_shape_t &shape = RIBBON_SHAPES[shape_index];
        // two passes: the color most interior pixels are, then how many are not it
        uint32_t votes[64] = {};
        uint32_t colors[64] = {};
        uint32_t distinct = 0;
        uint32_t interior = 0;
        uint32_t off = 0;
        for (uint32_t pass = 0; pass < 2; pass++)
        {
            uint32_t mode = 0;
            for (uint32_t entry = 1; pass == 1 && entry < distinct; entry++)
            {
                mode = votes[entry] > votes[mode] ? entry : mode;
            }
            for (uint32_t y = 0; y < image.height; y++)
            {
                for (uint32_t x = 0; x < image.width; x++)
                {
                    float32_t px = (float32_t)x + 0.5f;
                    float32_t py = (float32_t)y + 0.5f;
                    bool inside = false;
                    if (shape.kind == ribbon_shape_kind_t::band)
                    {
                        inside = px >= shape.left + 1.5f && px <= shape.right - 1.5f && py >= shape.top + 1.5f && py <= shape.bottom - 1.5f;
                    }
                    else
                    {
                        float32_t distance = sqrtf((px - shape.centre.x) * (px - shape.centre.x) + (py - shape.centre.y) * (py - shape.centre.y));
                        inside = distance <= shape.outer - 1.5f && (shape.kind == ribbon_shape_kind_t::fan || distance >= shape.inner + 1.5f);
                    }
                    if (!inside)
                    {
                        continue;
                    }
                    const uint8_t *pixel = image.pixels + ((size_t)y * image.width + x) * 4;
                    uint32_t packed = (uint32_t)pixel[0] | (uint32_t)pixel[1] << 8 | (uint32_t)pixel[2] << 16;
                    if (pass == 0)
                    {
                        interior++;
                        uint32_t entry = 0;
                        while (entry < distinct && colors[entry] != packed)
                        {
                            entry++;
                        }
                        if (entry == distinct && distinct < PYCO_COUNT_OF(colors))
                        {
                            colors[distinct++] = packed;
                        }
                        if (entry < distinct)
                        {
                            votes[entry]++;
                        }
                        continue;
                    }
                    uint32_t expected = colors[mode];
                    bool near = true;
                    for (uint32_t channel = 0; channel < 3; channel++)
                    {
                        int32_t delta = (int32_t)((packed >> (channel * 8)) & 255u) - (int32_t)((expected >> (channel * 8)) & 255u);
                        near = near && (delta <= 2 && delta >= -2);
                    }
                    off += near ? 0 : 1;
                }
            }
            if (pass == 1)
            {
                uint32_t expected = colors[mode];
                uint32_t page_color = (uint32_t)(ground.r * 255.0f + 0.5f) | (uint32_t)(ground.g * 255.0f + 0.5f) << 8 | (uint32_t)(ground.b * 255.0f + 0.5f) << 16;
                char message[256];
                if (interior < 1000 || expected == page_color)
                {
                    snprintf(message, sizeof(message), "ribbon %u (%s): not drawn - %u interior pixel(s)", shape_index, backend, interior);
                    _fail(runner, name, message);
                    ok = false;
                }
                else if (off)
                {
                    snprintf(message, sizeof(message), "ribbon %u (%s): %u of %u interior pixel(s) are not its color - a pinhole or a doubled pixel on a shared side", shape_index,
                             backend, off, interior);
                    _fail(runner, name, message);
                    ok = false;
                }
            }
        }
    }
    return ok;
}

// ---- the strokes page (Part B 4) --------------------------------------------
// add_stroke's pieces read back per pixel on both backends: a segment's quad, the piece that joins
// it to the next, and a cap. Every vertex sits on a pixel centre at the page's own scale - a shape
// is offsets in whole points from an origin snapped there - so the sides the pieces share pass
// exactly through pixel centres. That is the tie a watertight edge gives to exactly one of its two
// pieces, and exactly where a side computed twice, a few units in the last place apart, leaves a
// sliver: a pixel nothing covers, or one a translucent stroke covers twice. A sliver is one pixel,
// which the gpu's 0.2 % cannot see, so the picture is not the check here and the count is.
//
// A translucent stroke is drawn only where nothing in it overlaps itself - segments long enough to
// share their inner corners - because two segments too short to reach theirs overlap on the inside
// of the turn by construction, and a doubled pixel there is the truth. The short ones are opaque,
// where the question is only whether every pixel is covered.
struct stroke_shape_t
{
    vector2_t origin;         // points; snapped down onto a pixel centre at the page's scale
    const vector2_t *offsets; // whole points from the origin, one per vertex
    uint32_t count;
    float32_t width; // points
    shapes::cap_t cap;
    shapes::join_t join;
    bool closed;
    bool opaque;
};

static const vector2_t STROKE_ZIGZAG[] = {{0.0f, 0.0f}, {60.0f, 0.0f}, {60.0f, 40.0f}, {120.0f, 40.0f}, {150.0f, 10.0f}, {185.0f, 45.0f}, {150.0f, 80.0f}};
static const vector2_t STROKE_STAIRS[] = {{0.0f, 0.0f}, {4.0f, 0.0f}, {4.0f, 4.0f}, {8.0f, 4.0f}, {8.0f, 8.0f}, {12.0f, 8.0f}, {12.0f, 12.0f}, {16.0f, 12.0f}, {16.0f, 16.0f}, {20.0f, 16.0f}, {20.0f, 20.0f}, {24.0f, 20.0f}, {24.0f, 24.0f}, {28.0f, 24.0f}, {28.0f, 28.0f}, {32.0f, 28.0f}, {32.0f, 32.0f}};
static const vector2_t STROKE_DIAGONAL[] = {{0.0f, 0.0f}, {20.0f, 20.0f}, {55.0f, 55.0f}, {60.0f, 60.0f}, {100.0f, 100.0f}};
static const vector2_t STROKE_DIAMOND[] = {{40.0f, 0.0f}, {80.0f, 40.0f}, {40.0f, 80.0f}, {0.0f, 40.0f}};
static const vector2_t STROKE_LINE[] = {{0.0f, 0.0f}, {120.0f, 0.0f}};
// a chart's line: a sine sampled every three points, rounded onto whole points, under round joins
static const vector2_t STROKE_DENSE[] = {{0.0f, 12.0f}, {3.0f, 6.0f}, {6.0f, 1.0f}, {9.0f, 0.0f}, {12.0f, 3.0f}, {15.0f, 9.0f}, {18.0f, 16.0f}, {21.0f, 22.0f}, {24.0f, 24.0f}, {27.0f, 21.0f}, {30.0f, 15.0f}, {33.0f, 8.0f}, {36.0f, 2.0f}, {39.0f, 0.0f}, {42.0f, 4.0f}, {45.0f, 10.0f}, {48.0f, 17.0f}, {51.0f, 23.0f}, {54.0f, 24.0f}, {57.0f, 20.0f}, {60.0f, 13.0f}, {63.0f, 7.0f}, {66.0f, 2.0f}, {69.0f, 0.0f}, {72.0f, 5.0f}, {75.0f, 11.0f}, {78.0f, 18.0f}, {81.0f, 23.0f}, {84.0f, 24.0f}, {87.0f, 19.0f}, {90.0f, 12.0f}, {93.0f, 6.0f}, {96.0f, 1.0f}, {99.0f, 0.0f}, {102.0f, 3.0f}, {105.0f, 9.0f}};

// A dock tab's close mark and its chevron: lines a pixel and a half wide with round caps, where a
// pinhole at a cap's seam is most of the line's width
static const vector2_t STROKE_FALL[] = {{0.0f, 0.0f}, {6.0f, 6.0f}};
static const vector2_t STROKE_RISE[] = {{0.0f, 6.0f}, {6.0f, 0.0f}};
static const vector2_t STROKE_CHEVRON[] = {{0.0f, 0.0f}, {4.0f, 4.0f}, {8.0f, 0.0f}};
// the charts' violin outline: a smooth curve of short segments under miter joins, each turn a few
// hundredths of a radian - a miter whose tip is less than a coordinate can carry
static const vector2_t STROKE_CURVE[] = {{0.0000f, 18.0000f}, {2.5000f, 20.0741f}, {5.0000f, 22.1133f}, {7.5000f, 24.0830f}, {10.0000f, 25.9501f}, {12.5000f, 27.6830f}, {15.0000f, 29.2525f}, {17.5000f, 30.6321f}, {20.0000f, 31.7985f}, {22.5000f, 32.7320f}, {25.0000f, 33.4169f}, {27.5000f, 33.8417f}, {30.0000f, 33.9991f}, {32.5000f, 33.8865f}, {35.0000f, 33.5057f}, {37.5000f, 32.8634f}, {40.0000f, 31.9701f}, {42.5000f, 30.8411f}, {45.0000f, 29.4954f}, {47.5000f, 27.9557f}, {50.0000f, 26.2480f}, {52.5000f, 24.4011f}, {55.0000f, 22.4462f}, {57.5000f, 20.4162f}, {60.0000f, 18.3455f}, {62.5000f, 16.2689f}, {65.0000f, 14.2215f}, {67.5000f, 12.2379f}, {70.0000f, 10.3516f}, {72.5000f, 8.5943f}, {75.0000f, 6.9957f}, {77.5000f, 5.5829f}, {80.0000f, 4.3796f}, {82.5000f, 3.4062f}, {85.0000f, 2.6791f}, {87.5000f, 2.2105f}, {90.0000f, 2.0084f}, {92.5000f, 2.0762f}, {95.0000f, 2.4127f}, {97.5000f, 3.0122f}, {100.0000f, 3.8647f}, {102.5000f, 4.9558f}, {105.0000f, 6.2670f}, {107.5000f, 7.7762f}, {110.0000f, 9.4579f}, {112.5000f, 11.2838f}, {115.0000f, 13.2230f}, {117.5000f, 15.2429f}};

// a decimated line's columns: a run up and straight back down, every top a reversal - the turn of
// half a circle that a join has to cap, and the leaving segment's left the arriving one's right
static const vector2_t STROKE_SPIKES[] = {{0.0f, 12.0f}, {6.0f, 12.0f}, {6.0f, 0.0f}, {6.0f, 24.0f}, {12.0f, 24.0f}, {12.0f, 4.0f}, {12.0f, 18.0f}, {18.0f, 12.0f}};

static const stroke_shape_t STROKE_SHAPES[] = {
    {{20.0f, 20.0f}, STROKE_ZIGZAG, PYCO_COUNT_OF(STROKE_ZIGZAG), 10.0f, shapes::cap_t::butt, shapes::join_t::miter, false, false},
    {{225.0f, 20.0f}, STROKE_ZIGZAG, PYCO_COUNT_OF(STROKE_ZIGZAG), 10.0f, shapes::cap_t::butt, shapes::join_t::bevel, false, false},
    {{430.0f, 20.0f}, STROKE_ZIGZAG, PYCO_COUNT_OF(STROKE_ZIGZAG), 10.0f, shapes::cap_t::round, shapes::join_t::round, false, false},
    {{20.0f, 150.0f}, STROKE_STAIRS, PYCO_COUNT_OF(STROKE_STAIRS), 10.0f, shapes::cap_t::butt, shapes::join_t::miter, false, true},
    {{80.0f, 150.0f}, STROKE_STAIRS, PYCO_COUNT_OF(STROKE_STAIRS), 10.0f, shapes::cap_t::square, shapes::join_t::bevel, false, true},
    {{140.0f, 150.0f}, STROKE_STAIRS, PYCO_COUNT_OF(STROKE_STAIRS), 10.0f, shapes::cap_t::round, shapes::join_t::round, false, true},
    {{210.0f, 140.0f}, STROKE_DIAGONAL, PYCO_COUNT_OF(STROKE_DIAGONAL), 10.0f, shapes::cap_t::butt, shapes::join_t::miter, false, false},
    {{340.0f, 150.0f}, STROKE_DIAMOND, PYCO_COUNT_OF(STROKE_DIAMOND), 10.0f, shapes::cap_t::butt, shapes::join_t::miter, true, false},
    {{460.0f, 150.0f}, STROKE_DIAMOND, PYCO_COUNT_OF(STROKE_DIAMOND), 10.0f, shapes::cap_t::butt, shapes::join_t::round, true, false},
    {{20.0f, 290.0f}, STROKE_LINE, PYCO_COUNT_OF(STROKE_LINE), 12.0f, shapes::cap_t::round, shapes::join_t::round, false, false},
    {{20.0f, 330.0f}, STROKE_LINE, PYCO_COUNT_OF(STROKE_LINE), 12.0f, shapes::cap_t::square, shapes::join_t::miter, false, false},
    {{180.0f, 280.0f}, STROKE_DENSE, PYCO_COUNT_OF(STROKE_DENSE), 4.0f, shapes::cap_t::round, shapes::join_t::round, false, true},
    {{180.0f, 340.0f}, STROKE_DENSE, PYCO_COUNT_OF(STROKE_DENSE), 6.0f, shapes::cap_t::butt, shapes::join_t::miter, false, true},
    {{330.0f, 280.0f}, STROKE_DENSE, PYCO_COUNT_OF(STROKE_DENSE), 6.0f, shapes::cap_t::round, shapes::join_t::bevel, false, true},
    {{20.0f, 400.0f}, STROKE_FALL, PYCO_COUNT_OF(STROKE_FALL), 1.5f, shapes::cap_t::round, shapes::join_t::miter, false, true},
    {{40.0f, 400.0f}, STROKE_RISE, PYCO_COUNT_OF(STROKE_RISE), 1.5f, shapes::cap_t::round, shapes::join_t::miter, false, true},
    {{60.0f, 400.0f}, STROKE_CHEVRON, PYCO_COUNT_OF(STROKE_CHEVRON), 1.5f, shapes::cap_t::round, shapes::join_t::round, false, true},
    {{80.0f, 400.0f}, STROKE_DENSE, PYCO_COUNT_OF(STROKE_DENSE), 1.5f, shapes::cap_t::round, shapes::join_t::round, false, true},
    {{200.0f, 400.0f}, STROKE_CURVE, PYCO_COUNT_OF(STROKE_CURVE), 1.25f, shapes::cap_t::butt, shapes::join_t::miter, false, true},
    {{340.0f, 400.0f}, STROKE_CURVE, PYCO_COUNT_OF(STROKE_CURVE), 4.0f, shapes::cap_t::butt, shapes::join_t::miter, false, true},
    {{500.0f, 400.0f}, STROKE_SPIKES, PYCO_COUNT_OF(STROKE_SPIKES), 4.0f, shapes::cap_t::round, shapes::join_t::round, false, true},
    {{560.0f, 400.0f}, STROKE_SPIKES, PYCO_COUNT_OF(STROKE_SPIKES), 4.0f, shapes::cap_t::butt, shapes::join_t::miter, false, true},
};
static const color_t STROKE_TRANSLUCENT = {0.2f, 0.6f, 1.0f, 0.5f};
static const color_t STROKE_OPAQUE = {1.0f, 0.72f, 0.25f, 1.0f};

// A shape's vertices in pixels at `scale`: the origin snapped down onto a pixel centre, and whole
// points from it, which are whole pixels at every scale the page is drawn at.
static void _stroke_shape_pixels(const stroke_shape_t &shape, float32_t scale, vector2_t *pixels)
{
    vector2_t origin = {floorf(shape.origin.x * scale) + 0.5f, floorf(shape.origin.y * scale) + 0.5f};
    for (uint32_t vertex = 0; vertex < shape.count; vertex++)
    {
        pixels[vertex] = {origin.x + shape.offsets[vertex].x * scale, origin.y + shape.offsets[vertex].y * scale};
    }
}

static void _declare_strokes_page(ui::builder_t frame, page_t *page)
{
    ui::element_t element = ui::box(frame, {.id = "strokes", .width = ui::fixed(PAGE_WIDTH), .height = ui::fixed(PAGE_HEIGHT), .style = {.fill = ui::solid(page->theme.background)}});
    ui::render_buffer_t buffer = ui::element_render(frame, element);
    float32_t scale = ui::scale(frame);
    for (uint32_t shape_index = 0; shape_index < PYCO_COUNT_OF(STROKE_SHAPES); shape_index++)
    {
        const stroke_shape_t &shape = STROKE_SHAPES[shape_index];
        vector2_t pixels[64] = {};
        _stroke_shape_pixels(shape, scale, pixels);
        vector2_t points[64] = {};
        for (uint32_t vertex = 0; vertex < shape.count; vertex++)
        {
            points[vertex] = {pixels[vertex].x / scale, pixels[vertex].y / scale};
        }
        ui::add_stroke(buffer, points, shape.count,
                       {.width = ui::points(shape.width), .cap = shape.cap, .join = shape.join, .paint = ui::solid(shape.opaque ? STROKE_OPAQUE : STROKE_TRANSLUCENT), .closed = shape.closed});
    }
}

// Whether a point is inside the stroke a shape describes - its segments' rectangles, its caps and its
// joins, each built here from the outline's definition rather than the way add_stroke builds its
// pieces, which is what makes this a check of add_stroke and not a copy of it.
static bool _stroke_wedge_contains(const vector2_t *corners, uint32_t count, vector2_t q)
{
    const float32_t SLACK = 1.0e-3f;
    float32_t sign = 0.0f;
    for (uint32_t corner = 0; corner < count; corner++)
    {
        vector2_t a = corners[corner];
        vector2_t b = corners[(corner + 1) % count];
        float32_t length = sqrtf((b.x - a.x) * (b.x - a.x) + (b.y - a.y) * (b.y - a.y));
        if (length < 1.0e-6f)
        {
            continue;
        }
        float32_t side = ((b.x - a.x) * (q.y - a.y) - (b.y - a.y) * (q.x - a.x)) / length;
        if (sign == 0.0f && fabsf(side) > SLACK)
        {
            sign = side > 0.0f ? 1.0f : -1.0f;
        }
        if (side * sign < -SLACK)
        {
            return false;
        }
    }
    return true;
}

static bool _stroke_contains(const stroke_shape_t &shape, const vector2_t *pixels, float32_t half, vector2_t q)
{
    const float32_t SLACK = 1.0e-3f;
    uint32_t segments = shape.closed ? shape.count : shape.count - 1;
    for (uint32_t segment = 0; segment < segments; segment++)
    {
        vector2_t a = pixels[segment];
        vector2_t b = pixels[(segment + 1) % shape.count];
        vector2_t u = {b.x - a.x, b.y - a.y};
        float32_t length = sqrtf(u.x * u.x + u.y * u.y);
        float32_t along = ((q.x - a.x) * u.x + (q.y - a.y) * u.y) / length;
        float32_t across = fabsf((q.x - a.x) * u.y - (q.y - a.y) * u.x) / length;
        float32_t before = !shape.closed && segment == 0 && shape.cap == shapes::cap_t::square ? -half : 0.0f;
        float32_t after = !shape.closed && segment + 1 == segments && shape.cap == shapes::cap_t::square ? length + half : length;
        if (across <= half + SLACK && along >= before - SLACK && along <= after + SLACK)
        {
            return true;
        }
    }
    for (uint32_t vertex = 0; vertex < shape.count; vertex++)
    {
        vector2_t v = pixels[vertex];
        float32_t distance = sqrtf((q.x - v.x) * (q.x - v.x) + (q.y - v.y) * (q.y - v.y));
        bool end = !shape.closed && (vertex == 0 || vertex + 1 == shape.count);
        if (end)
        {
            if (shape.cap == shapes::cap_t::round && distance <= half + SLACK)
            {
                return true;
            }
            continue;
        }
        vector2_t previous = pixels[(vertex + shape.count - 1) % shape.count];
        vector2_t next = pixels[(vertex + 1) % shape.count];
        vector2_t a = {v.x - previous.x, v.y - previous.y};
        vector2_t b = {next.x - v.x, next.y - v.y};
        float32_t a_length = sqrtf(a.x * a.x + a.y * a.y);
        float32_t b_length = sqrtf(b.x * b.x + b.y * b.y);
        a = {a.x / a_length, a.y / a_length};
        b = {b.x / b_length, b.y / b_length};
        float32_t cross = a.x * b.y - a.y * b.x;
        bool reversal = fabsf(cross) < 1.0e-6f && a.x * b.x + a.y * b.y < 0.0f;
        if (fabsf(cross) < 1.0e-6f && !reversal)
        {
            continue; // straight through: the rectangles meet, and there is no wedge
        }
        if (reversal && shape.join != shapes::join_t::round)
        {
            continue; // turned back on itself: the half turn's miter is past every limit and its bevel is flat
        }
        if (shape.join == shapes::join_t::round)
        {
            if (distance <= half + SLACK)
            {
                return true;
            }
            continue;
        }
        float32_t outer = cross > 0.0f ? -1.0f : 1.0f; // the wedge is on the side away from the turn
        vector2_t normal_a = {-a.y, a.x};
        vector2_t normal_b = {-b.y, b.x};
        vector2_t corners[4] = {v, {v.x + normal_a.x * half * outer, v.y + normal_a.y * half * outer}, {}, {v.x + normal_b.x * half * outer, v.y + normal_b.y * half * outer}};
        float32_t cosine = a.x * b.x + a.y * b.y;
        float32_t half_angle_sine = sqrtf(maximum(0.0f, (1.0f + cosine) * 0.5f));
        if (shape.join == shapes::join_t::miter && half_angle_sine > 1.0e-6f && 1.0f / half_angle_sine <= 4.0f)
        {
            float32_t denominator = 1.0f + (normal_a.x * normal_b.x + normal_a.y * normal_b.y);
            corners[2] = {v.x + (normal_a.x + normal_b.x) * half * outer / denominator, v.y + (normal_a.y + normal_b.y) * half * outer / denominator};
            if (_stroke_wedge_contains(corners, 4, q))
            {
                return true;
            }
            continue;
        }
        vector2_t bevel[3] = {corners[0], corners[1], corners[3]};
        if (_stroke_wedge_contains(bevel, 3, q))
        {
            return true;
        }
    }
    return false;
}

// Whether a pixel centre is well inside a shape: it and a ring a pixel round it all inside, which is
// where every feathered outline has run out - its coverage is whole half a pixel in. A pixel on a
// side two pieces share is inside, which is the point; a pixel near where the outline turns a corner
// the pieces do not explain is not, which keeps the check about the pieces rather than the outline.
static bool _stroke_interior(const stroke_shape_t &shape, const vector2_t *pixels, float32_t scale, vector2_t p)
{
    float32_t half = shape.width * scale * 0.5f;
    if (!_stroke_contains(shape, pixels, half, p))
    {
        return false;
    }
    for (uint32_t sample = 0; sample < 16; sample++)
    {
        float32_t angle = 6.2831853f * (float32_t)sample / 16.0f;
        if (!_stroke_contains(shape, pixels, half, {p.x + cosf(angle), p.y + sinf(angle)}))
        {
            return false;
        }
    }
    return true;
}

// How much of a pixel the shape's outline covers, by sixteen samples - the box filter both backends
// approximate, the software one by area and the gpu by a ramp a pixel wide across each feathered side.
static float32_t _stroke_ideal_coverage(const stroke_shape_t &shape, const vector2_t *pixels, float32_t half, uint32_t x, uint32_t y)
{
    uint32_t inside = 0;
    for (uint32_t sample_y = 0; sample_y < 4; sample_y++)
    {
        for (uint32_t sample_x = 0; sample_x < 4; sample_x++)
        {
            vector2_t point = {(float32_t)x + ((float32_t)sample_x + 0.5f) * 0.25f, (float32_t)y + ((float32_t)sample_y + 0.5f) * 0.25f};
            inside += _stroke_contains(shape, pixels, half, point) ? 1u : 0u;
        }
    }
    return (float32_t)inside / 16.0f;
}

static uint32_t _stroke_rgb(uint32_t packed) // r | g << 8 | b << 16, printed as rrggbb
{
    return (packed & 255u) << 16 | (packed & 0xff00u) | (packed >> 16 & 255u);
}

// Two questions per shape. Every pixel well inside it must be one color, the color most of them
// are - a pinhole is the page showing through a side two pieces share and a doubled pixel a
// translucent stroke blended twice there, either far past any rounding - which a stroke has to be
// a few pixels wide to have pixels for. And every pixel near it, however thin it is, must be covered
// as its outline covers it to within half a pixel's worth: the gpu's ramp differs from a box filter
// where two sides meet inside one pixel, by a quarter at most, while a pinhole in a line a pixel and
// a half wide is most of a pixel missing, and a stray pixel beside an outline (the speck a concave
// miter drew) is most of a pixel too many.
static bool _check_strokes(runner_t *runner, const char *name, const char *backend, const image_t &image, float32_t scale, const color_t &ground)
{
    bool ok = true;
    uint32_t page_color = (uint32_t)(ground.r * 255.0f + 0.5f) | (uint32_t)(ground.g * 255.0f + 0.5f) << 8 | (uint32_t)(ground.b * 255.0f + 0.5f) << 16;
    const float32_t page[3] = {(float32_t)(uint8_t)(ground.r * 255.0f + 0.5f), (float32_t)(uint8_t)(ground.g * 255.0f + 0.5f), (float32_t)(uint8_t)(ground.b * 255.0f + 0.5f)};
    for (uint32_t shape_index = 0; shape_index < PYCO_COUNT_OF(STROKE_SHAPES); shape_index++)
    {
        const stroke_shape_t &shape = STROKE_SHAPES[shape_index];
        vector2_t pixels[64] = {};
        _stroke_shape_pixels(shape, scale, pixels);
        float32_t half = shape.width * scale * 0.5f;
        float32_t pad = half + 3.0f;
        float32_t left = 1.0e30f;
        float32_t top = 1.0e30f;
        float32_t right = -1.0e30f;
        float32_t bottom = -1.0e30f;
        for (uint32_t vertex = 0; vertex < shape.count; vertex++)
        {
            left = minimum(left, pixels[vertex].x - pad);
            top = minimum(top, pixels[vertex].y - pad);
            right = maximum(right, pixels[vertex].x + pad);
            bottom = maximum(bottom, pixels[vertex].y + pad);
        }
        uint32_t x0 = (uint32_t)maximum(0.0f, floorf(left));
        uint32_t y0 = (uint32_t)maximum(0.0f, floorf(top));
        uint32_t x1 = (uint32_t)minimum((float32_t)image.width, ceilf(right));
        uint32_t y1 = (uint32_t)minimum((float32_t)image.height, ceilf(bottom));
        char message[320];

        // the coverage, against the outline: the channel that moves most between the page and the
        // stroke's own color carries it, for an opaque stroke and a translucent one alike
        const color_t paint = shape.opaque ? STROKE_OPAQUE : STROKE_TRANSLUCENT;
        const float32_t full[3] = {page[0] + paint.a * (paint.r * 255.0f - page[0]), page[1] + paint.a * (paint.g * 255.0f - page[1]), page[2] + paint.a * (paint.b * 255.0f - page[2])};
        uint32_t channel = 0;
        for (uint32_t candidate = 1; candidate < 3; candidate++)
        {
            channel = fabsf(full[candidate] - page[candidate]) > fabsf(full[channel] - page[channel]) ? candidate : channel;
        }
        uint32_t wrong = 0;
        uint32_t first_wrong_x = 0;
        uint32_t first_wrong_y = 0;
        float32_t first_measured = 0.0f;
        float32_t first_ideal = 0.0f;
        for (uint32_t y = y0; y < y1; y++)
        {
            for (uint32_t x = x0; x < x1; x++)
            {
                const uint8_t *pixel = image.pixels + ((size_t)y * image.width + x) * 4;
                float32_t measured = ((float32_t)pixel[channel] - page[channel]) / (full[channel] - page[channel]);
                float32_t ideal = _stroke_ideal_coverage(shape, pixels, half, x, y);
                if (fabsf(measured - ideal) > 0.5f)
                {
                    if (wrong == 0)
                    {
                        first_wrong_x = x;
                        first_wrong_y = y;
                        first_measured = measured;
                        first_ideal = ideal;
                    }
                    wrong++;
                }
            }
        }
        if (wrong)
        {
            snprintf(message, sizeof(message), "stroke %u (%s): %u pixel(s) covered more than half a pixel unlike its outline, the first at %u, %u covered %.2f where the outline covers %.2f",
                     shape_index, backend, wrong, first_wrong_x, first_wrong_y, first_measured, first_ideal);
            _fail(runner, name, message);
            ok = false;
        }

        // the interior, one color: only a stroke a few pixels wide has pixels a pixel clear of its outline
        if (half < 2.5f)
        {
            continue;
        }
        uint32_t votes[64] = {};
        uint32_t colors[64] = {};
        uint32_t distinct = 0;
        uint32_t interior = 0;
        uint32_t off = 0;
        uint32_t first_off_x = 0;
        uint32_t first_off_y = 0;
        uint32_t first_off_color = 0;
        for (uint32_t pass = 0; pass < 2; pass++)
        {
            uint32_t mode = 0;
            for (uint32_t entry = 1; pass == 1 && entry < distinct; entry++)
            {
                mode = votes[entry] > votes[mode] ? entry : mode;
            }
            for (uint32_t y = y0; y < y1; y++)
            {
                for (uint32_t x = x0; x < x1; x++)
                {
                    if (!_stroke_interior(shape, pixels, scale, {(float32_t)x + 0.5f, (float32_t)y + 0.5f}))
                    {
                        continue;
                    }
                    const uint8_t *pixel = image.pixels + ((size_t)y * image.width + x) * 4;
                    uint32_t packed = (uint32_t)pixel[0] | (uint32_t)pixel[1] << 8 | (uint32_t)pixel[2] << 16;
                    if (pass == 0)
                    {
                        interior++;
                        uint32_t entry = 0;
                        while (entry < distinct && colors[entry] != packed)
                        {
                            entry++;
                        }
                        if (entry == distinct && distinct < PYCO_COUNT_OF(colors))
                        {
                            colors[distinct++] = packed;
                        }
                        if (entry < distinct)
                        {
                            votes[entry]++;
                        }
                        continue;
                    }
                    bool near = true;
                    for (uint32_t component = 0; component < 3; component++)
                    {
                        int32_t delta = (int32_t)((packed >> (component * 8)) & 255u) - (int32_t)((colors[mode] >> (component * 8)) & 255u);
                        near = near && delta <= 2 && delta >= -2;
                    }
                    if (!near && off == 0)
                    {
                        first_off_x = x;
                        first_off_y = y;
                        first_off_color = packed;
                    }
                    off += near ? 0 : 1;
                }
            }
            if (pass == 1)
            {
                if (interior < 20 || colors[mode] == page_color)
                {
                    snprintf(message, sizeof(message), "stroke %u (%s): not drawn - %u interior pixel(s)", shape_index, backend, interior);
                    _fail(runner, name, message);
                    ok = false;
                }
                else if (off)
                {
                    snprintf(message, sizeof(message), "stroke %u (%s): %u of %u interior pixel(s) are not its color #%06x, the first #%06x at %u, %u - a sliver on a side two pieces share",
                             shape_index, backend, off, interior, _stroke_rgb(colors[mode]), _stroke_rgb(first_off_color), first_off_x, first_off_y);
                    _fail(runner, name, message);
                    ok = false;
                }
            }
        }
    }
    return ok;
}

// ---- the gradient render page ----------------------------------------------
// Every strip sits on whole pixels at the page's scale of 1, so where a pixel centre falls along its
// run is known exactly - which is what lets `_check_gradients` hold each backend to gradient_evaluate
// pixel by pixel, at the stops and at the hints. The software golden is exact and says nothing about
// the gpu, and a gpu golden inside 3/255 on 0.2 % of the page would never notice a shader walking a
// run to the wrong stop over a strip a few hundred pixels long.
static void _make_gradient_runs(page_t *page)
{
    gradient_t five = {};
    five.stop_count = 5;
    five.stops[0] = {0.0f, {0.95f, 0.25f, 0.2f, 1.0f}, 0.3f};
    five.stops[1] = {0.25f, {0.98f, 0.8f, 0.2f, 1.0f}, 0.5f};
    five.stops[2] = {0.5f, {0.2f, 0.75f, 0.35f, 1.0f}, 0.75f};
    five.stops[3] = {0.75f, {0.2f, 0.4f, 0.95f, 1.0f}, 0.5f};
    five.stops[4] = {1.0f, {0.65f, 0.25f, 0.8f, 1.0f}, 0.0f};
    gradient_t three = {};
    three.stop_count = 3;
    three.stops[0] = {0.0f, {0.1f, 0.2f, 0.55f, 1.0f}, 0.5f};
    three.stops[1] = {0.5f, {0.95f, 0.85f, 0.4f, 1.0f}, 0.5f};
    three.stops[2] = {1.0f, {0.85f, 0.3f, 0.25f, 1.0f}, 0.0f};
    // The probe's two transparent stops sit exactly on pixel centres of a strip 256 pixels long
    // (129 / 512 is column 64's centre, 385 / 512 column 192's), and between them both alphas are 0:
    // that segment is 0 / 0 in the closed form's weight at every pixel, which the guard answers with
    // transparent black. Their colors are red and green, and neither may show: a transparent stop's
    // color is nothing, premultiplied.
    gradient_t probe = {};
    probe.stop_count = 4;
    probe.stops[0] = {0.0f, {0.1f, 0.45f, 1.0f, 1.0f}, 0.5f};
    probe.stops[1] = {129.0f / 512.0f, {1.0f, 0.0f, 0.0f, 0.0f}, 0.5f};
    probe.stops[2] = {385.0f / 512.0f, {0.0f, 1.0f, 0.0f, 0.0f}, 0.5f};
    probe.stops[3] = {1.0f, {1.0f, 0.8f, 0.0f, 1.0f}, 0.0f};
    const color_t red = {1.0f, 0.0f, 0.0f, 1.0f};
    const color_t blue = {0.0f, 0.0f, 1.0f, 1.0f};
    gradient_t *runs = page->gradient_runs;
    runs[(uint32_t)gradient_page_run_t::five] = five;
    runs[(uint32_t)gradient_page_run_t::three_repeat] = three;
    runs[(uint32_t)gradient_page_run_t::three_repeat].spread = gradient_spread_t::repeat;
    runs[(uint32_t)gradient_page_run_t::three_reflect] = three;
    runs[(uint32_t)gradient_page_run_t::three_reflect].spread = gradient_spread_t::reflect;
    runs[(uint32_t)gradient_page_run_t::fade_srgb] = gradient_two(red, {}, color_space_t::srgb);
    runs[(uint32_t)gradient_page_run_t::fade_linear] = gradient_two(red, {}, color_space_t::linear);
    runs[(uint32_t)gradient_page_run_t::fade_oklab] = gradient_two(red, {}, color_space_t::oklab);
    runs[(uint32_t)gradient_page_run_t::ramp_srgb] = gradient_two(red, blue, color_space_t::srgb);
    runs[(uint32_t)gradient_page_run_t::ramp_linear] = gradient_two(red, blue, color_space_t::linear);
    runs[(uint32_t)gradient_page_run_t::ramp_oklab] = gradient_two(red, blue, color_space_t::oklab);
    runs[(uint32_t)gradient_page_run_t::probe] = probe;
}

// One box filled with one run, in page points - which are pixels, the page being at scale 1.
struct gradient_strip_t
{
    rectangle_t box;
    gradient_page_run_t run;
    ui::gradient_geometry_t geometry;
    bool on_white; // drawn over GRADIENT_BACKDROP rather than the page
};

// The white under the translucent strips: a fade that dipped dark on its way out is a grey band on
// white, where on the page's own near-black it would be invisible.
static const rectangle_t GRADIENT_BACKDROP = {16.0f, 216.0f, 608.0f, 136.0f};

static const gradient_strip_t GRADIENT_STRIPS[] = {
    {{16.0f, 16.0f, 192.0f, 120.0f}, gradient_page_run_t::five, {gradient_kind_t::linear, {0.0f, 0.0f}, {1.0f, 0.0f}}, false},
    {{224.0f, 16.0f, 192.0f, 120.0f}, gradient_page_run_t::five, {gradient_kind_t::radial, {0.5f, 0.5f}, {1.0f, 0.5f}}, false},
    {{432.0f, 16.0f, 192.0f, 120.0f}, gradient_page_run_t::five, {gradient_kind_t::angular, {0.5f, 0.5f}, {1.0f, 0.5f}}, false},
    {{16.0f, 152.0f, 192.0f, 48.0f}, gradient_page_run_t::three_repeat, {gradient_kind_t::linear, {0.0f, 0.0f}, {0.25f, 0.0f}}, false},
    {{224.0f, 152.0f, 192.0f, 48.0f}, gradient_page_run_t::three_reflect, {gradient_kind_t::linear, {0.0f, 0.0f}, {0.25f, 0.0f}}, false},
    {{32.0f, 224.0f, 256.0f, 24.0f}, gradient_page_run_t::fade_srgb, {gradient_kind_t::linear, {0.0f, 0.0f}, {1.0f, 0.0f}}, true},
    {{32.0f, 256.0f, 256.0f, 24.0f}, gradient_page_run_t::fade_linear, {gradient_kind_t::linear, {0.0f, 0.0f}, {1.0f, 0.0f}}, true},
    {{32.0f, 288.0f, 256.0f, 24.0f}, gradient_page_run_t::fade_oklab, {gradient_kind_t::linear, {0.0f, 0.0f}, {1.0f, 0.0f}}, true},
    {{352.0f, 224.0f, 256.0f, 24.0f}, gradient_page_run_t::ramp_srgb, {gradient_kind_t::linear, {0.0f, 0.0f}, {1.0f, 0.0f}}, true},
    {{352.0f, 256.0f, 256.0f, 24.0f}, gradient_page_run_t::ramp_linear, {gradient_kind_t::linear, {0.0f, 0.0f}, {1.0f, 0.0f}}, true},
    {{352.0f, 288.0f, 256.0f, 24.0f}, gradient_page_run_t::ramp_oklab, {gradient_kind_t::linear, {0.0f, 0.0f}, {1.0f, 0.0f}}, true},
    {{32.0f, 320.0f, 256.0f, 24.0f}, gradient_page_run_t::probe, {gradient_kind_t::linear, {0.0f, 0.0f}, {1.0f, 0.0f}}, true},
};
constexpr uint32_t GRADIENT_PROBE_STRIP = 11;

// The box with a run on its border: the ring is a ribbon of its own over a solid fill, the run laid
// over the box's rectangle.
static const rectangle_t GRADIENT_BORDERED = {16.0f, 368.0f, 200.0f, 96.0f};
constexpr float32_t GRADIENT_BORDER_WIDTH = 10.0f;
constexpr float32_t GRADIENT_BORDER_RADIUS = 20.0f;
static const color_t GRADIENT_BORDERED_FILL = {0.12f, 0.13f, 0.16f, 1.0f};
// A solid border and the same color as a run, one above the other over a white fill: the record's
// ring and the ribbon ring side by side, which is where their outer feathers differ if they differ.
static const rectangle_t GRADIENT_SOLID_BORDERED = {560.0f, 368.0f, 64.0f, 44.0f};
static const rectangle_t GRADIENT_RUN_BORDERED = {560.0f, 420.0f, 64.0f, 44.0f};
// A ring drawn by add_ribbon in one call, under the five-stop run laid radially over its bounds.
static const rectangle_t GRADIENT_RING = {448.0f, 368.0f, 96.0f, 96.0f};
constexpr float32_t GRADIENT_RING_OUTER = 46.0f;
constexpr float32_t GRADIENT_RING_INNER = 26.0f;

static void _declare_gradient_render_page(ui::builder_t frame, page_t *page)
{
    const gradient_t *runs = page->gradient_runs;
    ui::begin_box(frame, {.id = "gradients", .width = ui::fixed(PAGE_WIDTH), .height = ui::fixed(PAGE_HEIGHT), .style = {.fill = ui::solid(page->theme.background)}});
    ui::box(frame, {.id = "backdrop",
                    .width = ui::fixed(GRADIENT_BACKDROP.width),
                    .height = ui::fixed(GRADIENT_BACKDROP.height),
                    .position = ui::position_t::absolute,
                    .offset = {GRADIENT_BACKDROP.x, GRADIENT_BACKDROP.y},
                    .style = {.fill = ui::solid({1.0f, 1.0f, 1.0f, 1.0f})}});
    for (uint32_t index = 0; index < PYCO_COUNT_OF(GRADIENT_STRIPS); index++)
    {
        const gradient_strip_t &strip = GRADIENT_STRIPS[index];
        ui::box(frame, {.id = "strip",
                        .key = index,
                        .width = ui::fixed(strip.box.width),
                        .height = ui::fixed(strip.box.height),
                        .position = ui::position_t::absolute,
                        .offset = {strip.box.x, strip.box.y},
                        .style = {.fill = ui::gradient(&runs[(uint32_t)strip.run], strip.geometry)}});
    }
    // a word painted with the run, laid over the text's own box
    ui::begin_box(frame, {.id = "word", .width = ui::fixed(192.0f), .height = ui::fixed(48.0f), .align_x = ui::alignment_t::center, .align_y = ui::alignment_t::center, .position = ui::position_t::absolute, .offset = {432.0f, 152.0f}});
    ui::text(frame, "Gradient", {.style = {.text = ui::gradient(&runs[(uint32_t)gradient_page_run_t::five], {gradient_kind_t::linear, {0.0f, 0.0f}, {1.0f, 0.0f}}), .font_size = ui::points(34.0f)}});
    ui::end_box(frame);
    // two rounded boxes whose borders are runs: over a solid fill, and an angular run over a pair
    ui::box(frame, {.id = "bordered",
                    .key = 0,
                    .width = ui::fixed(GRADIENT_BORDERED.width),
                    .height = ui::fixed(GRADIENT_BORDERED.height),
                    .position = ui::position_t::absolute,
                    .offset = {GRADIENT_BORDERED.x, GRADIENT_BORDERED.y},
                    .style = {.fill = ui::solid(GRADIENT_BORDERED_FILL),
                              .border = ui::gradient(&runs[(uint32_t)gradient_page_run_t::five], {gradient_kind_t::linear, {0.0f, 0.0f}, {1.0f, 0.0f}}),
                              .border_width = ui::points(GRADIENT_BORDER_WIDTH),
                              .corner_radius = ui::corners(GRADIENT_BORDER_RADIUS)}});
    ui::box(frame, {.id = "bordered",
                    .key = 1,
                    .width = ui::fixed(200.0f),
                    .height = ui::fixed(96.0f),
                    .position = ui::position_t::absolute,
                    .offset = {232.0f, 368.0f},
                    .style = {.fill = ui::gradient({0.22f, 0.24f, 0.3f, 1.0f}, {0.08f, 0.08f, 0.1f, 1.0f}),
                              .border = ui::gradient(&runs[(uint32_t)gradient_page_run_t::five], {gradient_kind_t::angular, {0.5f, 0.5f}, {1.0f, 0.5f}}),
                              .border_width = ui::points(6.0f),
                              .corner_radius = ui::corners_t{ui::points(40.0f), ui::points(8.0f), ui::points(40.0f), ui::points(8.0f)}}});
    const ui::style_t twin = {.fill = ui::solid({1.0f, 1.0f, 1.0f, 1.0f}), .border = ui::solid({0.85f, 0.1f, 0.15f, 1.0f}), .border_width = ui::points(6.0f), .corner_radius = ui::corners(12.0f)};
    ui::style_t run_twin = twin;
    run_twin.border = ui::gradient(twin.border.color, twin.border.color);
    ui::box(frame, {.id = "twin",
                    .key = 0,
                    .width = ui::fixed(GRADIENT_SOLID_BORDERED.width),
                    .height = ui::fixed(GRADIENT_SOLID_BORDERED.height),
                    .position = ui::position_t::absolute,
                    .offset = {GRADIENT_SOLID_BORDERED.x, GRADIENT_SOLID_BORDERED.y},
                    .style = twin});
    ui::box(frame, {.id = "twin",
                    .key = 1,
                    .width = ui::fixed(GRADIENT_RUN_BORDERED.width),
                    .height = ui::fixed(GRADIENT_RUN_BORDERED.height),
                    .position = ui::position_t::absolute,
                    .offset = {GRADIENT_RUN_BORDERED.x, GRADIENT_RUN_BORDERED.y},
                    .style = run_twin});
    // the ring, one add_ribbon closed by copying its first pair
    ui::element_t ring = ui::box(frame, {.id = "ring",
                                         .width = ui::fixed(GRADIENT_RING.width),
                                         .height = ui::fixed(GRADIENT_RING.height),
                                         .position = ui::position_t::absolute,
                                         .offset = {GRADIENT_RING.x, GRADIENT_RING.y}});
    constexpr uint32_t pieces = 128;
    vector2_t outer[pieces + 1];
    vector2_t inner[pieces + 1];
    vector2_t centre = {GRADIENT_RING.width * 0.5f, GRADIENT_RING.height * 0.5f};
    for (uint32_t pair = 0; pair < pieces; pair++)
    {
        float32_t angle = 6.2831853f * (float32_t)pair / (float32_t)pieces;
        outer[pair] = {centre.x + cosf(angle) * GRADIENT_RING_OUTER, centre.y + sinf(angle) * GRADIENT_RING_OUTER};
        inner[pair] = {centre.x + cosf(angle) * GRADIENT_RING_INNER, centre.y + sinf(angle) * GRADIENT_RING_INNER};
    }
    outer[pieces] = outer[0];
    inner[pieces] = inner[0];
    ui::add_ribbon(ui::element_render(frame, ring), outer, inner, pieces + 1, ui::gradient(&runs[(uint32_t)gradient_page_run_t::five], {gradient_kind_t::radial, {0.5f, 0.5f}, {1.0f, 0.5f}}));
    ui::end_box(frame);
}

// A pixel of the page against the run at that pixel's centre, composited over what is under it the
// way a straight-alpha surface composites: the color at its alpha over the rest. Returns the worst
// channel's distance in 0..255.
static uint32_t _gradient_pixel_delta(const image_t &image, uint32_t x, uint32_t y, color_t color, color_t under)
{
    const uint8_t *pixel = image.pixels + ((size_t)y * image.width + x) * 4;
    const float32_t expected[3] = {color.r * color.a + under.r * (1.0f - color.a), color.g * color.a + under.g * (1.0f - color.a), color.b * color.a + under.b * (1.0f - color.a)};
    uint32_t worst = 0;
    for (uint32_t channel = 0; channel < 3; channel++)
    {
        int32_t delta = (int32_t)pixel[channel] - (int32_t)(clamp(expected[channel], 0.0f, 1.0f) * 255.0f + 0.5f);
        worst = maximum(worst, (uint32_t)(delta < 0 ? -delta : delta));
    }
    return worst;
}

// Where a strip's run is laid, in page pixels: the geometry over the box, as the render layer lays it.
static void _gradient_strip_points(const gradient_strip_t &strip, vector2_t *start, vector2_t *end)
{
    *start = {strip.box.x + strip.geometry.start.x * strip.box.width, strip.box.y + strip.geometry.start.y * strip.box.height};
    *end = {strip.box.x + strip.geometry.end.x * strip.box.width, strip.box.y + strip.geometry.end.y * strip.box.height};
}

// Every strip against gradient_evaluate: along the middle row of a linear one every other column
// (which is every stop and every hint of the tiled runs, several times over), out along the centre
// row of the radial one, and round a circle of the angular one - plus, for the five-stop run, the
// pixel nearest each stop and each hint. Then the two properties the page is for, asked directly
// rather than through the evaluator: no fade darkens the white under it, and the probe's
// transparent segment is the white under it and nothing else - a NaN there is a black pixel on the
// gpu. And the bordered box's ring and fill, the ring's band, and a run border against a solid one
// of the same geometry and color, which may differ by the ribbon's chords and nothing else.
static bool _check_gradients(runner_t *runner, const char *name, const char *backend, const image_t &image, const page_t *page, uint32_t tolerance)
{
    const color_t white = {1.0f, 1.0f, 1.0f, 1.0f};
    uint32_t samples = 0;
    uint32_t worst = 0;
    uint32_t off = 0;
    char message[256];
    bool ok = true;
    for (uint32_t index = 0; index < PYCO_COUNT_OF(GRADIENT_STRIPS); index++)
    {
        const gradient_strip_t &strip = GRADIENT_STRIPS[index];
        const gradient_t &run = page->gradient_runs[(uint32_t)strip.run];
        color_t under = strip.on_white ? white : page->theme.background;
        vector2_t start = {};
        vector2_t end = {};
        _gradient_strip_points(strip, &start, &end);
        uint32_t left = (uint32_t)strip.box.x + 2;
        uint32_t right = (uint32_t)(strip.box.x + strip.box.width) - 3;
        uint32_t middle = (uint32_t)(strip.box.y + strip.box.height * 0.5f);
        // the points this strip is read at: a list of pixels, filled per kind
        uint32_t xs[256];
        uint32_t ys[256];
        uint32_t count = 0;
        if (strip.geometry.kind == gradient_kind_t::linear)
        {
            for (uint32_t x = left; x <= right && count < 256; x += 2)
            {
                xs[count] = x;
                ys[count++] = middle;
            }
        }
        else if (strip.geometry.kind == gradient_kind_t::radial)
        {
            for (uint32_t x = (uint32_t)start.x; x <= right && count < 256; x++)
            {
                xs[count] = x;
                ys[count++] = middle;
            }
        }
        else
        {
            for (uint32_t step = 0; step < 96 && count < 256; step++)
            {
                float32_t angle = 6.2831853f * ((float32_t)step + 0.5f) / 96.0f;
                xs[count] = (uint32_t)(start.x + 40.0f * cosf(angle));
                ys[count++] = (uint32_t)(start.y + 40.0f * sinf(angle));
            }
        }
        // and for the five-stop run the pixel on each stop and each hint, wherever the rows above
        // happened to fall
        for (uint32_t stop = 0; strip.run == gradient_page_run_t::five && stop < run.stop_count && count + 2 < 256; stop++)
        {
            float32_t positions[2] = {run.stops[stop].position, 0.0f};
            uint32_t targets = 1;
            if (stop + 1 < run.stop_count)
            {
                float32_t hint = run.stops[stop].midpoint > 0.0f ? run.stops[stop].midpoint : 0.5f;
                positions[1] = run.stops[stop].position + hint * (run.stops[stop + 1].position - run.stops[stop].position);
                targets = 2;
            }
            for (uint32_t target = 0; target < targets; target++)
            {
                float32_t t = clamp(positions[target], 0.02f, 0.98f); // not on the angular seam, nor in a box's feathered edge
                vector2_t at = {};
                if (strip.geometry.kind == gradient_kind_t::linear)
                {
                    at = {start.x + t * (end.x - start.x), (float32_t)middle};
                }
                else if (strip.geometry.kind == gradient_kind_t::radial)
                {
                    at = {start.x + t * (end.x - start.x), (float32_t)middle};
                }
                else
                {
                    at = {start.x + 40.0f * cosf(6.2831853f * t), start.y + 40.0f * sinf(6.2831853f * t)};
                }
                xs[count] = (uint32_t)clamp(at.x, (float32_t)left, (float32_t)right);
                ys[count++] = (uint32_t)at.y;
            }
        }
        for (uint32_t point = 0; point < count; point++)
        {
            vector2_t centre = {(float32_t)xs[point] + 0.5f, (float32_t)ys[point] + 0.5f};
            color_t color = gradient_evaluate(run, gradient_position(strip.geometry.kind, start, end, centre));
            uint32_t delta = _gradient_pixel_delta(image, xs[point], ys[point], color, under);
            samples++;
            worst = maximum(worst, delta);
            off += delta > tolerance ? 1 : 0;
        }
        // a fade over white keeps its red whole: a straight-alpha blend would dip it
        if (strip.run == gradient_page_run_t::fade_srgb || strip.run == gradient_page_run_t::fade_linear || strip.run == gradient_page_run_t::fade_oklab)
        {
            uint32_t darkened = 0;
            for (uint32_t x = left; x <= right; x++)
            {
                darkened += image.pixels[((size_t)middle * image.width + x) * 4] + tolerance < 255 ? 1 : 0;
            }
            if (darkened)
            {
                snprintf(message, sizeof(message), "gradient strip %u (%s): %u pixel(s) of a fade to transparent are darker than the white under them", index, backend, darkened);
                _fail(runner, name, message);
                ok = false;
            }
        }
        // the probe: column 64's centre is exactly the first transparent stop, and from there to
        // the second every pixel is the white under the strip - no NaN, no transparent stop's color
        if (index == GRADIENT_PROBE_STRIP)
        {
            float32_t on_stop = gradient_position(strip.geometry.kind, start, end, {strip.box.x + 64.5f, (float32_t)middle + 0.5f});
            uint32_t tinted = 0;
            for (uint32_t row = (uint32_t)strip.box.y + 2; row + 2 < (uint32_t)(strip.box.y + strip.box.height); row++)
            {
                for (uint32_t column = 64; column <= 192; column++)
                {
                    tinted += _gradient_pixel_delta(image, (uint32_t)strip.box.x + column, row, {}, white) > tolerance ? 1 : 0;
                }
            }
            if (on_stop != run.stops[1].position || tinted)
            {
                snprintf(message, sizeof(message), "the transparent-stop probe (%s): the stop at t = %.9g, %u pixel(s) between the transparent stops are not the white under them", backend,
                         (double)on_stop, tinted);
                _fail(runner, name, message);
                ok = false;
            }
        }
    }
    // the bordered box: the middle of its top side, where the ring covers whole pixels, is the run
    // laid over the box's rectangle; inside the ring the fill is untouched
    {
        const gradient_t &run = page->gradient_runs[(uint32_t)gradient_page_run_t::five];
        vector2_t start = {GRADIENT_BORDERED.x, GRADIENT_BORDERED.y};
        vector2_t end = {GRADIENT_BORDERED.x + GRADIENT_BORDERED.width, GRADIENT_BORDERED.y};
        uint32_t row = (uint32_t)(GRADIENT_BORDERED.y + GRADIENT_BORDER_WIDTH * 0.5f);
        for (uint32_t x = (uint32_t)(GRADIENT_BORDERED.x + GRADIENT_BORDER_RADIUS) + 2; x + 2 < (uint32_t)(GRADIENT_BORDERED.x + GRADIENT_BORDERED.width - GRADIENT_BORDER_RADIUS); x += 4)
        {
            color_t color = gradient_evaluate(run, gradient_position(gradient_kind_t::linear, start, end, {(float32_t)x + 0.5f, (float32_t)row + 0.5f}));
            uint32_t delta = _gradient_pixel_delta(image, x, row, color, page->theme.background);
            samples++;
            worst = maximum(worst, delta);
            off += delta > tolerance ? 1 : 0;
        }
        uint32_t delta = _gradient_pixel_delta(image, (uint32_t)(GRADIENT_BORDERED.x + GRADIENT_BORDERED.width * 0.5f), (uint32_t)(GRADIENT_BORDERED.y + GRADIENT_BORDERED.height * 0.5f),
                                               GRADIENT_BORDERED_FILL, page->theme.background);
        samples++;
        worst = maximum(worst, delta);
        off += delta > tolerance ? 1 : 0;
    }
    // the ring's band, out along its centre row: the radial run over the ribbon's bounds
    {
        const gradient_t &run = page->gradient_runs[(uint32_t)gradient_page_run_t::five];
        vector2_t centre = {GRADIENT_RING.x + GRADIENT_RING.width * 0.5f, GRADIENT_RING.y + GRADIENT_RING.height * 0.5f};
        vector2_t edge = {centre.x + GRADIENT_RING_OUTER, centre.y};
        uint32_t row = (uint32_t)centre.y;
        for (uint32_t x = (uint32_t)(centre.x + GRADIENT_RING_INNER) + 2; x + 2 < (uint32_t)(centre.x + GRADIENT_RING_OUTER); x++)
        {
            color_t color = gradient_evaluate(run, gradient_position(gradient_kind_t::radial, centre, edge, {(float32_t)x + 0.5f, (float32_t)row + 0.5f}));
            uint32_t delta = _gradient_pixel_delta(image, x, row, color, page->theme.background);
            samples++;
            worst = maximum(worst, delta);
            off += delta > tolerance ? 1 : 0;
        }
    }
    // the twins: the run border against the solid one, pixel for pixel
    {
        uint32_t twin_worst = 0;
        uint32_t twin_over = 0;
        for (uint32_t y = 0; y < (uint32_t)GRADIENT_SOLID_BORDERED.height; y++)
        {
            for (uint32_t x = 0; x < (uint32_t)GRADIENT_SOLID_BORDERED.width; x++)
            {
                const uint8_t *one = image.pixels + (((size_t)GRADIENT_SOLID_BORDERED.y + y) * image.width + (size_t)GRADIENT_SOLID_BORDERED.x + x) * 4;
                const uint8_t *other = image.pixels + (((size_t)GRADIENT_RUN_BORDERED.y + y) * image.width + (size_t)GRADIENT_RUN_BORDERED.x + x) * 4;
                uint32_t delta = 0;
                for (uint32_t channel = 0; channel < 3; channel++)
                {
                    int32_t difference = (int32_t)one[channel] - (int32_t)other[channel];
                    delta = maximum(delta, (uint32_t)(difference < 0 ? -difference : difference));
                }
                twin_worst = maximum(twin_worst, delta);
                twin_over += delta > 8 ? 1 : 0;
            }
        }
        printf("gradient_render_page (%s): the run border against the solid one, the worst %u / 255 off, %u pixel(s) over 8\n", backend, twin_worst, twin_over);
        // The ribbon's corners are chords of the record's circles, inside them by at most shapes'
        // chord error, and a one-pixel feather turns that distance into as much coverage: at most
        // _TOLERANCE_PIXELS of full contrast, and a rounding on each side.
        uint32_t twin_tolerance = (uint32_t)ceilf(shapes::_TOLERANCE_PIXELS * 255.0f) + 2;
        if (twin_worst > twin_tolerance)
        {
            snprintf(message, sizeof(message), "the run border (%s): %u / 255 from the solid border of the same geometry, and one feather allows %u", backend, twin_worst, twin_tolerance);
            _fail(runner, name, message);
            ok = false;
        }
    }
    printf("gradient_render_page (%s): %u pixel(s) read against gradient_evaluate, the worst %u / 255 off\n", backend, samples, worst);
    if (off)
    {
        snprintf(message, sizeof(message), "gradient strips (%s): %u of %u pixel(s) are more than %u / 255 from gradient_evaluate, the worst %u", backend, off, samples, tolerance, worst);
        _fail(runner, name, message);
        ok = false;
    }
    return ok;
}

// ---- the canvas page --------------------------------------------------------
// Four views of one generated image. The first at 6 with the pixel grid, the rulers, a guide the app
// set and one a **staged pointer** drags out of the top ruler down to the row image y 20 is drawn at
// - a major tick on the left ruler at both scales, so the picture says whether a guide lands on the
// tick it was dragged to - and a selection. The second at 0.5 with its margins, the third a picture
// with nothing on it, and the fourth at CANVAS_PROBE_ZOOM, fractional and above the grid's
// threshold, with a cross the page draws through the overlay door. **That fourth one is read back
// per pixel** (`_check_canvas`): each grid line on the column the drawn pixels change at, the pixel
// before it the texel before the boundary and the pixel after it the texel after.
constexpr float32_t CANVAS_PROBE_ZOOM = 9.3f;
static const vector2_t CANVAS_CROSS = {40.0f, 20.0f}; // the pixel the page's overlay marks
static const color_t CANVAS_CROSS_COLOR = {1.0f, 0.0f, 1.0f, 1.0f};

// The overlay door: a cross through the centre of a known pixel, placed through canvas_to_screen
// and on a device pixel, since a line a pixel wide off the grid is a smear over two.
static void _canvas_page_cross(void *user_data, ui::builder_t builder, ui::canvas_t *canvas, ui::render_buffer_t buffer)
{
    PYCO_UNUSED(user_data);
    float32_t scale = ui::scale(builder);
    float32_t pixel = 1.0f / scale;
    vector2_t centre = ui::canvas_to_screen(*canvas, {CANVAS_CROSS.x + 0.5f, CANVAS_CROSS.y + 0.5f});
    float32_t x = floorf(centre.x * scale) / scale;
    float32_t y = floorf(centre.y * scale) / scale;
    ui::add_rect(buffer, {x - 8.0f, y, 16.0f + pixel, pixel}, {.fill = ui::solid(CANVAS_CROSS_COLOR)});
    ui::add_rect(buffer, {x, y - 8.0f, pixel, 16.0f + pixel}, {.fill = ui::solid(CANVAS_CROSS_COLOR)});
}

static void _reset_canvas(ui::canvas_t *canvas, allocator_t *allocator)
{
    ui::canvas_free(canvas);
    *canvas = {};
    canvas->guides.allocator = allocator; // the runner is leak-checked: the guides allocate through it
}

static void _declare_canvas_page(ui::builder_t frame, page_t *page, uint32_t frame_index)
{
    if (frame_index == 0)
    {
        _reset_canvas(&page->canvas_detail, page->allocator);
        _reset_canvas(&page->canvas_small, page->allocator);
        _reset_canvas(&page->canvas_plain, page->allocator);
        _reset_canvas(&page->canvas_probe, page->allocator);
        page->canvas_detail.zoom = 6.0f;
        list_push(&page->canvas_detail.guides, {ui::canvas_axis_t::vertical, 24.0f}); // the app's; the other is dragged out of the top ruler below
        page->canvas_detail.has_selection = true;
        page->canvas_detail.selection = {8.0f, 6.0f, 20.0f, 14.0f};
        page->canvas_small.zoom = 0.5f;
        page->canvas_plain.zoom = 3.0f;
        page->canvas_probe.zoom = CANVAS_PROBE_ZOOM;
        page->drag_from = {};
        page->drop_at = {};
        page->staged_pointer = {};
    }
    ui::canvas_options_t base = {};
    base.width = CANVAS_IMAGE_WIDTH;
    base.height = CANVAS_IMAGE_HEIGHT;
#if !defined(PYCO_NO_GRAPHICS)
    base.texture = page->canvas_texture;
#endif
    base.surface = &page->assets->canvas;
    ui::begin_box(frame, {.id = "canvas_page", .width = ui::fixed(page->size.x), .height = ui::fixed(page->size.y), .style = {.fill = ui::solid(page->theme.background)}});

    ui::canvas_options_t detail = base;
    detail.checkerboard = true;
    detail.pixel_grid = true;
    detail.pixel_grid_zoom = 6.0f; // the picture's zoom: the grid is the thing to look at here
    detail.rulers = true;
    detail.interactions = ui::CANVAS_INTERACTIVE;
    detail.box = {.id = "detail", .width = ui::fixed(400.0f), .height = ui::fixed(290.0f), .position = ui::position_t::absolute, .offset = {0.0f, 0.0f}};
    ui::canvas_view(frame, &page->canvas_detail, detail);

    ui::canvas_options_t small = base;
    small.checkerboard = true;
    small.rulers = true;
    small.interactions = ui::CANVAS_INTERACTIVE;
    small.box = {.id = "small", .width = ui::fixed(225.0f), .height = ui::fixed(140.0f), .position = ui::position_t::absolute, .offset = {415.0f, 0.0f}};
    ui::canvas_view(frame, &page->canvas_small, small);

    ui::canvas_options_t plain = base; // a picture: no checkerboard, no grid, no rulers and no gestures, the hole showing the ground
    plain.box = {.id = "plain", .width = ui::fixed(225.0f), .height = ui::fixed(140.0f), .position = ui::position_t::absolute, .offset = {415.0f, 150.0f}};
    ui::canvas_view(frame, &page->canvas_plain, plain);

    ui::canvas_options_t probe = base;
    probe.checkerboard = true;
    probe.pixel_grid = true;
    probe.interactions = ui::CANVAS_INTERACTIVE;
    probe.draw = _canvas_page_cross;
    probe.box = {.id = "probe", .width = ui::fixed(640.0f), .height = ui::fixed(180.0f), .position = ui::position_t::absolute, .offset = {0.0f, 300.0f}};
    ui::canvas_view(frame, &page->canvas_probe, probe);
    page->canvas_probe_box = ui::element_result(frame, ui::id(frame, "probe")).rectangle;

    // The staged drag, once the view has been laid out: from the top ruler, down to the row image
    // y 20 is drawn at - read off the canvas's own mapping, never a pair of numbers.
    if (page->canvas_detail._frame.valid)
    {
        rectangle_t box = ui::element_result(frame, ui::id(frame, "detail")).rectangle;
        float32_t scale = ui::scale(frame);
        vector2_t row = ui::canvas_to_screen(page->canvas_detail, {0.0f, 20.0f});
        page->drag_from = _window_point(frame, {box.x + (ui::CANVAS_RULER_THICKNESS + 90.0f) * scale, box.y + ui::CANVAS_RULER_THICKNESS * 0.5f * scale});
        page->drop_at = {page->drag_from.x, _window_point(frame, {0.0f, box.y + row.y * scale}).y};
    }
    ui::end_box(frame);
}

// The probe view read back per pixel. Every interior boundary the view shows, on both axes, is read
// in the middle of a texel it passes: the grid line has to be on the column the drawn pixels change
// at - `ceil(b - 0.5)`, the first whose centre is at or past the boundary, which is where a nearest
// sampler switches texels - so the pixel before the line is the texel before the boundary, exactly,
// the line itself is the grid's grey over the texel after it, and the pixel after the line is that
// texel, exactly. **A boundary a pixel centre lies on is skipped**: the drawn image is whole device
// pixels wide, so a boundary k falls at k N / 64 from its edge, and with a width of 64 and 48 some
// k lands on a centre at every fractional zoom - a tie is the sampler's to break, and each backend
// breaks it its own way. The skipped ones are counted and said.
static bool _check_canvas(runner_t *runner, const char *name, const char *backend, const image_t &image, float32_t scale, const page_t *page, uint32_t tolerance)
{
    const ui::canvas_t &canvas = page->canvas_probe;
    char message[512];
    if (!canvas._frame.valid)
    {
        snprintf(message, sizeof(message), "canvas (%s): the probe view was never laid out", backend);
        _fail(runner, name, message);
        return false;
    }
    const ui::_canvas_frame_t &frame = canvas._frame;
    float64_t origin_x = page->canvas_probe_box.x;
    float64_t origin_y = page->canvas_probe_box.y;
    float64_t edges[4] = {origin_x + frame.left * scale, origin_y + frame.top * scale, origin_x + frame.right * scale, origin_y + frame.bottom * scale};
    // what may be read: inside the view, clear of its scrollbar tracks
    float64_t bar = 16.0 * scale;
    float64_t view[4] = {origin_x, origin_y, origin_x + page->canvas_probe_box.width - bar, origin_y + page->canvas_probe_box.height - bar};
    uint32_t boundaries = 0;
    uint32_t ties = 0;
    uint32_t off = 0;
    uint32_t read = 0;
    for (uint32_t axis = 0; axis < 2; axis++)
    {
        bool columns = axis == 0;
        uint32_t count = columns ? CANVAS_IMAGE_WIDTH : CANVAS_IMAGE_HEIGHT;
        uint32_t across = columns ? CANVAS_IMAGE_HEIGHT : CANVAS_IMAGE_WIDTH;
        float64_t low = columns ? edges[0] : edges[1];
        float64_t high = columns ? edges[2] : edges[3];
        float64_t across_low = columns ? edges[1] : edges[0];
        float64_t across_high = columns ? edges[3] : edges[2];
        for (uint32_t k = 1; k < count; k++)
        {
            float64_t boundary = low + (float64_t)k * (high - low) / (float64_t)count;
            float64_t line = ceil(boundary - 0.5);
            if (line - 1.0 < (columns ? view[0] : view[1]) || line + 1.0 >= (columns ? view[2] : view[3]))
            {
                continue;
            }
            if (fabs(boundary - floor(boundary) - 0.5) < 0.01)
            {
                ties++;
                continue;
            }
            boundaries++;
            for (uint32_t m = 0; m < across; m++)
            {
                // the middle of texel m across, clear of the lines along its own edges
                float64_t middle = floor(across_low + ((float64_t)m + 0.5) * (across_high - across_low) / (float64_t)across);
                if (middle < (columns ? view[1] : view[0]) || middle >= (columns ? view[3] : view[2]))
                {
                    continue;
                }
                uint32_t before_x = columns ? k - 1 : m, before_y = columns ? m : k - 1;
                uint32_t after_x = columns ? k : m, after_y = columns ? m : k;
                uint8_t before[4], after[4];
                _canvas_texel(before_x, before_y, before);
                _canvas_texel(after_x, after_y, after);
                bool crossed = (before_x == (uint32_t)CANVAS_CROSS.x || after_x == (uint32_t)CANVAS_CROSS.x) && (before_y == (uint32_t)CANVAS_CROSS.y || after_y == (uint32_t)CANVAS_CROSS.y);
                bool near_cross = fabsf((float32_t)m - (columns ? CANVAS_CROSS.y : CANVAS_CROSS.x)) < 3.0f && fabsf((float32_t)k - (columns ? CANVAS_CROSS.x : CANVAS_CROSS.y)) < 3.0f;
                if (before[3] != 255 || after[3] != 255 || crossed || near_cross)
                {
                    continue; // the checkerboard shows through, or the page's cross is drawn there
                }
                float32_t grid[3];
                for (uint32_t channel = 0; channel < 3; channel++)
                {
                    grid[channel] = (float32_t)after[channel] * (1.0f - ui::CANVAS_PIXEL_GRID_ALPHA) + ui::CANVAS_PIXEL_GRID_GREY * 255.0f * ui::CANVAS_PIXEL_GRID_ALPHA;
                }
                for (int32_t step = -1; step <= 1; step++)
                {
                    float64_t at = line + (float64_t)step;
                    uint32_t x = (uint32_t)(columns ? at : middle);
                    uint32_t y = (uint32_t)(columns ? middle : at);
                    if (x >= image.width || y >= image.height)
                    {
                        continue;
                    }
                    const uint8_t *pixel = image.pixels + ((size_t)y * image.width + x) * 4;
                    uint32_t worst = 0;
                    for (uint32_t channel = 0; channel < 3; channel++)
                    {
                        float32_t expected = step < 0 ? (float32_t)before[channel] : (step > 0 ? (float32_t)after[channel] : grid[channel]);
                        int32_t delta = (int32_t)pixel[channel] - (int32_t)floorf(expected + 0.5f);
                        worst = maximum(worst, (uint32_t)(delta < 0 ? -delta : delta));
                    }
                    read++;
                    if (worst > (step == 0 ? tolerance : 0u))
                    {
                        if (!off)
                        {
                            snprintf(message, sizeof(message), "canvas (%s): the %s boundary %u, across texel %u: pixel (%u, %u) is %u %u %u, %u / 255 off the %s", backend, columns ? "column" : "row",
                                     k, m, x, y, pixel[0], pixel[1], pixel[2], worst, step < 0 ? "texel before the line" : (step > 0 ? "texel after it" : "grid line over the texel after it"));
                        }
                        off++;
                    }
                }
            }
        }
    }
    printf("%s (%s): %u grid line(s) read at %u pixel(s), %u boundary(ies) on a pixel centre skipped\n", name, backend, boundaries, read, ties);
    if (boundaries < 8)
    {
        snprintf(message, sizeof(message), "canvas (%s): only %u grid line(s) could be read - the probe view shows too little of its image", backend, boundaries);
        _fail(runner, name, message);
        return false;
    }
    if (off)
    {
        _fail(runner, name, message);
        char count[128];
        snprintf(count, sizeof(count), "canvas (%s): %u pixel(s) off in all", backend, off);
        _fail(runner, name, count);
        return false;
    }
    return true;
}

// ---- the waveform page ------------------------------------------------------
// Five views of one generated stereo sound: whole in two lanes under the ruler; zoomed into a tenth
// of a second, where the ruler counts in milliseconds and a **staged pointer** rests, so its hairline
// is in the ruler; zoomed to forty frames across, where a column covers fewer than two samples and the
// samples themselves are drawn - a line through them, with a dot at each; mixed to one lane in
// decibels with a selection the app set and the playhead at a pinned second; and disabled. Each run's
// windows are put back at its first frame, so a second backend starts where the first did.
constexpr uint32_t WAVEFORM_PAGE_RATE = 48000;

static void _declare_waveform_page(ui::builder_t frame, page_t *page, uint32_t frame_index)
{
    if (frame_index == 0)
    {
        page->waveform_whole = {};
        page->waveform_zoomed = {};
        page->waveform_zoomed.view_start = 0.82;
        page->waveform_zoomed.view_seconds = 0.1;
        page->waveform_samples = {};
        page->waveform_samples.view_start = 1.25;
        page->waveform_samples.view_seconds = 40.0 / (float64_t)WAVEFORM_PAGE_RATE;
        page->waveform_mixed = {};
        page->waveform_mixed.playhead = 1.0;
        page->waveform_mixed.has_selection = true;
        page->waveform_mixed.selection_start = 0.5;
        page->waveform_mixed.selection_end = 1.25;
        page->waveform_disabled = {};
        page->hover_at = {};
        page->staged_pointer = {};
    }
    ui::waveform_options_t base = {};
    base.samples = page->waveform_sound;
    base.frame_count = page->waveform_frames;
    base.channels = 2;
    base.sample_rate = WAVEFORM_PAGE_RATE;
    base.interactions = ui::WAVEFORM_INTERACTIVE;
    ui::begin_box(frame, {.id = "waveform_page", .width = ui::fixed(page->size.x), .height = ui::fixed(page->size.y), .style = {.fill = ui::solid(page->theme.background)}});

    ui::waveform_options_t whole = base;
    whole.box = {.id = "whole", .width = ui::fixed(640.0f), .height = ui::fixed(130.0f), .position = ui::position_t::absolute, .offset = {0.0f, 0.0f}};
    ui::waveform_view(frame, &page->waveform_whole, whole);

    ui::waveform_options_t zoomed = base;
    zoomed.box = {.id = "zoomed", .width = ui::fixed(640.0f), .height = ui::fixed(110.0f), .position = ui::position_t::absolute, .offset = {0.0f, 140.0f}};
    ui::waveform_view(frame, &page->waveform_zoomed, zoomed);

    ui::waveform_options_t samples = base;
    samples.box = {.id = "samples", .width = ui::fixed(315.0f), .height = ui::fixed(110.0f), .position = ui::position_t::absolute, .offset = {0.0f, 260.0f}};
    ui::waveform_view(frame, &page->waveform_samples, samples);

    ui::waveform_options_t mixed = base;
    mixed.mixed = true;
    mixed.decibels = true;
    mixed.show_playhead = true;
    mixed.box = {.id = "mixed", .width = ui::fixed(315.0f), .height = ui::fixed(110.0f), .position = ui::position_t::absolute, .offset = {325.0f, 260.0f}};
    ui::waveform_view(frame, &page->waveform_mixed, mixed);

    ui::waveform_options_t disabled = base;
    disabled.box = {.id = "disabled", .width = ui::fixed(640.0f), .height = ui::fixed(100.0f), .position = ui::position_t::absolute, .offset = {0.0f, 380.0f}, .disabled = true};
    ui::waveform_view(frame, &page->waveform_disabled, disabled);

    // where the staged pointer rests: over the zoomed view's lanes, read off its own solved rectangle
    rectangle_t solved = ui::element_result(frame, ui::id(frame, "zoomed")).rectangle;
    float32_t scale = ui::scale(frame);
    if (solved.width > 0.0f)
    {
        page->hover_at = _window_point(frame, {solved.x + 0.37f * solved.width, solved.y + 70.0f * scale});
    }
    ui::end_box(frame);
}

// ---- the sampling page ------------------------------------------------------
// The core's two additions to a paint, read back per pixel on both backends at scale 1 and at 2:
// `paint_t::sampling` forced both ways on a stretched image and on a tile, and `checkerboard_paint`
// at two squares. Every box's edges fall on whole pixels or are snapped onto them, and the image is
// SAMPLING_TEXELS a side - an odd number - so a texel boundary k W / 5 along a whole-pixel width W
// can never lie on a pixel centre: 2 k W is even and 5 (2 j + 1) is odd. A nearest read therefore
// has no tie for either sampler to break its own way, and no centre comes within a tenth of a pixel
// of a boundary. A checker cell of 3.2 points is 16 / 5 or 32 / 5 pixels, whose odd denominator does
// the same; 6 and 8 are whole.
enum class sampling_strip_kind_t : uint32_t
{
    texels = 0, // the image, stretched over the box
    checker,    // checkerboard_paint at `square` points a cell
};

struct sampling_strip_t
{
    rectangle_t box; // page points
    sampling_strip_kind_t kind;
    ui::image_sampling_t sampling; // set on the paint - a checker is made nearest, so `nearest` there is the paint as made
    float32_t square;              // a checker's cell, points
    float32_t radius;              // points; a rounded strip is read only where its corners cannot reach
};

static const sampling_strip_t SAMPLING_STRIPS[] = {
    // the image forced nearest, forced linear, and left automatic - which for a stretched image is
    // linear: the rule unchanged
    {{20.0f, 20.0f, 57.0f, 57.0f}, sampling_strip_kind_t::texels, ui::image_sampling_t::nearest},
    {{100.0f, 20.0f, 57.0f, 57.0f}, sampling_strip_kind_t::texels, ui::image_sampling_t::linear},
    {{180.0f, 20.0f, 57.0f, 57.0f}, sampling_strip_kind_t::texels, ui::image_sampling_t::automatic},
    // forced nearest off the grid: its edges are snapped onto it and it is laid over the snapped box
    {{260.3f, 20.3f, 57.0f, 57.0f}, sampling_strip_kind_t::texels, ui::image_sampling_t::nearest},
    {{340.6f, 20.6f, 57.2f, 57.2f}, sampling_strip_kind_t::texels, ui::image_sampling_t::nearest},
    // the checkerboard as made, at a whole square and at a fractional one; then a tile at a whole
    // pixel scale left automatic, which is nearest by the pixel-art rule, and forced linear
    {{20.0f, 110.0f, 120.0f, 60.0f}, sampling_strip_kind_t::checker, ui::image_sampling_t::nearest, 6.0f},
    {{160.0f, 110.0f, 120.0f, 60.0f}, sampling_strip_kind_t::checker, ui::image_sampling_t::nearest, 3.2f},
    {{300.0f, 110.0f, 120.0f, 60.0f}, sampling_strip_kind_t::checker, ui::image_sampling_t::automatic, 8.0f},
    {{440.0f, 110.0f, 120.0f, 60.0f}, sampling_strip_kind_t::checker, ui::image_sampling_t::linear, 8.0f},
    // rounded, as a swatch is
    {{20.0f, 200.0f, 120.0f, 60.0f}, sampling_strip_kind_t::checker, ui::image_sampling_t::nearest, 6.0f, 14.0f},
};

static void _declare_sampling_page(ui::builder_t frame, page_t *page)
{
    ui::element_t element = ui::box(frame, {.id = "sampling", .width = ui::fixed(page->size.x), .height = ui::fixed(page->size.y), .style = {.fill = ui::solid(page->theme.background)}});
    ui::render_buffer_t buffer = ui::element_render(frame, element);
    for (uint32_t strip_index = 0; strip_index < PYCO_COUNT_OF(SAMPLING_STRIPS); strip_index++)
    {
        const sampling_strip_t &strip = SAMPLING_STRIPS[strip_index];
        ui::paint_t paint = strip.kind == sampling_strip_kind_t::texels ? page->texels : ui::checkerboard_paint(ui::context(frame), strip.square);
        paint.sampling = strip.sampling;
        ui::add_rect(buffer, strip.box, {.fill = paint, .corner_radius = ui::corners(strip.radius)});
    }
}

// A strip's source texel at (column, row): the image's own color, or the checkerboard's grey - dark
// where column + row is even, which puts a dark cell at the top-left as the picker always had it.
static void _sampling_source(const sampling_strip_t &strip, int32_t column, int32_t row, float32_t out[3])
{
    if (strip.kind == sampling_strip_kind_t::texels)
    {
        uint8_t texel[3];
        _sampling_texel((uint32_t)column, (uint32_t)row, texel);
        out[0] = (float32_t)texel[0];
        out[1] = (float32_t)texel[1];
        out[2] = (float32_t)texel[2];
        return;
    }
    float32_t grey = (float32_t)(uint8_t)(((column + row) % 2 == 0 ? ui::CHECKERBOARD_DARK : ui::CHECKERBOARD_LIGHT) * 255.0f + 0.5f);
    out[0] = out[1] = out[2] = grey;
}

// Both samplers' bilinear read of a source `size` texels a side: the taps span the texel centres, so
// `tap` 0 is the first texel's centre exactly and `size - 1` the last's.
static void _sampling_bilinear(const sampling_strip_t &strip, int32_t size, float32_t tap_x, float32_t tap_y, float32_t out[3])
{
    int32_t column = clamp((int32_t)floorf(tap_x), 0, size - 1);
    int32_t row = clamp((int32_t)floorf(tap_y), 0, size - 1);
    int32_t next_column = minimum(column + 1, size - 1);
    int32_t next_row = minimum(row + 1, size - 1);
    float32_t fraction_x = clamp(tap_x - (float32_t)column, 0.0f, 1.0f);
    float32_t fraction_y = clamp(tap_y - (float32_t)row, 0.0f, 1.0f);
    float32_t corners[4][3];
    _sampling_source(strip, column, row, corners[0]);
    _sampling_source(strip, next_column, row, corners[1]);
    _sampling_source(strip, column, next_row, corners[2]);
    _sampling_source(strip, next_column, next_row, corners[3]);
    for (uint32_t channel = 0; channel < 3; channel++)
    {
        float32_t top = corners[0][channel] + (corners[1][channel] - corners[0][channel]) * fraction_x;
        float32_t bottom = corners[2][channel] + (corners[3][channel] - corners[2][channel]) * fraction_x;
        out[channel] = top + (bottom - top) * fraction_y;
    }
}

// Every pixel whose centre is inside a strip is read against what its sampler must give there: the
// texel under the centre for a nearest paint, exactly, and the bilinear read for a linear one within
// `tolerance`. A nearest paint is laid over its box snapped onto the grid, so off the grid the
// column and the row just outside the snapped box are read as well, and must be the page - a box
// that was not snapped covers them in part and blends them.
static bool _check_sampling(runner_t *runner, const char *name, const char *backend, const image_t &image, float32_t scale, const color_t &ground, uint32_t tolerance)
{
    bool ok = true;
    char message[512];
    uint32_t read = 0;
    uint32_t worst_linear = 0;
    const float32_t page_ground[3] = {(float32_t)(uint8_t)(ground.r * 255.0f + 0.5f), (float32_t)(uint8_t)(ground.g * 255.0f + 0.5f), (float32_t)(uint8_t)(ground.b * 255.0f + 0.5f)};
    for (uint32_t strip_index = 0; strip_index < PYCO_COUNT_OF(SAMPLING_STRIPS); strip_index++)
    {
        const sampling_strip_t &strip = SAMPLING_STRIPS[strip_index];
        float32_t pixel_scale = strip.square * scale;
        bool nearest = strip.sampling == ui::image_sampling_t::nearest ||
                       (strip.sampling == ui::image_sampling_t::automatic && strip.kind == sampling_strip_kind_t::checker && pixel_scale == floorf(pixel_scale));
        float32_t left = strip.box.x * scale;
        float32_t top = strip.box.y * scale;
        float32_t right = (strip.box.x + strip.box.width) * scale;
        float32_t bottom = (strip.box.y + strip.box.height) * scale;
        bool off_grid = left != floorf(left) || top != floorf(top) || right != floorf(right) || bottom != floorf(bottom);
        if (nearest)
        {
            left = floorf(left + 0.5f);
            top = floorf(top + 0.5f);
            right = floorf(right + 0.5f);
            bottom = floorf(bottom + 0.5f);
        }
        float32_t corner = strip.radius * scale;
        uint32_t off = 0;
        uint32_t worst = 0;
        int32_t first_x = 0;
        int32_t first_y = 0;
        float32_t first_expected[3] = {};
        const uint8_t *first_actual = nullptr;
        for (int32_t y = (int32_t)floorf(top) - 1; y <= (int32_t)ceilf(bottom); y++)
        {
            for (int32_t x = (int32_t)floorf(left) - 1; x <= (int32_t)ceilf(right); x++)
            {
                if (x < 0 || y < 0 || x >= (int32_t)image.width || y >= (int32_t)image.height)
                {
                    continue;
                }
                float32_t centre_x = (float32_t)x + 0.5f;
                float32_t centre_y = (float32_t)y + 0.5f;
                bool inside_x = centre_x > left && centre_x < right;
                bool inside_y = centre_y > top && centre_y < bottom;
                float32_t expected[3];
                bool linear_read = false;
                if (inside_x && inside_y)
                {
                    bool near_x = centre_x < left + corner || centre_x > right - corner;
                    bool near_y = centre_y < top + corner || centre_y > bottom - corner;
                    if (near_x && near_y)
                    {
                        continue;
                    }
                    float32_t unit_x = (centre_x - left) / (right - left);
                    float32_t unit_y = (centre_y - top) / (bottom - top);
                    if (strip.kind == sampling_strip_kind_t::texels)
                    {
                        int32_t size = (int32_t)SAMPLING_TEXELS;
                        if (nearest)
                        {
                            _sampling_source(strip, minimum((int32_t)floorf(unit_x * (float32_t)size), size - 1), minimum((int32_t)floorf(unit_y * (float32_t)size), size - 1), expected);
                        }
                        else
                        {
                            _sampling_bilinear(strip, size, unit_x * (float32_t)(size - 1), unit_y * (float32_t)(size - 1), expected);
                            linear_read = true;
                        }
                    }
                    else
                    {
                        // a tile repeats the two-texel checker from the box's corner, a repeat
                        // being two cells of `pixel_scale` pixels
                        float32_t repeat_x = (centre_x - left) / (2.0f * pixel_scale);
                        float32_t repeat_y = (centre_y - top) / (2.0f * pixel_scale);
                        float32_t tile_x = repeat_x - floorf(repeat_x);
                        float32_t tile_y = repeat_y - floorf(repeat_y);
                        if (nearest)
                        {
                            _sampling_source(strip, minimum((int32_t)floorf(tile_x * 2.0f), 1), minimum((int32_t)floorf(tile_y * 2.0f), 1), expected);
                        }
                        else
                        {
                            _sampling_bilinear(strip, 2, tile_x, tile_y, expected);
                            linear_read = true;
                        }
                    }
                }
                else if (nearest && off_grid && ((inside_x && (y == (int32_t)top - 1 || y == (int32_t)bottom)) || (inside_y && (x == (int32_t)left - 1 || x == (int32_t)right))))
                {
                    expected[0] = page_ground[0];
                    expected[1] = page_ground[1];
                    expected[2] = page_ground[2];
                }
                else
                {
                    continue;
                }
                const uint8_t *pixel = image.pixels + ((size_t)y * image.width + (size_t)x) * 4;
                uint32_t largest = 0;
                for (uint32_t channel = 0; channel < 3; channel++)
                {
                    int32_t delta = (int32_t)pixel[channel] - (int32_t)floorf(expected[channel] + 0.5f);
                    largest = maximum(largest, (uint32_t)(delta < 0 ? -delta : delta));
                }
                read++;
                worst = maximum(worst, largest);
                worst_linear = linear_read ? maximum(worst_linear, largest) : worst_linear;
                if (largest > (linear_read ? tolerance : 0u))
                {
                    if (!off)
                    {
                        first_x = x;
                        first_y = y;
                        first_expected[0] = expected[0];
                        first_expected[1] = expected[1];
                        first_expected[2] = expected[2];
                        first_actual = pixel;
                    }
                    off++;
                }
            }
        }
        if (off)
        {
            snprintf(message, sizeof(message), "sampling strip %u (%s): %u pixel(s) are not what the sampler must give, the worst %u / 255 off - the first at (%d, %d), %u %u %u for %.0f %.0f %.0f", strip_index, backend, off,
                     worst, first_x, first_y, first_actual[0], first_actual[1], first_actual[2], first_expected[0], first_expected[1], first_expected[2]);
            _fail(runner, name, message);
            ok = false;
        }
    }
    printf("%s (%s): %u pixel(s) read against the samplers, the linear ones at worst %u / 255 off\n", name, backend, read, worst_linear);
    return ok;
}

// ---- the gradients page (half 3) -----------------------------------------------
// The editor and its field. What only a picture checks here: the house-shaped marks with each stop's
// color in its body over the checkerboard, the selected one's filled roof and ring, the two
// diamonds beside it, a transparent stop's mark and the checkerboard showing through the ramp, the
// space and the spread rows, the geometry's preview, the disabled treatment and the field's swatch.
static gradient_t _page_run(const gradient_stop_t *stops, uint32_t count, color_space_t space = color_space_t::srgb, gradient_spread_t spread = gradient_spread_t::pad)
{
    gradient_t run = {};
    run.space = space;
    run.spread = spread;
    for (uint32_t stop = 0; stop < count; stop++)
    {
        gradient_add_stop(&run, stops[stop]);
    }
    return run;
}

// The centre of the n-th stop mark inside the editor of that label, in window points: read off the
// frame the editor last declared, since a staged press aimed anywhere else fails by landing on
// nothing - which is the one way a golden page quietly loses its subject. A mark is the editor's if
// the editor is **any** of its ancestors: the first cut asked for the track's parent alone, and the
// strip the ramp and the track share now put a box between them - the
// page lost its selected stop without a word, and only the diff said so.
static vector2_t _page_stop_mark(ui::builder_t frame, const char *label, uint32_t ordinal)
{
    uint32_t count = 0;
    const ui::_element_t *elements = ui::_frame_elements(ui::context(frame), &count);
    uint64_t control = ui::id(frame, label);
    uint32_t seen = 0;
    for (uint32_t index = 1; elements && index < count; index++)
    {
        const ui::_element_t &element = elements[index];
        bool mark = element.name && strcmp(element.name, "stop") == 0;
        bool inside = false;
        for (uint32_t ancestor = mark ? element.parent : 0; ancestor && !inside; ancestor = elements[ancestor].parent)
        {
            inside = elements[ancestor].id == control;
        }
        if (inside && seen++ == ordinal)
        {
            return _window_point(frame, {element.rectangle.x + element.rectangle.width * 0.5f, element.rectangle.y + element.rectangle.height * 0.5f});
        }
    }
    return {};
}

static void _declare_gradients_page(ui::builder_t frame, page_t *page, uint32_t frame_index)
{
    const ui::theme_t &theme = page->theme;
    if (frame_index == 0)
    {
        // Set by every run, as the levels page's values are: the staged click changes the editor's
        // own state and a second backend has to start from the same run the first did.
        const gradient_stop_t five[5] = {{0.0f, {0.98f, 0.86f, 0.36f, 1.0f}, 0.0f}, {0.24f, {0.96f, 0.52f, 0.24f, 1.0f}, 0.0f}, {0.5f, {0.84f, 0.24f, 0.44f, 1.0f}, 0.3f}, {0.76f, {0.44f, 0.2f, 0.6f, 1.0f}, 0.0f}, {1.0f, {0.12f, 0.1f, 0.34f, 1.0f}, 0.0f}};
        page->editor_five = _page_run(five, 5);
        const gradient_stop_t alpha[3] = {{0.0f, {0.2f, 0.6f, 1.0f, 1.0f}, 0.0f}, {0.5f, {0.2f, 0.6f, 1.0f, 0.0f}, 0.0f}, {1.0f, {1.0f, 0.45f, 0.2f, 1.0f}, 0.0f}};
        page->editor_alpha = _page_run(alpha, 3);
        const gradient_stop_t pair[2] = {{0.0f, {0.92f, 0.12f, 0.14f, 1.0f}, 0.0f}, {1.0f, {0.12f, 0.3f, 0.96f, 1.0f}, 0.0f}};
        page->editor_srgb = _page_run(pair, 2, color_space_t::srgb);
        page->editor_oklab = _page_run(pair, 2, color_space_t::oklab);
        const gradient_stop_t three[3] = {{0.0f, {0.1f, 0.2f, 0.55f, 1.0f}, 0.0f}, {0.5f, {0.95f, 0.85f, 0.4f, 1.0f}, 0.0f}, {1.0f, {0.85f, 0.3f, 0.25f, 1.0f}, 0.0f}};
        page->editor_radial = _page_run(three, 3);
        page->editor_repeat = _page_run(three, 3, color_space_t::srgb, gradient_spread_t::repeat);
        page->editor_disabled = _page_run(three, 3);
        page->editor_field = _page_run(five, 5, color_space_t::oklab);
        page->geometry_radial = {.kind = gradient_kind_t::radial}; // no points: the kind's own placement, which the fields show resolved
        page->geometry_repeat = {gradient_kind_t::linear, {0.0f, 0.5f}, {0.25f, 0.5f}};
        page->drag_from = {};
    }
    ui::begin_box(frame, {.width = ui::fixed(page->size.x),
                          .height = ui::fixed(page->size.y),
                          .direction = ui::direction_t::row,
                          .gap = ui::points(16.0f),
                          .padding = ui::edges(12.0f),
                          .style = {.fill = ui::solid(theme.background)}});

    ui::begin_box(frame, {.id = "left", .width = ui::fixed(296.0f), .gap = ui::points(4.0f)});
    ui::text_muted(frame, "five stops, the middle one selected");
    // Under a forced `focused` scope - a headless run has no keyboard, and an editor drawn without
    // its ring is not drawn as the thing that holds one. The selection is a real click, staged.
    ui::push_forced_state(frame, ui::control_state_t::focused);
    ui::gradient_editor(frame, "five", &page->editor_five);
    ui::pop_forced_state(frame);
    if (frame_index >= 1)
    {
        page->drag_from = _page_stop_mark(frame, "five", 2);
    }
    ui::spacer(frame, 6.0f);
    ui::text_muted(frame, "alpha: a transparent stop");
    ui::gradient_editor(frame, "alpha", &page->editor_alpha, {.alpha = true, .no_settings = true});
    ui::spacer(frame, 6.0f);
    ui::text_muted(frame, "the same two stops in sRGB...");
    ui::gradient_editor(frame, "in srgb", &page->editor_srgb, {.no_settings = true});
    ui::text_muted(frame, "...and in OKLab");
    ui::gradient_editor(frame, "in oklab", &page->editor_oklab, {.no_settings = true});
    ui::spacer(frame, 6.0f);
    ui::text_muted(frame, "the field, shut and open");
    ui::gradient_field(frame, "Shut", &page->editor_field, {.width = 220.0f});
    if (frame_index == 4)
    {
        // The field's layer, named under its id exactly as gradient_field names it: a headless run
        // has no pointer to press the swatch with, so it is asked for from where a press would.
        // **After** the staged click, not before it: a press outside an open popup is spent
        // dismissing it and never reaches the item beneath, so a layer staged open at frame 0 is
        // closed by the click and takes the click with it. The field is the last thing in its
        // column, so the layer drops into room nothing else is drawn in.
        ui::open(frame, ui::child_id(ui::id(frame, "Open"), "editor"), {.kind = ui::layer_kind_t::popup, .anchor_id = ui::id(frame, "Open"), .placement = {.gap = 4.0f}});
    }
    ui::gradient_field(frame, "Open", &page->editor_field, {.width = 220.0f, .editor = {.no_settings = true}});
    ui::end_box(frame);

    ui::begin_box(frame, {.id = "right", .width = ui::fixed(296.0f), .gap = ui::points(4.0f)});
    ui::text_muted(frame, "radial, laid by its kind's own placement");
    ui::gradient_editor(frame, "radial", &page->editor_radial, {.geometry = &page->geometry_radial});
    ui::spacer(frame, 6.0f);
    ui::text_muted(frame, "repeat, over a quarter of the box");
    ui::gradient_editor(frame, "repeat", &page->editor_repeat, {.geometry = &page->geometry_repeat});
    ui::spacer(frame, 6.0f);
    ui::text_muted(frame, "disabled");
    ui::gradient_editor(frame, "disabled", &page->editor_disabled, {.no_settings = true, .disabled = true});
    ui::end_box(frame);

    ui::end_box(frame);
}

static void _declare_levels_page(ui::builder_t frame, page_t *page, uint32_t frame_index)
{
    const ui::theme_t &theme = page->theme;
    if (frame_index == 0)
    {
        // Set by every run rather than once at startup: the staged drag writes the master's value,
        // which is the app's and outlives the context - so a value set once starts the second
        // backend from where the first one's drag left the handle. That is a different gesture
        // and a different picture, and a golden that passes only when its backends run in order.
        page->levels_master = {.master = {.input_black = 0.18f, .input_gamma = 1.35f, .input_white = 0.86f, .output_black = 0.06f}};
        page->levels_channel = {.channel = {{.input_black = 0.25f, .input_white = 0.78f}}};
        page->levels_disabled = {.master = {.input_black = 0.3f}};
    }
    ui::begin_box(frame, {.width = ui::grow(),
                          .height = ui::grow(),
                          .direction = ui::direction_t::row,
                          .gap = ui::points(14.0f),
                          .padding = ui::edges(12.0f),
                          .style = {.fill = ui::solid(theme.background)}});

    ui::begin_box(frame, {.id = "left", .width = ui::fixed(206.0f), .gap = ui::points(3.0f)});
    ui::text_muted(frame, "luminance");
    ui::histogram_view(frame, &page->histogram, {.height = 58.0f, .channels = ui::HISTOGRAM_LUMINANCE, .key = 1});
    ui::text_muted(frame, "three channels overlaid");
    ui::histogram_view(frame, &page->histogram, {.height = 58.0f, .channels = ui::HISTOGRAM_RGB, .key = 2});
    ui::text_muted(frame, "logarithmic, clipped");
    ui::histogram_view(frame, &page->histogram, {.height = 58.0f, .channels = ui::HISTOGRAM_LUMINANCE, .logarithmic = true, .clipping = true, .key = 3});
    ui::spacer(frame, 4.0f);
    ui::text_muted(frame, "Curves: square, a backdrop");
    if (frame_index == 0)
    {
        static const uint32_t SELECTED[] = {1}; // the one point between the locked ends
        ui::curve_editor_select(frame, "##photoshop", SELECTED, 1);
    }
    ui::curve_editor(frame, "##photoshop", &page->curve_photoshop,
                     {.width = 152.0f,
                      .height = 152.0f,
                      .square = true,
                      .lock_ends = true,
                      .no_handles = true,
                      .backdrop = &page->histogram,
                      .backdrop_channel = ui::HISTOGRAM_LUMINANCE});
    ui::end_box(frame);

    ui::begin_box(frame, {.id = "right", .width = ui::grow(), .direction = ui::direction_t::row, .gap = ui::points(10.0f)});
    ui::begin_box(frame, {.id = "master", .width = ui::fixed(210.0f), .gap = ui::points(3.0f)});
    ui::text_muted(frame, "the master, black dragged in");
    // A **staged drag** on the black handle rather than a forced `focused` scope: a forced scope
    // rings every field in the column as well, which is a picture of the ring and not of the
    // control. What shows is the handle where a real gesture left it and the three fields
    // agreeing with it, which is the half of "two doors on one number" only a picture checks.
    ui::levels(frame, "##master", &page->levels_master, {.histogram = &page->histogram});
    if (frame_index <= 3)
    {
        // Where the runner presses, read off the element the control declared - never a pair of
        // numbers, which would stop being inside what it was aimed at the moment the column moved.
        // Read up to the frame the press is staged from and **not after**: from there on the
        // handle moves with the drag, and a travel measured from wherever it has got to is a
        // target that runs one step further away every frame. One press, one travel of 26 points.
        uint64_t strip = ui::child_id(ui::id(frame, "##master"), "input_track");
        ui::element_result_t handle = ui::element_result(frame, ui::child_id(strip, "black"));
        page->drag_from = handle.present ? _window_point(frame, {handle.rectangle.x + handle.rectangle.width * 0.5f, handle.rectangle.y + handle.rectangle.height * 0.5f}) : vector2_t{};
        page->drop_at = handle.present ? _window_point(frame, {handle.rectangle.x + handle.rectangle.width * 0.5f + 26.0f * ui::scale(frame), handle.rectangle.y + handle.rectangle.height * 0.5f}) : vector2_t{};
    }
    ui::end_box(frame);
    ui::begin_box(frame, {.id = "compact", .width = ui::grow(), .gap = ui::points(3.0f)});
    ui::text_muted(frame, "the red channel");
    // The control's own dropdown on Red, asked for through the door an app's channel tabs use -
    // which of the four it shows is its state, so a headless run asks rather than forcing it. The
    // histogram behind the handles follows the channel with nothing said, and so do the numbers:
    // red's own black and white, which the master's are not.
    if (frame_index == 0)
    {
        ui::levels_set_channel(frame, "##channel", ui::levels_channel_t::red);
    }
    ui::levels(frame, "##channel", &page->levels_channel, {.no_output = true, .no_auto = true, .histogram = &page->histogram});
    ui::spacer(frame, 6.0f);
    ui::text_muted(frame, "disabled");
    ui::push_forced_state(frame, ui::control_state_t::disabled);
    ui::levels(frame, "##disabled", &page->levels_disabled,
               {.no_output = true, .no_channel = true, .no_auto = true, .histogram = &page->histogram, .disabled = true});
    ui::pop_forced_state(frame);
    ui::end_box(frame);
    ui::end_box(frame);

    ui::end_box(frame);
}

static void _declare_curves_page(ui::builder_t frame, page_t *page, uint32_t frame_index)
{
    const ui::theme_t &theme = page->theme;
    ui::begin_box(frame, {.width = ui::grow(),
                          .height = ui::grow(),
                          .direction = ui::direction_t::row,
                          .gap = ui::points(16.0f),
                          .padding = ui::edges(12.0f),
                          .style = {.fill = ui::solid(theme.background)}});

    ui::begin_box(frame, {.id = "left", .width = ui::fixed(196.0f), .gap = ui::points(4.0f)});
    ui::text_muted(frame, "tone: square, ends locked");
    // One point selected, and under a forced `focused` scope - a headless run has no keyboard, and
    // an editor drawn without its ring is not drawn as the thing that holds one.
    if (frame_index == 0)
    {
        static const uint32_t SELECTED[] = {1};
        ui::curve_editor_select(frame, "##tone", SELECTED, 1);
    }
    ui::push_forced_state(frame, ui::control_state_t::focused);
    ui::curve_editor(frame, "##tone", &page->curve_tone,
                     {.width = 190.0f, .height = 150.0f, .square = true, .lock_ends = true, .no_handles = true});
    ui::pop_forced_state(frame);
    ui::spacer(frame, 4.0f);
    ui::text_muted(frame, "constant: a step");
    ui::curve_editor(frame, "##step", &page->curve_step, {.width = 190.0f, .height = 96.0f});
    ui::spacer(frame, 4.0f);
    ui::text_muted(frame, "three channels, red active");
    {
        // The others are read only and drawn faded: the caller swaps which curve_t * is `curve` to
        // change the active channel, which is what makes this one editor and not three.
        static const color_t CHANNEL_COLORS[2] = {{0.35f, 0.78f, 0.42f, 1.0f}, {0.38f, 0.60f, 0.95f, 1.0f}};
        const ui::curve_t *others[2] = {&page->curve_green, &page->curve_blue};
        ui::curve_editor(frame, "##rgb", &page->curve_red,
                         {.width = 190.0f,
                          .height = 118.0f,
                          .others = others,
                          .other_colors = CHANNEL_COLORS,
                          .other_count = 2,
                          .color = {0.93f, 0.36f, 0.36f, 1.0f}});
    }
    ui::end_box(frame);

    ui::begin_box(frame, {.id = "right", .width = ui::grow(), .gap = ui::points(4.0f)});
    ui::text_muted(frame, "an easing: both handles, and a read-out");
    if (frame_index == 0)
    {
        // Both ends: an easing's two `free` handles are one at each end, so selecting one shows
        // half of what the panel is for.
        static const uint32_t SELECTED[] = {0, 1};
        ui::curve_editor_select(frame, "##easing", SELECTED, 2);
    }
    ui::push_forced_state(frame, ui::control_state_t::focused);
    // The read-out rides on this panel rather than on one of its own: it draws only while the
    // pointer is in the plot, and there is one staged pointer, so a second panel for it would be
    // a second plot the layer below has to be drawn over. What is pictured is the same thing.
    ui::curve_editor(frame, "##easing", &page->curve_easing_shape,
                     {.width = 240.0f, .height = 150.0f, .interactions = ui::CURVE_INTERACTIVE, .readout = true, .decimals = 2});
    ui::pop_forced_state(frame);
    {
        // The staged pointer's place comes from the editor's **own solved rectangle** and never
        // from a pair of numbers: a staged coordinate that stops being inside what it was aimed at
        // fails silently, by drawing nothing, which is the one way a golden page quietly loses its
        // subject.
        ui::element_result_t solved = ui::element_result(frame, ui::id(frame, "##easing"));
        float32_t points_scale = ui::scale(frame);
        page->hover_at = _window_point(frame, {solved.rectangle.x + 150.0f * points_scale, solved.rectangle.y + 96.0f * points_scale});
    }
    ui::spacer(frame, 4.0f);
    ui::text_muted(frame, "the field, shut and open");
    ui::curve_field(frame, "Fade", &page->curve_field_value, {.width = 240.0f});
    if (frame_index == 0)
    {
        // The field's layer, named under its id exactly as curve_field names it: a headless run has
        // no pointer to press the thumbnail with, so it is asked for from where a press would.
        ui::open(frame, ui::child_id(ui::id(frame, "Open"), "editor"),
                 {.kind = ui::layer_kind_t::popup, .anchor_id = ui::id(frame, "Open"), .placement = {.gap = 4.0f}});
    }
    // Sized so the layer fits *below* its field rather than flipping over the read-out above it -
    // the flip is the core's own rule and right, but a picture of one editor over another says
    // less about either than two that can both be seen.
    ui::curve_field(frame, "Open", &page->curve_field_value, {.width = 240.0f, .popup_width = 210.0f, .popup_height = 86.0f});
    ui::end_box(frame);

    ui::end_box(frame);
}

static void _declare_charts_page(ui::builder_t frame, page_t *page)
{
    _chart_fill(page);
    static const char *WEEKDAYS[7] = {"Mon", "Tue", "Wed", "Thu", "Fri", "Sat", "Sun"};
    static const char *SHARES[5] = {"Core", "Text", "Graphics", "Audio", "Jobs"};
    ui::series_t first = {.x = ui::channel(page->chart_x), .y = ui::channel(page->chart_a), .count = 96, .ordered = true};
    ui::series_t second = {.x = ui::channel(page->chart_x), .y = ui::channel(page->chart_b), .count = 96, .ordered = true};
    ui::series_t third = {.x = ui::channel(page->chart_x), .y = ui::channel(page->chart_c), .count = 96, .ordered = true};
    ui::series_t bars = {.y = ui::channel(page->chart_bar_values), .count = 7};
    ui::series_t bars_second = {.y = ui::channel(page->chart_bar_second), .count = 7};
    ui::series_t over_time = {.x = ui::channel(page->chart_times), .y = ui::channel(page->chart_over_time), .count = 96, .ordered = true};
    ui::series_t cloud = {.x = ui::channel(page->chart_scatter_x),
                          .y = ui::channel(page->chart_scatter_y),
                          .size = ui::channel(page->chart_scatter_size),
                          .count = 160};
    ui::series_t spread = {.y = ui::channel(page->chart_spread), .count = 120};
    ui::series_t candles = {.y = ui::channel(page->chart_close),
                            .low = ui::channel(page->chart_low),
                            .high = ui::channel(page->chart_high),
                            .open = ui::channel(page->chart_open),
                            .count = 48};
    ui::series_t heat = {.y = ui::channel(page->chart_heat_values), .count = 6 * 10};
    ui::series_t shares = {.y = ui::channel(page->chart_shares), .count = 5};

    ui::begin_box(frame, {.id = "page",
                          .direction = ui::direction_t::column,
                          .width = ui::grow(),
                          .height = ui::grow(),
                          .gap = ui::points(6.0f),
                          .padding = ui::edges(8.0f, 8.0f),
                          .style = {.fill = ui::solid(page->theme.background)}});

    ui::begin_box(frame, {.id = "row1", .direction = ui::direction_t::row, .width = ui::grow(), .height = ui::grow(), .gap = ui::points(6.0f)});
    _chart_card(frame, "lines", page);
    ui::begin_chart(frame, &page->chart_lines,
                    {.title = "Lines",
                     .x = {.grid = true},
                     .y = {.grid = true, .minor_grid = true},
                     .legend = {.side = ui::side_t::right},
                     .box = {.id = "lines"}});
    ui::chart_line(frame, &page->chart_lines, first, {.style = {.label = "sine"}});
    ui::chart_line(frame, &page->chart_lines, second, {.style = {.label = "step"}, .step = ui::step_mode_t::after});
    ui::chart_line(frame, &page->chart_lines, third, {.style = {.label = "walk"}, .markers = true});
    ui::chart_reference(frame, &page->chart_lines, {.text = "target", .horizontal = true, .value = 60.0});
    ui::end_chart(frame, &page->chart_lines);
    ui::end_box(frame);
    _chart_card(frame, "bars", page);
    ui::begin_chart(frame, &page->chart_bars,
                    {.title = "Grouped bars",
                     .x = {.kind = ui::scale_kind_t::band, .names = WEEKDAYS, .name_count = 7},
                     .y = {.grid = true},
                     .legend = {.hidden = true},
                     .box = {.id = "bars"}});
    ui::chart_bar(frame, &page->chart_bars, bars, {.style = {.label = "a"}, .corner_radius = ui::points(3.0f)});
    ui::chart_error_bars(frame, &page->chart_bars, bars_second, {.relative = true});
    ui::end_chart(frame, &page->chart_bars);
    ui::end_box(frame);
    _chart_card(frame, "time", page);
    ui::begin_chart(frame, &page->chart_time,
                    {.title = "Calendar ladder",
                     // pinned: the ladder's month boundaries are the point of this panel, and a
                     // scale that read the machine's offset would draw a different picture abroad
                     .x = {.kind = ui::scale_kind_t::time, .time_offset = 0, .grid = true},
                     .y = {.grid = true, .unit = "ms"},
                     .legend = {.hidden = true},
                     .crosshair = true,
                     .readout = true, // opt-in: a read-out follows the *pointer*, which is a different question from what a mark says
                     // The **probe**: the crosshair, its two axis read-outs and the tooltip are the
                     // numbers a reader needs, and a headless run has no mouse to rest anywhere -
                     // so the page asks for them through the door a synchronised dashboard
                     // crosshair uses. It is on the time panel rather than the lines one for two
                     // reasons: the read-out's *calendar* formatting is the more interesting path,
                     // and a tooltip over a 190-point panel covers most of it, which on the lines
                     // panel would cost the three series and the reference line their coverage.
                     .probe = {.set = true, .nanoseconds = page->chart_times[40]},
                     .box = {.id = "time"}});
    ui::chart_area(frame, &page->chart_time, over_time, {}); // the fill under the line, and not a second legend or tooltip row of its own
    ui::chart_line(frame, &page->chart_time, over_time, {.style = {.label = "latency"}});
    ui::end_chart(frame, &page->chart_time);
    ui::end_box(frame);
    ui::end_box(frame);

    ui::begin_box(frame, {.id = "row2", .direction = ui::direction_t::row, .width = ui::grow(), .height = ui::grow(), .gap = ui::points(6.0f)});
    _chart_card(frame, "scatter", page);
    ui::begin_chart(frame, &page->chart_scatter,
                    {.title = "Bubbles",
                     .x = {.grid = true},
                     .y = {.grid = true},
                     .legend = {.hidden = true},
                     .crosshair = true,
                     // The second probe, and it is here rather than anywhere else for what this
                     // panel's tooltip has to show: a mark with **no label** answering (nothing on
                     // this chart is named, and a mark that said nothing would leave the reader
                     // measuring a bubble by eye), and a **channel** row - the size channel's own
                     // number, which is the one quantity the drawing encodes and the axes cannot say.
                     .probe = {.set = true, .x = 5.5},
                     .box = {.id = "scatter"}});
    ui::chart_scatter(frame, &page->chart_scatter, cloud,
                      {.size_channel = true, .minimum_size = 3.0f, .maximum_size = 13.0f, .size_label = "weight"});
    ui::end_chart(frame, &page->chart_scatter);
    ui::end_box(frame);
    _chart_card(frame, "histogram", page);
    ui::begin_chart(frame, &page->chart_histogram,
                    {.title = "Histogram", .y = {.grid = true}, .legend = {.hidden = true}, .box = {.id = "histogram"}});
    ui::chart_histogram(frame, &page->chart_histogram, spread, {});
    ui::end_chart(frame, &page->chart_histogram);
    ui::end_box(frame);
    _chart_card(frame, "candles", page);
    ui::begin_chart(frame, &page->chart_candles,
                    {.title = "Candlestick", .y = {.grid = true}, .legend = {.hidden = true}, .box = {.id = "candles"}});
    ui::chart_candlestick(frame, &page->chart_candles, candles, {});
    ui::end_chart(frame, &page->chart_candles);
    ui::end_box(frame);
    ui::end_box(frame);

    ui::begin_box(frame, {.id = "row3", .direction = ui::direction_t::row, .width = ui::grow(), .height = ui::grow(), .gap = ui::points(6.0f)});
    _chart_card(frame, "box", page);
    ui::begin_chart(frame, &page->chart_box, {.title = "Box plot", .y = {.grid = true}, .legend = {.hidden = true}, .box = {.id = "box"}});
    ui::chart_box(frame, &page->chart_box, spread, {});
    ui::end_chart(frame, &page->chart_box);
    ui::end_box(frame);
    _chart_card(frame, "heat", page);
    ui::begin_chart(frame, &page->chart_heat,
                    {.title = "Heatmap", .x = {.hidden = true}, .y = {.hidden = true}, .legend = {.hidden = true}, .box = {.id = "heat"}});
    ui::chart_heatmap(frame, &page->chart_heat, heat, {.columns = 10, .rows = 6, .gap = 1.0f, .colorbar = true});
    ui::end_chart(frame, &page->chart_heat);
    ui::end_box(frame);
    _chart_card(frame, "pie", page);
    ui::begin_chart(frame, &page->chart_pie,
                    {.title = "Donut", .x = {.hidden = true}, .y = {.hidden = true}, .legend = {.hidden = true}, .box = {.id = "pie"}});
    ui::chart_pie(frame, &page->chart_pie, shares, {.hole = 0.5f, .names = SHARES, .name_count = 5});
    ui::end_chart(frame, &page->chart_pie);
    ui::end_box(frame);
    ui::end_box(frame);

    // the sparkline: not a chart at all, and the one mark whose whole point is being inline
    ui::begin_box(frame, {.id = "sparks", .direction = ui::direction_t::row, .width = ui::grow(), .height = ui::fixed(26.0f), .gap = ui::points(8.0f), .align_y = ui::alignment_t::center});
    ui::text(frame, "sparklines");
    for (uint32_t index = 0; index < 3; index++)
    {
        ui::series_t trend = {.y = ui::channel(page->chart_a + index * 24), .count = 40};
        ui::chart_sparkline(frame, trend,
                            {.color = ui::chart_series_color(ui::context(frame), index), .area = index == 1, .markers = true, .box = {.id = "spark", .key = index, .width = ui::grow(), .height = ui::fixed(20.0f)}});
    }
    ui::end_box(frame);
    ui::end_box(frame);
}

// In space. A still picture is the only check for the drawing order, and the **second azimuth** is
// the half that matters: a quadrant getting the traversal wrong is invisible from the one angle
// it happens to be right at, which is exactly how the inverted walk survived its first picture.
// Charts at a scale of 2: a solved rectangle is in **pixels** and a chart measures in its element's
// own points, so a chart that read one as the other was laid out at twice its size and clipped to
// its top-left quarter - no x axis, half the domain, a quarter of the donut, a surface in a corner.
// Every other page is at 1, where the two agree, which is why none of them could show it. What to
// look for: each panel whole inside its card - both axes and the legend on the lines, the whole ring
// of the donut, the surface's box, and three sparklines the width of their row.
static void _declare_charts_scale_page(ui::builder_t frame, page_t *page)
{
    _chart_fill(page);
    static const char *SHARES[5] = {"Core", "Text", "Graphics", "Audio", "Jobs"};
    ui::series_t first = {.x = ui::channel(page->chart_x), .y = ui::channel(page->chart_a), .count = 96, .ordered = true};
    ui::series_t second = {.x = ui::channel(page->chart_x), .y = ui::channel(page->chart_b), .count = 96, .ordered = true};
    ui::series_t shares = {.y = ui::channel(page->chart_shares), .count = 5};
    ui::series_t surface = {.y = ui::channel(page->chart_surface_values), .count = 25 * 25};

    ui::begin_box(frame, {.id = "page",
                          .direction = ui::direction_t::column,
                          .width = ui::grow(),
                          .height = ui::grow(),
                          .gap = ui::points(6.0f),
                          .padding = ui::edges(8.0f, 8.0f),
                          .style = {.fill = ui::solid(page->theme.background)}});
    ui::begin_box(frame, {.id = "row1", .direction = ui::direction_t::row, .width = ui::grow(), .height = ui::grow(), .gap = ui::points(6.0f)});
    _chart_card(frame, "lines", page);
    ui::begin_chart(frame, &page->chart_scale_lines,
                    {.title = "Lines", .x = {.grid = true}, .y = {.grid = true}, .legend = {.side = ui::side_t::right}, .box = {.id = "lines"}});
    ui::chart_line(frame, &page->chart_scale_lines, first, {.style = {.label = "sine"}});
    ui::chart_line(frame, &page->chart_scale_lines, second, {.style = {.label = "step"}, .step = ui::step_mode_t::after});
    ui::end_chart(frame, &page->chart_scale_lines);
    ui::end_box(frame);
    _chart_card(frame, "pie", page);
    ui::begin_chart(frame, &page->chart_scale_pie,
                    {.title = "Donut", .x = {.hidden = true}, .y = {.hidden = true}, .legend = {.hidden = true}, .box = {.id = "pie"}});
    ui::chart_pie(frame, &page->chart_scale_pie, shares, {.hole = 0.5f, .names = SHARES, .name_count = 5});
    ui::end_chart(frame, &page->chart_scale_pie);
    ui::end_box(frame);
    ui::end_box(frame);
    ui::begin_box(frame, {.id = "row2", .direction = ui::direction_t::row, .width = ui::grow(), .height = ui::grow(), .gap = ui::points(6.0f)});
    _chart_card(frame, "surface", page);
    ui::begin_chart3(frame, &page->chart_scale_surface,
                     {.title = "Surface",
                      .camera = {.azimuth = 0.7f, .elevation = 0.45f, .distance = 2.6f},
                      .box = true,
                      .grid_walls = true,
                      .axis_labels = true,
                      .box_options = {.id = "surface"}});
    ui::chart3_surface(frame, &page->chart_scale_surface, surface, {.columns = 25, .rows = 25, .color_channel = true});
    ui::end_chart3(frame, &page->chart_scale_surface);
    ui::end_box(frame);
    _chart_card(frame, "sparklines", page);
    ui::text(frame, "sparklines");
    for (uint32_t index = 0; index < 3; index++)
    {
        ui::series_t trend = {.y = ui::channel(page->chart_a + index * 24), .count = 40};
        ui::chart_sparkline(frame, trend,
                            {.color = ui::chart_series_color(ui::context(frame), index),
                             .area = index == 1,
                             .markers = true,
                             .box = {.id = "spark", .key = index, .width = ui::grow(), .height = ui::fixed(20.0f)}});
    }
    ui::end_box(frame);
    ui::end_box(frame);
    ui::end_box(frame);
}

static void _declare_charts3_page(ui::builder_t frame, page_t *page)
{
    _chart_fill(page);
    ui::series_t surface = {.y = ui::channel(page->chart_surface_values), .count = 25 * 25};
    ui::series_t cloud = {.x = ui::channel(page->chart_cloud_x),
                          .y = ui::channel(page->chart_cloud_y),
                          .high = ui::channel(page->chart_cloud_z),
                          .count = 220};
    ui::series_t field = {.y = ui::channel(page->chart_field_values), .count = 36};

    ui::begin_box(frame, {.id = "page",
                          .direction = ui::direction_t::column,
                          .width = ui::grow(),
                          .height = ui::grow(),
                          .gap = ui::points(6.0f),
                          .padding = ui::edges(8.0f, 8.0f),
                          .style = {.fill = ui::solid(page->theme.background)}});
    ui::begin_box(frame, {.id = "row1", .direction = ui::direction_t::row, .width = ui::grow(), .height = ui::grow(), .gap = ui::points(6.0f)});
    _chart_card(frame, "surface", page);
    ui::begin_chart3(frame, &page->chart_surface,
                     {.title = "Surface",
                      .camera = {.azimuth = 0.7f, .elevation = 0.45f, .distance = 2.6f},
                      .box = true,
                      .grid_walls = true,
                      .axis_labels = true,
                      .box_options = {.id = "surface"}});
    ui::chart3_surface(frame, &page->chart_surface, surface, {.columns = 25, .rows = 25, .color_channel = true});
    ui::end_chart3(frame, &page->chart_surface);
    ui::end_box(frame);
    _chart_card(frame, "turned", page);
    ui::begin_chart3(frame, &page->chart_surface_turned,
                     {.title = "The same, turned",
                      // the opposite octant, where an inverted traversal shows at once
                      .camera = {.azimuth = 0.7f + 3.14159f, .elevation = 0.5f, .distance = 2.6f},
                      .box = true,
                      .box_options = {.id = "turned"}});
    ui::chart3_surface(frame, &page->chart_surface_turned, surface, {.columns = 25, .rows = 25, .wireframe = true, .color_channel = true});
    ui::end_chart3(frame, &page->chart_surface_turned);
    ui::end_box(frame);
    ui::end_box(frame);

    ui::begin_box(frame, {.id = "row2", .direction = ui::direction_t::row, .width = ui::grow(), .height = ui::grow(), .gap = ui::points(6.0f)});
    _chart_card(frame, "cloud", page);
    ui::begin_chart3(frame, &page->chart_cloud,
                     {.title = "Point cloud", .camera = {.azimuth = -0.6f, .elevation = 0.3f, .distance = 2.6f}, .box = true, .box_options = {.id = "cloud"}});
    ui::chart3_scatter(frame, &page->chart_cloud, cloud, {.color_channel = true});
    ui::end_chart3(frame, &page->chart_cloud);
    ui::end_box(frame);
    _chart_card(frame, "field", page);
    ui::begin_chart3(frame, &page->chart_field,
                     {.title = "Bar field",
                      .camera = {.azimuth = 0.9f, .elevation = 0.55f, .distance = 2.6f},
                      .box = true,
                      .grid_walls = true,
                      .box_options = {.id = "field"}});
    ui::chart3_bar(frame, &page->chart_field, field, {.columns = 6, .rows = 6, .color_channel = true});
    ui::end_chart3(frame, &page->chart_field);
    ui::end_box(frame);
    ui::end_box(frame);
    ui::end_box(frame);
}

static void _declare_page(ui::context_t context, ui::builder_t frame, page_t *page)
{
    const ui::theme_t &theme = page->theme;
    ui::begin_box(frame, {.width = ui::grow(), .height = ui::grow(), .gap = ui::points(12.0f), .padding = ui::edges(16.0f), .style = {.fill = ui::solid(theme.background)}});
    _declare_rects(frame, page);
    _declare_images(frame, page);
    _declare_strokes(frame, page);
    _declare_clips_and_paths(frame, page);
    _declare_text_runs(context, frame, page);
    // a floating root above everything: a popup-like box with a shadow, below the scroll container
    ui::_begin_floating(frame, {.width = ui::fixed(110.0f), .height = ui::fixed(48.0f), .padding = ui::edges(8.0f), .style = {.fill = ui::solid(theme.background_raised), .border = ui::solid(theme.border), .border_width = ui::pixels(1.0f), .corner_radius = ui::corners(6.0f), .shadow = theme.shadow.a > 0.0f ? ui::shadow_t{.blur = ui::points(12.0f), .offset = {0.0f, 4.0f}, .color = theme.shadow} : ui::shadow_t{.blur = ui::points(12.0f), .offset = {0.0f, 4.0f}, .color = {0.0f, 0.0f, 0.0f, 0.5f}}}}, page->scroll_id, {}, false, {.side = ui::side_t::below, .align = ui::alignment_t::start, .gap = 6.0f}, "popup", ui::here());
    ui::box(frame, {.width = ui::grow(), .height = ui::fixed(10.0f), .style = {.fill = ui::solid(theme.text_muted), .corner_radius = ui::corners(5.0f)}});
    ui::end_box(frame);
    ui::end_box(frame);
    // the overlay: a marquee
    ui::render_buffer_t overlay = ui::overlay_render(frame);
    ui::add_rect(overlay, {300.0f, 300.0f, 200.0f, 120.0f}, {.fill = ui::solid({0.3f, 0.6f, 1.0f, 0.15f}), .border = ui::solid({0.3f, 0.6f, 1.0f, 1.0f}), .border_width = ui::pixels(1.0f)});
}

// ---- the text page ---------------------------------------------------------------------------
// The faces at several sizes, a paragraph wrapped in three alignments, truncation at both ends
// and a token broken per character, a code block in the monospace face with a tab, decorations
// and a gradient paint through add_text, icons through add_icon, text inside a transform root,
// and a scrolled column of lines.

// **Color glyphs**, from the vendored color fonts only - a golden never draws this machine's: Noto's
// CBDT 😀 and 🇯 borrowed by Inter at 12, 16 and 24 points, each fitted to its line - its 😀 as tall as the line's ascent
// plus descent and centred on it - and at half the text's opacity; and Bungee Color's COLR layers as their own style,
// at 28 and 40 points. What the picture checks that no case can: the color, the sharpness beside the letters, and that
// no line moves for the emoji on it.
// **Inline code in prose**: a paragraph in Inter with three code spans in JetBrains Mono, each given room before
// and after by its span's inset and a fill behind it by its run - the second wrapped across two lines, square where the
// wrap cut it and round at its own ends. The context's theme, so the light page shows the light preset's.
static void _declare_inline_code_page(ui::context_t context, ui::builder_t frame, page_t *page)
{
    PYCO_UNUSED(page);
    const ui::theme_t &theme = ui::theme(frame);
    text::context_t atlas = ui::text_context(context);
    float32_t scale = ui::scale(frame);
    ui::begin_box(frame, {.width = ui::grow(), .height = ui::grow(), .padding = ui::edges(16.0f), .style = {.fill = ui::solid(theme.background)}});
    ui::element_t canvas = ui::box(frame, {.width = ui::fixed(260.0f), .height = ui::fixed(150.0f)});
    ui::render_buffer_t buffer = ui::element_render(frame, canvas);
    const char *prose = "Call open_url with a string_t and check that the scheme is allowed before the link is opened.";
    const uint32_t code[3][2] = {{5, 13}, {21, 39}, {49, 55}}; // "open_url", "string_t and check" (long enough for the wrap to cut it), "scheme"
    text::text_style_t style = {text::builtin_face(atlas, text::font_t::inter), 15.0f * scale};
    text::text_style_t mono = {text::builtin_face(atlas, text::font_t::jetbrains_mono), 13.0f * scale};
    text::span_t spans[3] = {};
    ui::text_run_t runs[3] = {};
    for (uint32_t index = 0; index < 3; index++)
    {
        spans[index] = {code[index][0], code[index][1], mono, 4.0f * scale, 4.0f * scale};
        runs[index].byte_begin = code[index][0];
        runs[index].byte_end = code[index][1];
        runs[index].paint = ui::solid(theme.text);
        runs[index].background = ui::solid(theme.background_recessed);
        runs[index].background_radius = 3.0f;
        runs[index].background_padding = {0.0f, 1.0f};
    }
    text::paragraph_t paragraph = text::layout(atlas, style, string(prose), {.wrap = text::wrap_t::word_then_character, .width = 260.0f * scale, .spans = spans, .span_count = 3}, ui::allocator(context));
    ui::add_text(buffer, paragraph, {0.0f, 0.0f}, ui::solid(theme.text_muted), runs, 3);
    text::free_paragraph(&paragraph, ui::allocator(context));
    ui::end_box(frame);
}

// **Code blocks**: a psl block whose comment opens on one line and closes on the next (the state threaded),
// a tab in it at its stop; a pdoc block; a plain block wider than its box, at its offset 0 and again scrolled sideways
// by 60 points - each a scroll container of its own, its scrollbar's room below its lines. The context's theme, so the
// light page shows the light preset's colors. **A selection in each**: the psl block's across its two
// comment lines and over the tab, the pdoc block's in the inactive fill, the scrolled block's across both its lines -
// the fill moving with the sideways scroll, under the text and inside the block.
static void _declare_code_block_page(ui::context_t context, ui::builder_t frame, page_t *page)
{
    PYCO_UNUSED(context); // the page's theme is the context's
    PYCO_UNUSED(page);
    const ui::theme_t &theme = ui::theme(frame);
    ui::begin_box(frame, {.width = ui::grow(), .height = ui::grow(), .gap = ui::points(10.0f), .padding = ui::edges(12.0f), .style = {.fill = ui::solid(theme.background)}});
    const char *shader = "@vertex\nfloat4 shade(float3 position) /* a comment\n   over two lines */\n{\n\treturn float4(position, 1.0); // done\n}\n";
    ui::code_block(frame, string(shader), {.language = text::language_psl(), .font_size = 12.0f, .id = "psl", .selected_begin = 32, .selected_end = 90});
    const char *document = "# a node\ntype node\n- name: required\nfield parent\n- default: 0, 0, 0\n";
    ui::code_block(frame, string(document), {.language = text::language_pdoc(), .font_size = 12.0f, .id = "pdoc", .selected_begin = 2, .selected_end = 8, .selection_inactive = true});
    const char *wide = "plain text, one line wider than the block that holds it: it scrolls sideways\nand a second line\n";
    ui::code_block(frame, string(wide), {.font_size = 12.0f, .id = "wide"});
    ui::set_scroll_offset(frame, ui::id(frame, "shifted"), {60.0, 0.0});
    ui::code_block(frame, string(wide), {.font_size = 12.0f, .id = "shifted", .selected_begin = 40, .selected_end = 92});
    ui::end_box(frame);
}

static void _declare_color_text_page(ui::context_t context, ui::builder_t frame, page_t *page)
{
    const ui::theme_t &theme = page->theme;
    text::context_t atlas = ui::text_context(context);
    if (!handle_equals(page->color_context.handle, atlas.handle))
    {
        page->emoji_face = text::load_face(atlas, page->assets->emoji_bytes, page->assets->emoji_size);
        page->bungee_face = text::load_face(atlas, page->assets->bungee_bytes, page->assets->bungee_size);
        text::set_fallback(atlas, text::builtin_face(atlas, text::font_t::inter), page->emoji_face);
        page->color_context = atlas;
    }
    ui::begin_box(frame, {.width = ui::grow(), .height = ui::grow(), .gap = ui::points(10.0f), .padding = ui::edges(16.0f, 12.0f), .style = {.fill = ui::solid(theme.background)}});
    const float32_t sizes[3] = {12.0f, 16.0f, 24.0f};
    for (float32_t size : sizes)
    {
        ui::begin_box(frame, {.width = ui::grow(), .direction = ui::direction_t::row, .gap = ui::points(14.0f), .align_y = ui::alignment_t::end});
        ui::text(frame, "Smile \xF0\x9F\x98\x80 flag \xF0\x9F\x87\xAF", {.style = {.font_size = ui::points(size)}});
        ui::text(frame, "half \xF0\x9F\x98\x80", {.style = {.text = ui::solid({theme.text.r, theme.text.g, theme.text.b, 0.5f}), .font_size = ui::points(size)}});
        ui::end_box(frame);
    }
    // the sequences the subset holds, each one glyph - the family, a skin tone, a flag, a keycap, England's
    // tag flag - and ☺️ and ❤️ by their VS16
    ui::text(frame, "\xF0\x9F\x91\xA8\xE2\x80\x8D\xF0\x9F\x91\xA9\xE2\x80\x8D\xF0\x9F\x91\xA7\xE2\x80\x8D\xF0\x9F\x91\xA6 \xF0\x9F\x91\x8B\xF0\x9F\x8F\xBD \xF0\x9F\x87\xAF\xF0\x9F\x87\xB5 1\xEF\xB8\x8F\xE2\x83\xA3 \xF0\x9F\x8F\xB4\xF3\xA0\x81\xA7\xF3\xA0\x81\xA2\xF3\xA0\x81\xA5\xF3\xA0\x81\xAE\xF3\xA0\x81\xA7\xF3\xA0\x81\xBF \xE2\x98\xBA\xEF\xB8\x8F \xE2\x9D\xA4\xEF\xB8\x8F", {.style = {.font_size = ui::points(24.0f)}});
    ui::begin_box(frame, {.width = ui::grow(), .direction = ui::direction_t::row, .gap = ui::points(14.0f), .align_y = ui::alignment_t::end});
    ui::text(frame, "ABC", {.style = {.face = page->bungee_face, .font_size = ui::points(28.0f)}});
    ui::text(frame, "POP", {.style = {.face = page->bungee_face, .font_size = ui::points(40.0f)}});
    ui::end_box(frame);
    ui::end_box(frame);
}

static void _declare_text_page(ui::context_t context, ui::builder_t frame, page_t *page)
{
    const ui::theme_t &theme = page->theme;
    text::context_t atlas = ui::text_context(context);
    ui::begin_box(frame, {.width = ui::grow(), .height = ui::grow(), .gap = ui::points(8.0f), .padding = ui::edges(16.0f, 12.0f), .style = {.fill = ui::solid(theme.background)}});

    // sizes and faces on one baseline-ish row (the row centres them), then the other built-in faces
    ui::begin_box(frame, {.width = ui::grow(), .direction = ui::direction_t::row, .gap = ui::points(14.0f), .align_y = ui::alignment_t::end});
    ui::text(frame, "Inter 12", {.style = {.font_size = ui::points(12.0f)}});
    ui::text(frame, "Inter 15");
    ui::text(frame, "Inter 20", {.style = {.font_size = ui::points(20.0f)}});
    ui::text(frame, "Inter 28 Wavy", {.style = {.font_size = ui::points(28.0f)}});
    ui::text(frame, "AVATAR Toy", {.style = {.text = ui::solid(theme.text_muted), .font_size = ui::points(20.0f)}});
    ui::end_box(frame);
    ui::begin_box(frame, {.width = ui::grow(), .direction = ui::direction_t::row, .gap = ui::points(14.0f), .align_y = ui::alignment_t::end});
    ui::text(frame, "JetBrains Mono 0123", {.style = {.face = text::builtin_face(atlas, text::font_t::jetbrains_mono)}});
    ui::text(frame, "Karla Regular", {.style = {.face = text::builtin_face(atlas, text::font_t::karla)}});
    ui::end_box(frame);
    // A synthesised oblique beside the face it came from, and a monospace one under it, which is
    // the one thing about a shear only a picture can check: that it reads as an italic and not as
    // a smear. The two are the *same width* - a shear changes no advance - so the second column
    // starting where it does is the other half of what this row says.
    ui::begin_box(frame, {.width = ui::grow(), .direction = ui::direction_t::row, .gap = ui::points(14.0f), .align_y = ui::alignment_t::end});
    ui::text(frame, "Upright and oblique", {.style = {.font_size = ui::points(17.0f)}});
    ui::text(frame, "Upright and oblique", {.style = {.face = text::oblique_face(atlas, text::builtin_face(atlas, text::font_t::inter), 0.2f), .font_size = ui::points(17.0f)}});
    ui::text(frame, "// a comment", {.style = {.face = text::oblique_face(atlas, text::builtin_face(atlas, text::font_t::jetbrains_mono), 0.2f), .font_size = ui::points(15.0f)}});
    ui::end_box(frame);
    // The **synthesised bold**, each of the three built-in faces beside the cut it came from, at
    // two sizes - and a bold oblique on the end, which is the one drawing that says the two
    // derivations stack. A picture is the only check that a dilation reads as a *weight* rather
    // than as a blur, and the small size is where it fails first: too much and the counters of
    // `e` and `a` close up, too little and there is no difference to see. It is also the one
    // place the widening is visible as widening - a bold run is wider than the regular one, and
    // the pairs starting at different offsets down the row is that arithmetic drawn.
    text::face_t bold_inter = text::emboldened_face(atlas, text::builtin_face(atlas, text::font_t::inter), 0.03f);
    text::face_t bold_mono = text::emboldened_face(atlas, text::builtin_face(atlas, text::font_t::jetbrains_mono), 0.03f);
    text::face_t bold_karla = text::emboldened_face(atlas, text::builtin_face(atlas, text::font_t::karla), 0.03f);
    ui::begin_box(frame, {.width = ui::grow(), .direction = ui::direction_t::row, .gap = ui::points(14.0f), .align_y = ui::alignment_t::end});
    ui::text(frame, "Regular Header", {.style = {.font_size = ui::points(17.0f)}});
    ui::text(frame, "Bold Header", {.style = {.face = bold_inter, .font_size = ui::points(17.0f)}});
    ui::text(frame, "Bold 11", {.style = {.face = bold_inter, .font_size = ui::points(11.0f)}});
    ui::text(frame, "Mono Bold", {.style = {.face = bold_mono, .font_size = ui::points(15.0f)}});
    ui::text(frame, "Karla Bold", {.style = {.face = bold_karla, .font_size = ui::points(15.0f)}});
    ui::text(frame, "Bold oblique", {.style = {.face = text::oblique_face(atlas, bold_inter, 0.2f), .font_size = ui::points(17.0f)}});
    ui::end_box(frame);

    // a paragraph wrapped in three alignments, each in a bordered box
    const char *paragraph = "The quick brown fox jumps over the lazy dog, well-known for its 3.14 leaps (and bounds).";
    ui::begin_box(frame, {.width = ui::grow(), .direction = ui::direction_t::row, .gap = ui::points(10.0f)});
    const text::align_t aligns[3] = {text::align_t::left, text::align_t::center, text::align_t::right};
    for (uint32_t column = 0; column < 3; column++)
    {
        ui::text(frame, paragraph, {.wrap = text::wrap_t::word, .align = aligns[column], .width = ui::fixed(194.0f), .padding = ui::edges(6.0f, 4.0f), .style = {.border = ui::solid(theme.border), .border_width = ui::pixels(1.0f), .corner_radius = ui::corners(4.0f), .font_size = ui::points(13.0f)}});
    }
    ui::end_box(frame);

    // truncation at the end and in the middle, a long token broken per character, a code block, decorations
    ui::begin_box(frame, {.width = ui::grow(), .direction = ui::direction_t::row, .gap = ui::points(10.0f)});
    ui::begin_box(frame, {.width = ui::fixed(194.0f), .gap = ui::points(4.0f)});
    ui::text(frame, "The quick brown fox jumps over the lazy dog", {.truncate = text::truncate_t::end, .width = ui::grow(), .style = {.fill = ui::solid(theme.surface)}});
    ui::text(frame, "The quick brown fox jumps over the lazy dog", {.truncate = text::truncate_t::middle, .width = ui::grow(), .style = {.fill = ui::solid(theme.surface)}});
    ui::text(frame, "Supercalifragilisticexpialidocious", {.wrap = text::wrap_t::word_then_character, .width = ui::grow(), .style = {.fill = ui::solid(theme.surface)}});
    ui::end_box(frame);
    ui::text(frame, "int main()\n{\n\treturn 0; // tab\n}", {.width = ui::fixed(194.0f), .padding = ui::edges(8.0f, 6.0f), .style = {.fill = ui::solid(theme.background_recessed), .corner_radius = ui::corners(4.0f), .text = ui::solid(theme.success), .face = text::builtin_face(atlas, text::font_t::jetbrains_mono), .font_size = ui::points(13.0f)}});
    ui::element_t decorated = ui::box(frame, {.width = ui::fixed(194.0f), .height = ui::fixed(96.0f), .style = {.fill = ui::solid(theme.surface)}});
    ui::render_buffer_t buffer = ui::element_render(frame, decorated);
    text::text_style_t style = {text::builtin_face(atlas, text::font_t::inter), 14.0f * ui::scale(frame)};
    const char *decorated_texts[4] = {"underlined text", "struck through", "squiggled words", "boxed label"};
    const ui::text_decoration_t decorations[4] = {ui::text_decoration_t::underline, ui::text_decoration_t::strikethrough, ui::text_decoration_t::squiggle, ui::text_decoration_t::box};
    for (uint32_t row = 0; row < 4; row++)
    {
        text::paragraph_t laid = text::layout(atlas, style, string(decorated_texts[row]), {}, allocator_temporary());
        ui::add_text(buffer, laid, {10.0f, 6.0f + 22.0f * (float32_t)row}, row == 2 ? ui::solid(theme.danger) : ui::solid(theme.text), decorations[row]);
    }
    ui::end_box(frame);

    // a gradient paint, icons, a transform root, a scrolled column
    ui::begin_box(frame, {.width = ui::grow(), .height = ui::grow(), .direction = ui::direction_t::row, .gap = ui::points(10.0f)});
    ui::begin_box(frame, {.width = ui::fixed(194.0f), .gap = ui::points(6.0f)});
    ui::text(frame, "Gradient paint", {.style = {.text = ui::gradient(theme.accent, theme.danger, {0.0f, 0.0f}, {1.0f, 0.0f}), .font_size = ui::points(22.0f)}});
    ui::element_t icons = ui::box(frame, {.width = ui::grow(), .height = ui::fixed(40.0f)});
    ui::render_buffer_t icon_buffer = ui::element_render(frame, icons);
    shapes::figure_set_t set = pyco::_builtin_icons::set();
    ui::add_icon(icon_buffer, set, (uint32_t)pyco::_builtin_icons::icon_t::check, {0.0f, 12.0f}, 16.0f, ui::solid(theme.success));
    ui::add_icon(icon_buffer, set, (uint32_t)pyco::_builtin_icons::icon_t::folder, {24.0f, 8.0f}, 24.0f, ui::solid(theme.warning));
    ui::add_icon(icon_buffer, set, (uint32_t)pyco::_builtin_icons::icon_t::bug, {56.0f, 2.0f}, 36.0f, ui::solid(theme.text));
    ui::add_icon(icon_buffer, set, (uint32_t)pyco::_builtin_icons::icon_t::alert_triangle, {100.0f, 12.0f}, 16.0f, ui::solid(theme.danger));
    ui::text(frame, "icons 16 / 24 / 36 / 16", {.style = {.text = ui::solid(theme.text_muted), .font_size = ui::points(12.0f)}});
    ui::end_box(frame);
    static const ui::transform_t tilted = {.scale = {1.4f, 1.4f}, .translation = {14.0f, 18.0f}, .rotation = 0.18f};
    ui::begin_box(frame, {.width = ui::fixed(194.0f), .height = ui::grow(), .transform = &tilted});
    ui::text(frame, "Tilted 1.4x", {.style = {.text = ui::solid(theme.link)}});
    ui::end_box(frame);
    page->scroll_id = ui::id(frame, "lines");
    ui::begin_box(frame, {.id = "lines", .width = ui::fixed(194.0f), .height = ui::grow(), .overflow = ui::overflow_t::scroll_y, .scrollbars = true, .padding = ui::edges(6.0f, 2.0f), .style = {.fill = ui::solid(theme.background_recessed), .border = ui::solid(theme.border), .border_width = ui::pixels(1.0f)}});
    for (uint32_t row = 0; row < 24; row++)
    {
        char line[32];
        snprintf(line, sizeof(line), "line %u of twenty-four", row + 1);
        ui::text(frame, line, {.style = {.font_size = ui::points(13.0f)}});
    }
    ui::end_box(frame);
    ui::end_box(frame);

    ui::end_box(frame);
}

// Two frames: the first writes the scroll offset the second is solved with.
// The interaction page: what the layers look like stacked - a popup under a tooltip
// that was declared before it, a modal dimming both, a popup opened from inside the modal above
// it, an overlay above everything - and the focus ring on the modal's first tab stop, which took
// the keyboard when the modal opened. Layers open on frame 0 and are declared from frame 1; the
// nested popup is opened from inside the modal on frame 1 and appears on frame 2.
static void _declare_interaction_page(ui::builder_t frame, page_t *page, uint32_t frame_index)
{
    const ui::theme_t &theme = page->theme;
    ui::style_t button = {.fill = ui::solid(theme.button_surface), .border = ui::solid(theme.border), .border_width = ui::points(1.0f), .corner_radius = ui::corners(4.0f), .text = ui::solid(theme.text_on_button_surface)};
    ui::style_t raised = {.fill = ui::solid(theme.background_raised), .border = ui::solid(theme.border), .border_width = ui::points(1.0f), .corner_radius = ui::corners(6.0f)};
    ui::item_options_t stop = {.tab_stop = true};
    ui::begin_box(frame, {.width = ui::grow(), .height = ui::grow(), .gap = ui::points(12.0f), .padding = ui::edges(20.0f), .style = {.fill = ui::solid(theme.background)}});
    ui::text(frame, "layers: a popup under a tooltip declared before it, a modal dimming both, a popup from inside the modal above it, an overlay above all; the ring on the modal's first tab stop", {.wrap = text::wrap_t::word, .width = ui::grow()});
    ui::begin_box(frame, {.direction = ui::direction_t::row, .gap = ui::points(12.0f)});
    ui::begin_item(frame, {.id = "first", .width = ui::fixed(90.0f), .height = ui::fixed(28.0f), .align_x = ui::alignment_t::center, .align_y = ui::alignment_t::center, .style = button}, stop);
    ui::text(frame, "first");
    ui::end_box(frame);
    ui::begin_item(frame, {.id = "second", .width = ui::fixed(90.0f), .height = ui::fixed(28.0f), .align_x = ui::alignment_t::center, .align_y = ui::alignment_t::center, .style = button}, stop);
    ui::text(frame, "second");
    ui::end_box(frame);
    ui::item_t anchor = ui::begin_item(frame, {.id = "menu", .width = ui::fixed(90.0f), .height = ui::fixed(28.0f), .align_x = ui::alignment_t::center, .align_y = ui::alignment_t::center, .style = button}, stop);
    ui::text(frame, "menu");
    ui::end_box(frame);
    ui::end_box(frame);
    for (uint32_t row = 0; row < 3; row++)
    {
        ui::box(frame, {.key = row + 1, .width = ui::grow(), .height = ui::fixed(30.0f), .style = {.fill = ui::solid(row & 1 ? theme.surface : theme.background_recessed), .corner_radius = ui::corners(4.0f)}});
    }

    // declared first, drawn above the popup: kind decides the order, not declaration
    uint64_t tip = ui::id(frame, "tip");
    ui::floating_options_t tip_options = {.kind = ui::layer_kind_t::tooltip, .anchor_point = {300.0f, 110.0f}, .placement = {.align = ui::alignment_t::center}};
    if (ui::begin_floating(frame, tip, {.padding = ui::edges(8.0f, 4.0f), .style = raised}, tip_options))
    {
        ui::text(frame, "tooltip, above the popup");
        ui::end_floating(frame);
    }
    uint64_t popup = ui::id(frame, "popup");
    ui::floating_options_t popup_options = {.kind = ui::layer_kind_t::popup, .anchor_id = anchor.id};
    if (ui::begin_floating(frame, popup, {.width = ui::fixed(170.0f), .gap = ui::points(4.0f), .padding = ui::edges(6.0f), .style = raised}, popup_options))
    {
        for (uint32_t row = 0; row < 3; row++)
        {
            ui::begin_item(frame, {.key = row + 1, .width = ui::grow(), .height = ui::fixed(24.0f), .padding = ui::edges(8.0f, 0.0f), .align_y = ui::alignment_t::center, .style = {.fill = ui::solid(row == 1 ? theme.surface_hovered : theme.background_raised), .corner_radius = ui::corners(3.0f)}}, stop);
            ui::text(frame, row == 0 ? "popup row one" : row == 1 ? "popup row two"
                                                                  : "popup row three");
            ui::end_box(frame);
        }
        ui::end_floating(frame);
    }
    uint64_t modal = ui::id(frame, "modal");
    ui::floating_options_t modal_options = {.kind = ui::layer_kind_t::modal};
    if (ui::begin_floating(frame, modal, {.width = ui::fixed(280.0f), .height = ui::fixed(150.0f), .gap = ui::points(12.0f), .padding = ui::edges(16.0f), .style = raised}, modal_options))
    {
        ui::text(frame, "modal: dims what is beneath, keeps the keyboard; the ring is on its first tab stop", {.wrap = text::wrap_t::word, .width = ui::grow()});
        ui::spacer(frame);
        ui::begin_box(frame, {.width = ui::grow(), .direction = ui::direction_t::row, .gap = ui::points(8.0f), .align_x = ui::alignment_t::end});
        ui::item_t ok = ui::begin_item(frame, {.id = "ok", .width = ui::fixed(80.0f), .height = ui::fixed(28.0f), .align_x = ui::alignment_t::center, .align_y = ui::alignment_t::center, .style = button}, stop);
        ui::text(frame, "OK");
        ui::end_box(frame);
        ui::begin_item(frame, {.id = "cancel", .width = ui::fixed(80.0f), .height = ui::fixed(28.0f), .align_x = ui::alignment_t::center, .align_y = ui::alignment_t::center, .style = button}, stop);
        ui::text(frame, "Cancel");
        ui::end_box(frame);
        ui::end_box(frame);
        uint64_t nested = ui::id(frame, "nested");
        ui::floating_options_t nested_options = {.kind = ui::layer_kind_t::popup, .anchor_id = ok.id, .placement = {.side = ui::side_t::above}};
        if (frame_index == 1)
        {
            ui::open(frame, nested, nested_options); // from inside the modal: its child, above it
        }
        if (ui::begin_floating(frame, nested, {.padding = ui::edges(8.0f, 6.0f), .style = raised}, nested_options))
        {
            ui::text(frame, "a popup from inside the modal: undimmed");
            ui::end_floating(frame);
        }
        ui::end_floating(frame);
    }
    color_t accent = theme.accent;
    accent.a = 0.7f;
    // An overlay is declared and never opened: it is there in exactly the frames
    // that declare it, over every layer an app can open
    ui::begin_overlay(frame,
                      {.id = "ghost", .width = ui::fixed(130.0f), .height = ui::fixed(40.0f), .align_x = ui::alignment_t::center, .align_y = ui::alignment_t::center, .style = {.fill = ui::solid(accent), .corner_radius = ui::corners(6.0f), .text = ui::solid(theme.text_on_accent)}},
                      {.anchor_point = {470.0f, 380.0f}});
    ui::text(frame, "overlay: a drag ghost");
    ui::end_overlay(frame);
    ui::end_box(frame);
    if (frame_index == 0)
    {
        ui::open(frame, tip, tip_options);
        ui::open(frame, popup, popup_options);
        ui::open(frame, modal, modal_options);
    }
}

// The inspector page: the inspector over a small tree with an element picked through
// the shortcut's pick variant, so the Element pane shows a real element with its box, its solved
// rectangle, the origin of every inherited style field and its store entries - and the highlight
// outlines that element on the page beneath. Frame 0 declares the tree and shows the inspector;
// Shift+F12 before frame 1 turns pick mode on; a press on the target before frame 2 picks it.
static void _declare_inspector_page(ui::builder_t frame, page_t *page)
{
    const ui::theme_t &theme = page->theme;
    ui::style_t button = {.fill = ui::solid(theme.button_surface), .border = ui::solid(theme.border), .border_width = ui::points(1.0f), .corner_radius = ui::corners(4.0f), .text = ui::solid(theme.text_on_button_surface)};
    ui::begin_box(frame, {.id = "page", .width = ui::grow(), .height = ui::grow(), .gap = ui::points(12.0f), .padding = ui::edges(20.0f), .style = {.fill = ui::solid(theme.background)}});
    ui::text(frame, "the inspector over a small tree: the Element pane on the element the picker took, outlined on the page with its padding and the gap to its parent", {.wrap = text::wrap_t::word, .width = ui::grow()});
    ui::begin_box(frame, {.id = "row", .direction = ui::direction_t::row, .gap = ui::points(10.0f)});
    const char *labels[] = {"alpha", "beta", "gamma"};
    for (uint32_t button_index = 0; button_index < PYCO_COUNT_OF(labels); button_index++)
    {
        ui::begin_item(frame, {.id = labels[button_index], .width = ui::fixed(74.0f), .height = ui::fixed(26.0f), .align_x = ui::alignment_t::center, .align_y = ui::alignment_t::center, .style = button}, {.tab_stop = true, .role = ui::role_t::button});
        ui::text(frame, labels[button_index]);
        ui::end_box(frame);
    }
    ui::end_box(frame);
    ui::begin_box(frame, {.id = "list", .width = ui::fixed(220.0f), .height = ui::fixed(96.0f), .gap = ui::points(4.0f), .padding = ui::edges(6.0f), .overflow = ui::overflow_t::scroll_y, .scrollbars = true, .style = {.fill = ui::solid(theme.background_recessed), .corner_radius = ui::corners(4.0f)}});
    for (uint32_t row = 0; row < 6; row++)
    {
        ui::box(frame, {.key = row + 1, .width = ui::grow(), .height = ui::fixed(22.0f), .style = {.fill = ui::solid(row & 1 ? theme.surface : theme.background_raised), .corner_radius = ui::corners(3.0f)}});
    }
    ui::end_box(frame);

    // The picker's target, placed absolutely so the press below lands on it whatever the text
    // above wraps to. Its source is passed as {} on purpose: a debug build would otherwise put
    // this machine's absolute path in the Element pane, and a release build would put nothing -
    // neither of which can be one golden image.
    ui::begin_box(frame, {.id = "target", .width = ui::fixed(180.0f), .height = ui::fixed(70.0f), .padding = ui::edges(14.0f, 10.0f), .position = ui::position_t::absolute, .offset = {20.0f, 300.0f}, .align_x = ui::alignment_t::center, .align_y = ui::alignment_t::center, .style = {.fill = ui::solid(theme.surface), .border = ui::solid(theme.accent), .border_width = ui::points(1.0f), .corner_radius = ui::corners(6.0f)}}, {});
    ui::text(frame, "the picked element");
    ui::end_box(frame);
    // where the press that picks it lands: seventy and fifteen of its points into it, in the window's
    rectangle_t target = ui::element_result(frame, ui::id(frame, "target")).rectangle;
    page->hover_at = target.width > 0.0f ? _window_point(frame, {target.x + 70.0f * ui::scale(frame), target.y + 15.0f * ui::scale(frame)}) : vector2_t{};
    ui::end_box(frame);
}

// ---- the components page ---------------------------------------------------------
// The ported controls in every state. Four of the five states cannot be produced without a
// mouse and a keyboard, so the page forces them with push_forced_state - which is also what
// makes this a still picture rather than a recording.

static const ui::button_kind_t COMPONENT_KINDS[] = {ui::button_kind_t::primary, ui::button_kind_t::secondary, ui::button_kind_t::danger,
                                                    ui::button_kind_t::ghost};
static const ui::control_state_t COMPONENT_STATES[] = {ui::control_state_t::normal, ui::control_state_t::hovered, ui::control_state_t::active,
                                                       ui::control_state_t::focused, ui::control_state_t::disabled};
static const char *COMPONENT_STATE_NAMES[] = {"normal", "hovered", "active", "focused", "disabled"};

static void _declare_components_page(ui::builder_t frame, page_t *page, uint32_t frame_index)
{
    const ui::theme_t &theme = page->theme;
    ui::begin_box(frame, {.width = ui::grow(), .height = ui::grow(), .gap = ui::points(10.0f), .padding = ui::edges(14.0f, 12.0f), .style = {.fill = ui::solid(theme.background)}});

    // buttons: one row per kind, one column per state
    ui::begin_box(frame, {.id = "buttons", .gap = ui::points(6.0f)});
    for (uint32_t kind = 0; kind < PYCO_COUNT_OF(COMPONENT_KINDS); kind++)
    {
        ui::begin_box(frame, {.key = kind + 1, .direction = ui::direction_t::row, .gap = ui::points(8.0f), .align_y = ui::alignment_t::center});
        for (uint32_t state = 0; state < PYCO_COUNT_OF(COMPONENT_STATES); state++)
        {
            ui::push_forced_state(frame, COMPONENT_STATES[state]);
            ui::button(frame, ui::format(frame, "Button##%u.%u", kind, state), {.kind = COMPONENT_KINDS[kind], .width = 96.0f});
            ui::pop_forced_state(frame);
        }
        ui::end_box(frame);
    }
    ui::end_box(frame);

    // icon buttons, an icon-only square, a split button and a segmented group
    ui::begin_box(frame, {.id = "row", .direction = ui::direction_t::row, .gap = ui::points(10.0f), .align_y = ui::alignment_t::center});
    uint32_t pencil = 0, close = 0;
    ui::icon_index(ui::builtin_icons(), "pencil", &pencil);
    ui::icon_index(ui::builtin_icons(), "x", &close);
    ui::icon_button(frame, ui::builtin_icons(), pencil, "Edit", {.kind = ui::button_kind_t::secondary});
    ui::icon_button(frame, ui::builtin_icons(), close, "##close", {.kind = ui::button_kind_t::ghost});
    bool menu = false;
    ui::split_button(frame, "Build", &menu, {.kind = ui::button_kind_t::primary});
    static const char *segments[] = {"Design", "Code", "Preview"};
    uint32_t selected = 1;
    ui::button_group(frame, segments, PYCO_COUNT_OF(segments), &selected);
    ui::end_box(frame);

    // the checks, one column per state
    ui::begin_box(frame, {.id = "checks", .gap = ui::points(4.0f)});
    for (uint32_t row = 0; row < 3; row++)
    {
        ui::begin_box(frame, {.key = row + 1, .direction = ui::direction_t::row, .gap = ui::points(8.0f), .align_y = ui::alignment_t::center});
        for (uint32_t state = 0; state < PYCO_COUNT_OF(COMPONENT_STATES); state++)
        {
            ui::begin_box(frame, {.key = state + 1, .width = ui::fixed(112.0f)});
            ui::push_forced_state(frame, COMPONENT_STATES[state]);
            bool on = true;
            uint32_t choice = 1;
            const char *label = ui::format(frame, "Label##%u.%u", row, state);
            if (row == 0)
            {
                ui::checkbox(frame, label, &on);
            }
            else if (row == 1)
            {
                ui::radio(frame, label, &choice, 1);
            }
            else
            {
                ui::toggle(frame, label, &on);
            }
            ui::pop_forced_state(frame);
            ui::end_box(frame);
        }
        ui::end_box(frame);
    }
    ui::end_box(frame);

    // link, badges, avatars, a separator and the icons at text size
    ui::begin_box(frame, {.id = "trim", .direction = ui::direction_t::row, .gap = ui::points(10.0f), .align_y = ui::alignment_t::center});
    ui::link(frame, "A text link");
    ui::badge(frame, "neutral", ui::badge_kind_t::neutral);
    ui::badge(frame, "accent", ui::badge_kind_t::accent);
    ui::badge(frame, "ok", ui::badge_kind_t::success);
    ui::badge(frame, "late", ui::badge_kind_t::warning);
    ui::badge(frame, "failed", ui::badge_kind_t::error);
    ui::avatar(frame, "Ada Lovelace", 28.0f);
    ui::end_box(frame);
    ui::separator(frame);
    ui::begin_box(frame, {.id = "icons", .direction = ui::direction_t::row, .gap = ui::points(8.0f), .align_y = ui::alignment_t::center});
    static const char *icon_names[] = {"folder", "pencil", "trash", "refresh", "search", "filter", "player-play", "bug"};
    for (uint32_t index = 0; index < PYCO_COUNT_OF(icon_names); index++)
    {
        ui::icon(frame, ui::builtin_icons(), icon_names[index], {.size = 20.0f, .key = index + 1});
    }
    ui::text_muted(frame, "rasterised at the size drawn");
    ui::end_box(frame);

    // The tag input, and with it the only picture of the editing element: a focused field, its
    // selection, its glyphs and its caret. Focus is asked for rather than clicked - a golden run
    // has no pointer - and lands on the frame after, which is why this page runs three.
    ui::begin_box(frame, {.id = "tags", .direction = ui::direction_t::row, .gap = ui::points(10.0f), .align_y = ui::alignment_t::start});
    ui::begin_box(frame, {.id = "filled", .width = ui::fixed(250.0f)});
    uint64_t entry_id = ui::child_id(ui::id(frame, "##tags"), "entry");
    ui::tag_input(frame, "##tags", &page->tags);
    ui::end_box(frame);
    ui::begin_box(frame, {.id = "empty", .width = ui::fixed(210.0f)});
    ui::tag_input(frame, "##empty", &page->empty_tags);
    ui::end_box(frame);
    ui::end_box(frame);
    if (frame_index == 0)
    {
        ui::focus(frame, entry_id);
    }

    ui::end_box(frame);
}

// The field frame and everything it can carry, in the states a pointer cannot produce. One
// field holds the keyboard, so the page also pictures a caret and a selection inside a frame.
static void _declare_fields_page(ui::builder_t frame, page_t *page, uint32_t frame_index)
{
    const ui::theme_t &theme = page->theme;
    const shapes::figure_set_t &icons = ui::builtin_icons();
    uint32_t search = 0, alert = 0;
    ui::icon_index(icons, "search", &search);
    ui::icon_index(icons, "alert-circle", &alert);
    ui::begin_box(frame, {.width = ui::grow(), .height = ui::grow(), .gap = ui::points(8.0f), .padding = ui::edges(14.0f, 12.0f), .style = {.fill = ui::solid(theme.background)}});

    ui::begin_box(frame, {.id = "states", .gap = ui::points(6.0f)});
    for (uint32_t state = 0; state < PYCO_COUNT_OF(COMPONENT_STATES); state++)
    {
        ui::begin_box(frame, {.key = state + 1, .direction = ui::direction_t::row, .gap = ui::points(8.0f), .align_y = ui::alignment_t::center});
        ui::text_muted(frame, COMPONENT_STATE_NAMES[state], {.width = ui::fixed(66.0f)});
        ui::begin_box(frame, {.width = ui::fixed(180.0f)});
        ui::push_forced_state(frame, COMPONENT_STATES[state]);
        ui::text_field(frame, ui::format(frame, "##state%u", state), page->field_text, sizeof(page->field_text), {.placeholder = "Placeholder"});
        ui::pop_forced_state(frame);
        ui::end_box(frame);
        ui::begin_box(frame, {.width = ui::fixed(180.0f)});
        ui::push_forced_state(frame, COMPONENT_STATES[state]);
        ui::text_field(frame, ui::format(frame, "##invalid%u", state), page->field_empty, sizeof(page->field_empty),
                       {.placeholder = "Invalid", .trailing_set = &icons, .trailing_icon = alert, .invalid = true});
        ui::pop_forced_state(frame);
        ui::end_box(frame);
        ui::end_box(frame);
    }
    ui::end_box(frame);

    ui::begin_box(frame, {.id = "decorated", .width = ui::fixed(380.0f), .gap = ui::points(6.0f)});
    ui::search_field(frame, "##search", page->field_text, sizeof(page->field_text));
    ui::text_field(frame, "##prefix", page->field_text, sizeof(page->field_text), {.leading_text = "https://", .trailing_text = "kg"});
    ui::text_field(frame, "##password", page->field_password, sizeof(page->field_password), {.password = true});
    ui::text_field(frame, "##mixed", page->field_text, sizeof(page->field_text), {.mixed = true});
    color_t swatch = theme.warning;
    ui::text_field(frame, "##accent", page->field_text, sizeof(page->field_text), {.trailing_set = &icons, .trailing_icon = search, .accent_line = theme.success});
    PYCO_UNUSED(swatch);
    // The one field with the keyboard: its border, its selection and its caret. Focus is asked
    // for rather than clicked, and lands on the frame after - this page runs three.
    uint64_t value_id = ui::child_id(ui::id(frame, "##focused"), "value");
    ui::text_field(frame, "##focused", page->field_focused, sizeof(page->field_focused), {.clear_button = true});
    ui::field_message(frame, ui::field_message_kind_t::error, "field_message keeps a field one row tall.");
    if (frame_index == 0)
    {
        ui::focus(frame, value_id);
    }
    ui::end_box(frame);

    ui::end_box(frame);
}

// The same frame with rows instead of a row. What is worth a picture here is what only a
// multi-line value has: the rows and their clip, the thumb the core puts on the content, a line
// wrapped at the width the frame gave it, an area grown to its content - and, in the column on
// the right, the one holding the keyboard, whose selection runs across lines (a band per drawn
// line, with a block where a line break is inside it) and whose caret is at the end of it.
static void _declare_text_areas_page(ui::builder_t frame, page_t *page, uint32_t frame_index)
{
    const ui::theme_t &theme = page->theme;
    ui::begin_box(frame, {.width = ui::grow(),
                          .height = ui::grow(),
                          .direction = ui::direction_t::row,
                          .gap = ui::points(14.0f),
                          .padding = ui::edges(14.0f, 12.0f),
                          .style = {.fill = ui::solid(theme.background)}});

    ui::begin_box(frame, {.id = "left", .width = ui::fixed(300.0f), .gap = ui::points(8.0f)});
    ui::text_muted(frame, "scrolled");
    ui::text_area(frame, "##scrolled", page->area_text, sizeof(page->area_text), {.rows = 3});
    ui::text_muted(frame, "wrapped");
    ui::text_area(frame, "##wrapped", page->area_text, sizeof(page->area_text), {.rows = 3, .wrap = true});
    ui::text_muted(frame, "grown to its content");
    ui::text_area(frame, "##grown", page->area_growing, sizeof(page->area_growing), {.rows = 1, .maximum_rows = 6, .wrap = true});
    ui::end_box(frame);

    ui::begin_box(frame, {.id = "right", .width = ui::fixed(300.0f), .gap = ui::points(8.0f)});
    ui::text_muted(frame, "with the keyboard");
    uint64_t value_id = ui::child_id(ui::id(frame, "##focused"), "value");
    ui::text_area(frame, "##focused", page->area_focused, sizeof(page->area_focused), {.rows = 4, .wrap = true});
    if (frame_index == 0)
    {
        ui::focus(frame, value_id);
    }
    ui::text_muted(frame, "read only, invalid, disabled");
    ui::text_area(frame, "##read", page->area_growing, sizeof(page->area_growing), {.rows = 2, .wrap = true, .read_only = true});
    ui::text_area(frame, "##invalid", page->area_growing, sizeof(page->area_growing), {.rows = 2, .wrap = true, .invalid = true});
    ui::text_area(frame, "##disabled", page->area_growing, sizeof(page->area_growing), {.rows = 2, .wrap = true, .disabled = true});

    // The code editor's second host, beside the text area it shares a frame with: the same
    // rows, the same border, and a gutter with line numbers inside it - which is what makes a
    // code field a code field rather than a text area someone colored in.
    ui::text_muted(frame, "code_field");
    ui::code_field(frame, "##code", page->code_snippet, sizeof(page->code_snippet), {.language = pyco::text::language_psl(), .rows = 3});
    ui::end_box(frame);

    ui::end_box(frame);
}

// The numbers, which are all one arithmetic pointed at three different gestures: a field that
// scrubs, a run of them that reads as one shape, and a track whose handle is wherever the pointer
// is. What is worth a picture is the drawing - the axis strips and the seams of a run, the bar,
// its fill and its handle, the focus ring that follows the bar rather than the row - in every
// state a headless run can force.
static void _declare_numbers_page(ui::builder_t frame, page_t *page)
{
    const ui::theme_t &theme = page->theme;
    ui::begin_box(frame, {.width = ui::grow(),
                          .height = ui::grow(),
                          .direction = ui::direction_t::row,
                          .gap = ui::points(14.0f),
                          .padding = ui::edges(14.0f, 12.0f),
                          .style = {.fill = ui::solid(theme.background)}});

    ui::begin_box(frame, {.id = "states", .width = ui::fixed(300.0f), .gap = ui::points(8.0f)});
    for (uint32_t state = 0; state < PYCO_COUNT_OF(COMPONENT_STATES); state++)
    {
        ui::begin_box(frame, {.key = state + 1, .direction = ui::direction_t::row, .gap = ui::points(8.0f), .align_y = ui::alignment_t::center});
        ui::text_muted(frame, COMPONENT_STATE_NAMES[state], {.width = ui::fixed(66.0f)});
        ui::begin_box(frame, {.width = ui::fixed(110.0f)});
        ui::push_forced_state(frame, COMPONENT_STATES[state]);
        ui::number_field(frame, ui::format(frame, "##number%u", state), &page->states_number[state], {.step = 0.1, .unit = "m", .steppers = state == 0});
        ui::pop_forced_state(frame);
        ui::end_box(frame);
        ui::begin_box(frame, {.width = ui::fixed(100.0f)});
        ui::push_forced_state(frame, COMPONENT_STATES[state]);
        ui::slider(frame, ui::format(frame, "##slider%u", state), &page->slider_value, {.minimum = 0.0, .maximum = 1.0, .step = 0.05});
        ui::pop_forced_state(frame);
        ui::end_box(frame);
        ui::end_box(frame);
    }
    ui::end_box(frame);

    ui::begin_box(frame, {.id = "shapes", .width = ui::fixed(300.0f), .gap = ui::points(8.0f)});
    ui::text_muted(frame, "a run of them");
    ui::vector_field(frame, "##vector", &page->vector, {.step = 0.1});
    ui::text_muted(frame, "a group of ordinary controls");
    ui::begin_input_group(frame, {.id = "run"});
    ui::text_field(frame, "##path", page->group_text, sizeof(page->group_text), {}); // no width: the field grows inside the run, which grows into the column
    ui::button(frame, "Browse", {.kind = ui::button_kind_t::secondary});
    ui::end_input_group(frame);
    ui::text_muted(frame, "a value, and a span");
    ui::slider(frame, "##value", &page->slider_value, {.minimum = 0.0, .maximum = 1.0, .step = 0.05, .show_value = true});
    ui::range_slider(frame, "##range", &page->range_low, &page->range_high, {.minimum = 0.0, .maximum = 10.0, .step = 0.5});
    ui::text_muted(frame, "invalid, read only, typed only");
    ui::slider(frame, "##invalid", &page->slider_value, {.minimum = 0.0, .maximum = 1.0, .step = 0.05, .invalid = true});
    ui::number_field(frame, "##read", &page->number, {.step = 0.1, .unit = "m", .read_only = true});
    ui::number_field(frame, "##typed", &page->number, {.step = 0.1, .text_only = true});
    ui::end_box(frame);

    ui::end_box(frame);
}

// Group 6, in one picture: a dropdown by the five states, a menu open under its button with
// every kind of row it has - an icon row, a plain row that reserves the same gutter, an
// accelerator, a rule, a titled rule, a checked row and the keyboard's cursor on one - and a
// dropdown's list open beside it, never narrower than the control it belongs to.
static const char *_MENU_FORMATS[] = {"JPEG", "PNG", "TIFF"};

static void _declare_menus_page(ui::builder_t frame, page_t *page, uint32_t frame_index)
{
    const ui::theme_t &theme = page->theme;
    ui::begin_box(frame, {.width = ui::grow(),
                          .height = ui::grow(),
                          .direction = ui::direction_t::row,
                          .gap = ui::points(14.0f),
                          .padding = ui::edges(14.0f, 12.0f),
                          .style = {.fill = ui::solid(theme.background)}});

    // The menu's anchor goes at the top of its column, so the layer under it has the room to be
    // pictured whole; the states and the open list are in the other one.
    ui::begin_box(frame, {.id = "left", .width = ui::fixed(268.0f), .gap = ui::points(8.0f)});
    ui::button(frame, "File", {.kind = ui::button_kind_t::secondary});
    if (frame_index == 0)
    {
        ui::open_popup(frame, "file menu");
    }
    if (ui::begin_popup(frame, "file menu"))
    {
        uint32_t index = 0;
        ui::icon_index(ui::builtin_icons(), "file", &index);
        ui::menu_item(frame, ui::builtin_icons(), index, "New", "Cmd N");
        ui::icon_index(ui::builtin_icons(), "folder-open", &index);
        ui::menu_item(frame, ui::builtin_icons(), index, "Open...", "Cmd O");
        ui::menu_separator(frame);
        ui::menu_item(frame, "Import", "Cmd I");
        ui::menu_item(frame, "Export as...", "Shift Cmd E");
        ui::menu_separator(frame, "View");
        ui::menu_item(frame, "Word wrap", nullptr, page->word_wrap);
        // The keyboard's cursor: a menu takes focus, so the golden run gives it to a row rather
        // than forcing a state - which is what a person pressing Down would see.
        ui::push_forced_state(frame, ui::control_state_t::active);
        ui::menu_item(frame, "Minimap");
        ui::pop_forced_state(frame);
        ui::end_popup(frame);
    }
    ui::end_box(frame);

    ui::begin_box(frame, {.id = "right", .width = ui::grow(), .gap = ui::points(8.0f)});
    for (uint32_t state = 0; state < PYCO_COUNT_OF(COMPONENT_STATES); state++)
    {
        ui::begin_box(frame, {.key = state + 1, .direction = ui::direction_t::row, .gap = ui::points(8.0f), .align_y = ui::alignment_t::center});
        ui::text_muted(frame, COMPONENT_STATE_NAMES[state], {.width = ui::fixed(66.0f)});
        ui::push_forced_state(frame, COMPONENT_STATES[state]);
        ui::dropdown(frame, ui::format(frame, "##format%u", state), _MENU_FORMATS, PYCO_COUNT_OF(_MENU_FORMATS), &page->format, 130.0f);
        ui::pop_forced_state(frame);
        ui::end_box(frame);
    }
    ui::spacer(frame, 6.0f);
    ui::text_muted(frame, "a dropdown, open");
    ui::dropdown(frame, "##open", _MENU_FORMATS, PYCO_COUNT_OF(_MENU_FORMATS), &page->format, 170.0f);
    if (frame_index == 0)
    {
        // The list is a layer of the control's own, named under its id exactly as begin_dropdown
        // names it - the one place a test reaches for a component's internal name, because a
        // dropdown has no "open it" entry point of its own.
        ui::open(frame, ui::child_id(ui::id(frame, "##open"), "popup"),
                 {.kind = ui::layer_kind_t::menu, .anchor_id = ui::id(frame, "##open"), .placement = {.gap = 4.0f}});
    }
    ui::end_box(frame);

    ui::end_box(frame);
}

// Group 5's pickers: the whole color picker on the left - the saturation / value square with its
// cursor, the hue and alpha strips over their checkerboard, the before-and-after pair, the model
// row and a palette - and on the right a combo field with its list open and filtered to what has
// been typed, over a color field showing its swatch and hex.
static const char *_PICKER_ITEMS[] = {"Brass", "Bronze", "Brushed steel", "Copper", "Iron"};
static const color_t _PICKER_PALETTE[] = {{0.90f, 0.22f, 0.21f, 1.0f}, {0.96f, 0.49f, 0.00f, 1.0f}, {0.99f, 0.85f, 0.21f, 1.0f}, {0.26f, 0.63f, 0.28f, 1.0f}, {0.12f, 0.53f, 0.90f, 1.0f}, {0.37f, 0.21f, 0.69f, 1.0f}, {0.85f, 0.11f, 0.38f, 1.0f}, {1.00f, 1.00f, 1.00f, 0.38f}};

static void _declare_pickers_page(ui::builder_t frame, page_t *page, uint32_t frame_index)
{
    const ui::theme_t &theme = page->theme;
    ui::begin_box(frame, {.width = ui::grow(),
                          .height = ui::grow(),
                          .direction = ui::direction_t::row,
                          .gap = ui::points(14.0f),
                          .padding = ui::edges(14.0f, 12.0f),
                          .style = {.fill = ui::solid(theme.background)}});

    ui::begin_box(frame, {.id = "left", .gap = ui::points(6.0f)});
    ui::text_muted(frame, "the picker, whole");
    ui::color_picker(frame, "##picker", &page->picked,
                     {.alpha = true,
                      .model = ui::color_model_t::rgb,
                      .previous = &page->picked_before,
                      .swatches = _PICKER_PALETTE,
                      .swatch_count = PYCO_COUNT_OF(_PICKER_PALETTE)});
    ui::spacer(frame, 6.0f);
    ui::text_muted(frame, "read only, and a placeholder");
    ui::color_field(frame, "##read", &page->field_color, {.read_only = true});
    ui::combo_field(frame, "##empty", page->empty_text, sizeof(page->empty_text), _PICKER_ITEMS, PYCO_COUNT_OF(_PICKER_ITEMS), {.placeholder = "Material"});
    ui::end_box(frame);

    ui::begin_box(frame, {.id = "right", .width = ui::grow(), .gap = ui::points(8.0f)});
    ui::text_muted(frame, "a combo field, filtered");
    ui::combo_field(frame, "##combo", page->combo_text, sizeof(page->combo_text), _PICKER_ITEMS, PYCO_COUNT_OF(_PICKER_ITEMS));
    if (frame_index == 0)
    {
        // The list is the field's own layer, named under its id exactly as combo_field names it.
        // A golden run has no keyboard to type with, so the text is seeded and the list asked for.
        ui::open(frame, ui::child_id(ui::id(frame, "##combo"), "list"),
                 {.kind = ui::layer_kind_t::menu, .anchor_id = ui::id(frame, "##combo"), .placement = {.gap = 4.0f}, .focus = ui::layer_focus_t::leave});
    }
    ui::spacer(frame, 96.0f); // the list is drawn over this room
    ui::text_muted(frame, "a color field, and one in a channel model");
    ui::color_field(frame, "##color", &page->field_color, {.alpha = true});
    // `model` other than hex draws the picker's own channel run in the field, with the swatch as
    // the segment that opens the layer: the same control in the field as in the popup, which a
    // still picture is the only check for.
    ui::color_field(frame, "##channels", &page->field_color, {.alpha = true, .model = ui::color_model_t::rgb});
    ui::push_forced_state(frame, ui::control_state_t::disabled);
    ui::color_field(frame, "##disabled", &page->field_color, {});
    ui::pop_forced_state(frame);
    ui::end_box(frame);

    ui::end_box(frame);
}

// Group 5's dates: the four fields with their segments drawn - a date, a time, both in one run,
// and a span with the caret on one of its parts - a calendar in its day view with the week numbers,
// the adjacent days and the today marker, and the same calendar zoomed out to the months of a year.
static void _declare_dates_page(ui::builder_t frame, page_t *page, uint32_t frame_index)
{
    const ui::theme_t &theme = page->theme;
    ui::begin_box(frame, {.width = ui::grow(),
                          .height = ui::grow(),
                          .direction = ui::direction_t::row,
                          .gap = ui::points(14.0f),
                          .padding = ui::edges(14.0f, 12.0f),
                          .style = {.fill = ui::solid(theme.background)}});

    ui::begin_box(frame, {.id = "left", .width = ui::fixed(300.0f), .gap = ui::points(8.0f)});
    ui::text_muted(frame, "typed segment by segment");
    ui::date_field(frame, "##date", &page->due, {.clear_button = true});
    ui::time_field(frame, "##time", &page->due, {.hour12 = true, .step = 15, .list = true});
    ui::datetime_field(frame, "##both", &page->due, {.hour12 = true, .step = 15});
    ui::date_range_field(frame, "##span", &page->span_start, &page->span_end, {.clear_button = true});
    ui::push_forced_state(frame, ui::control_state_t::disabled);
    ui::date_field(frame, "##disabled", &page->due, {});
    ui::pop_forced_state(frame);
    ui::text_muted(frame, "the months of a year");
    ui::calendar(frame, "##months", &page->month_page, {.initial_view = ui::calendar_view_t::months});
    ui::end_box(frame);

    ui::begin_box(frame, {.id = "right", .width = ui::grow(), .gap = ui::points(6.0f)});
    ui::text_muted(frame, "a calendar, with the span it is picking");
    ui::calendar(frame, "##calendar", &page->due,
                 {.week_start = pyco::weekday_t::monday,
                  .range_start = page->span_start,
                  .range_end = page->span_end,
                  .week_numbers = true,
                  .adjacent_days = true,
                  .today_button = true,
                  .today = date(2026, 9, 7)}); // pinned: the marker is in the picture, and a golden cannot depend on the day it is run
    ui::end_box(frame);

    ui::end_box(frame);
    PYCO_UNUSED(frame_index);
}

// Group 7's tooltips. A headless window is never focused and the pointer is nowhere, so every
// tooltip here is shown by a forced `hovered` scope - the escape the component keeps for exactly
// this. The anchors are centred in halves of the page so that the sheets are pictured centred on
// them rather than clamped against a window edge: one short, one long enough to wrap at the
// tooltip's own measure, the open-ended form with a title and a shortcut in it, the same form
// with lines longer than its sheet, and one against the bottom edge where the placement
// flips the sheet above its anchor.
static void _declare_tooltips_page(ui::builder_t frame, page_t *page)
{
    const ui::theme_t &theme = page->theme;
    ui::begin_box(frame, {.width = ui::grow(),
                          .height = ui::grow(),
                          .gap = ui::points(10.0f),
                          .padding = ui::edges(14.0f, 12.0f),
                          .style = {.fill = ui::solid(theme.background)}});

    ui::text_muted(frame, "under its anchor, centred on it - and a wide one clamped into the window");
    ui::begin_box(frame, {.id = "top", .width = ui::grow(), .direction = ui::direction_t::row});
    // Hard against the left edge with a sheet far wider than it: the clamp that keeps a layer on
    // screen slides this one right, so its middle and its anchor's are nowhere near each other -
    // and the arrow has to point at the anchor. That is the whole reason the core draws it and a
    // component cannot: only the solve knows where the sheet ended up.
    ui::begin_box(frame, {.id = "clamped", .width = ui::grow(), .align_x = ui::alignment_t::start});
    ui::push_forced_state(frame, ui::control_state_t::hovered);
    ui::button(frame, "Publish", {.tooltip = "Uploads the build to the release channel, tags the commit and writes the changelog entry"});
    ui::pop_forced_state(frame);
    ui::end_box(frame);
    ui::begin_box(frame, {.id = "short", .width = ui::grow(), .align_x = ui::alignment_t::center});
    ui::push_forced_state(frame, ui::control_state_t::hovered);
    ui::button(frame, "Rebuild", {.kind = ui::button_kind_t::primary, .tooltip = "Rebuild the project"});
    ui::pop_forced_state(frame);
    ui::end_box(frame);
    ui::end_box(frame);

    ui::spacer(frame, 104.0f); // the room the two sheets above are drawn into
    ui::text_muted(frame, "the open-ended form: a title, a description and a shortcut in one sheet");
    ui::begin_box(frame, {.id = "middle", .width = ui::grow(), .align_x = ui::alignment_t::center});
    uint32_t index = 0;
    ui::icon_index(ui::builtin_icons(), "search", &index);
    ui::push_forced_state(frame, ui::control_state_t::hovered);
    ui::icon_button(frame, ui::builtin_icons(), index, "##find", {.kind = ui::button_kind_t::secondary});
    if (ui::begin_tooltip(frame))
    {
        ui::text(frame, "Find in files");
        ui::text_muted(frame, "Every file in the project, not only the open ones.");
        ui::text_muted(frame, "Shift Cmd F");
        ui::end_tooltip(frame);
    }
    ui::pop_forced_state(frame);
    ui::end_box(frame);

    ui::spacer(frame, 76.0f); // the room the open-ended sheet above is drawn into

    // The open-ended form with lines longer than its sheet: the sheet's width reaches every
    // fit child, so the description wraps at the measure, and a folder path - one token, `/` being no
    // break - is broken inside it, where it once drew past the sheet's edge.
    ui::text_muted(frame, "the open-ended form with long lines: wrapped, and a path broken inside the sheet");
    ui::begin_box(frame, {.id = "long", .width = ui::grow(), .align_x = ui::alignment_t::center});
    ui::push_forced_state(frame, ui::control_state_t::hovered);
    ui::button(frame, "pyco-base", {.kind = ui::button_kind_t::secondary});
    if (ui::begin_tooltip(frame))
    {
        ui::text(frame, "pyco-base");
        ui::text_muted(frame, "Opened yesterday, with four files changed on disk since and one of them still unsaved here.",
                       {.wrap = pyco::text::wrap_t::word_then_character});
        ui::text_muted(frame, "/Users/someone/Development/a_folder_long_enough_to_run_past_its_sheet/pyco-base",
                       {.wrap = pyco::text::wrap_t::word_then_character});
        ui::end_tooltip(frame);
    }
    ui::pop_forced_state(frame);
    ui::end_box(frame);

    ui::spacer(frame, 132.0f); // the room the long sheet above is drawn into

    // Beside its anchor rather than under it. A rail down the left edge wants this: below would
    // put the sheet over the next item down. `button_options_t::tooltip` has no side of its own -
    // a side is rare enough to be worth a call - so this is the explicit form.
    ui::text_muted(frame, "beside its anchor: what a strip down an edge asks for");
    ui::begin_box(frame, {.id = "beside", .width = ui::grow(), .direction = ui::direction_t::row});
    ui::push_forced_state(frame, ui::control_state_t::hovered);
    uint32_t rail_glyph = 0;
    ui::icon_index(ui::builtin_icons(), "folder", &rail_glyph);
    ui::icon_button(frame, ui::builtin_icons(), rail_glyph, "##explorer", {.kind = ui::button_kind_t::secondary});
    ui::tooltip(frame, "Explorer", {.side = ui::side_t::right});
    ui::pop_forced_state(frame);
    ui::end_box(frame);

    // Against the bottom edge: there is no room below, so the placement flips the sheet above its
    // anchor - the rule every floating root follows, pictured.
    ui::spacer(frame);
    ui::begin_box(frame, {.id = "bottom", .width = ui::grow(), .align_x = ui::alignment_t::center});
    ui::push_forced_state(frame, ui::control_state_t::hovered);
    ui::button(frame, "Discard", {.kind = ui::button_kind_t::danger, .tooltip = "No room below: this one is flipped above"});
    ui::pop_forced_state(frame);
    ui::end_box(frame);

    ui::end_box(frame);
}

// Group 8's dialogs: a modal over the dimmed page, its title over a rule, wrapped copy, a control
// that owns Escape of its own (a dropdown), and the button row - cancel then the primary action,
// with the ring on the primary action, which takes the keyboard as the dialog appears. The page
// beneath is ordinary content, drawn so that the dimmer has something to dim.
static void _declare_dialogs_page(ui::builder_t frame, page_t *page, uint32_t frame_index)
{
    const ui::theme_t &theme = page->theme;
    ui::begin_box(frame, {.width = ui::grow(),
                          .height = ui::grow(),
                          .gap = ui::points(8.0f),
                          .padding = ui::edges(14.0f, 12.0f),
                          .style = {.fill = ui::solid(theme.background)}});
    ui::heading(frame, "The page beneath");
    ui::text_muted(frame, "A modal blocks every press here and the core dims it with the theme's shadow.");
    ui::begin_box(frame, {.id = "row", .direction = ui::direction_t::row, .gap = ui::points(8.0f)});
    ui::button(frame, "Open", {.kind = ui::button_kind_t::secondary});
    ui::button(frame, "Rename", {.kind = ui::button_kind_t::secondary});
    ui::checkbox(frame, "Keep a backup", &page->word_wrap);
    ui::end_box(frame);
    for (uint32_t row = 0; row < 3; row++)
    {
        ui::box(frame, {.key = row + 1, .width = ui::grow(), .height = ui::fixed(26.0f), .style = {.fill = ui::solid(row & 1 ? theme.surface : theme.background_recessed), .corner_radius = ui::corners(4.0f)}});
    }

    if (frame_index == 0)
    {
        ui::open_modal(frame, "export");
    }
    if (ui::begin_modal(frame, "export", {.title = "Export the project"}))
    {
        ui::text_wrapped(frame, "A dialog is ordinary content in a sheet: the core centres it, dims what is beneath, gives the keyboard to it and traps Tab inside it.");
        ui::dropdown(frame, "Format", _MENU_FORMATS, PYCO_COUNT_OF(_MENU_FORMATS), &page->format, 150.0f);
        ui::dialog_buttons(frame, "Export", "Cancel", ui::button_kind_t::primary);
        ui::end_modal(frame);
    }
    ui::end_box(frame);
}

// Group 9's chrome: the four strips around a body, drawn as the window they frame. The top half
// is the regular toolbar with a folding command set wide enough to fit; the bottom is the compact
// variant, narrow enough that the set has folded into its "..." - the collapsing row and the
// overflow control the port replaced `toolbar_items`' measuring pass with.
static const char *_CHROME_RAIL[] = {"folder", "search", "settings"};
static const char *_CHROME_RAIL_LABELS[] = {"Explorer", "Search", "Settings"};
static const color_t _CHROME_RAIL_TINT = {0.85f, 0.42f, 0.16f, 1.0f}; // Search's own icon color, beside its badge

static void _chrome_window(ui::builder_t frame, page_t *page, bool compact, uint32_t commands, uint32_t frame_index)
{
    const ui::theme_t &theme = page->theme;
    uint32_t icons[4] = {};
    ui::icon_index(ui::builtin_icons(), "file", &icons[0]);
    ui::icon_index(ui::builtin_icons(), "folder-open", &icons[1]);
    ui::icon_index(ui::builtin_icons(), "copy", &icons[2]);
    ui::icon_index(ui::builtin_icons(), "trash", &icons[3]);
    ui::begin_box(frame, {.id = compact ? "compact" : "regular",
                          .width = ui::grow(),
                          .height = ui::grow(),
                          .style = {.border = ui::solid(theme.border), .border_width = ui::pixels(1.0f)},
                          .overflow = ui::overflow_t::clip});
    ui::begin_titlebar(frame);
    ui::icon(frame, ui::builtin_icons(), icons[0]);
    ui::text(frame, compact ? "narrow: the set has folded" : "pyco base");
    ui::titlebar_right(frame);
    uint32_t close = 0;
    ui::icon_index(ui::builtin_icons(), "x", &close);
    ui::icon_button(frame, ui::builtin_icons(), close, compact ? "##close2" : "##close", {.kind = ui::button_kind_t::ghost});
    ui::end_titlebar(frame);

    if (compact)
    {
        ui::begin_toolbar(frame, ui::toolbar_variant_t::compact);
    }
    else
    {
        ui::begin_toolbar(frame);
    }
    static ui::toolbar_item_t set[6] = {};
    set[0] = {{.label = "New", .shortcut = "Cmd N", .set = &ui::builtin_icons(), .icon = icons[1]}};
    set[1] = {{.label = "Open", .set = &ui::builtin_icons(), .icon = icons[1]}};
    set[2] = {{.label = "", .set = nullptr}, .separator = true};
    set[3] = {{.label = "Copy", .set = &ui::builtin_icons(), .icon = icons[2]}, .selected = true};
    set[4] = {{.label = "Delete", .set = &ui::builtin_icons(), .icon = icons[3], .badge = "3", .tint = theme.error}};
    set[5] = {{.label = "Export", .set = &ui::builtin_icons(), .icon = icons[1], .show_label = true, .menu = true}};
    ui::toolbar_items(frame, set, commands, &page->format);
    ui::toolbar_right(frame);
    ui::begin_toolbar_group(frame);
    ui::toolbar_toggle_button(frame, {.label = "Grid", .set = &ui::builtin_icons(), .icon = icons[2]}, true);
    ui::toolbar_toggle_button(frame, {.label = "Snap", .set = &ui::builtin_icons(), .icon = icons[3]}, false);
    ui::end_toolbar_group(frame);
    ui::end_toolbar(frame);

    ui::begin_box(frame, {.id = "body", .width = ui::grow(), .height = ui::grow(), .direction = ui::direction_t::row});
    ui::begin_actionbar(frame);
    for (uint32_t item = 0; item < PYCO_COUNT_OF(_CHROME_RAIL); item++)
    {
        uint32_t glyph = 0;
        ui::icon_index(ui::builtin_icons(), _CHROME_RAIL[item], &glyph);
        if (item + 1 == PYCO_COUNT_OF(_CHROME_RAIL))
        {
            ui::actionbar_bottom(frame);
        }
        if (item + 1 == PYCO_COUNT_OF(_CHROME_RAIL))
        {
            ui::actionbar_item(frame, "TP", "This project", false); // the bottom one's letters in its figure's place, the bar's own color
            continue;
        }
        ui::actionbar_item(frame, ui::builtin_icons(), glyph, _CHROME_RAIL_LABELS[item], item == 0, {.badge = item == 1 ? "2" : nullptr, .icon_color = item == 1 ? _CHROME_RAIL_TINT : color_t{}});
    }
    ui::end_actionbar(frame);
    ui::begin_box(frame, {.width = ui::grow(), .height = ui::grow(), .padding = ui::edges(10.0f), .style = {.fill = ui::solid(theme.background)}});
    ui::text_muted(frame, compact ? "the compact bar's blocks fill it" : "the body between the strips");
    ui::end_box(frame);
    ui::end_box(frame);

    ui::begin_statusbar(frame);
    ui::icon_index(ui::builtin_icons(), "grip-vertical", &icons[0]);
    ui::statusbar_item(frame, ui::builtin_icons(), icons[0], "main", ui::statusbar_item_kind_t::accent);
    ui::statusbar_separator(frame);
    ui::statusbar_item(frame, "Ln 42, Col 7", ui::statusbar_item_kind_t::normal, 100.0f);
    ui::statusbar_right(frame);
    // A statusbar item is a button, and a menu opened from one is the whole of what that takes:
    // open_popup anchors to the element before it. On the lower window - whose bar is at the foot
    // of the page, as an app's is at the foot of its window - the placement rule finds no room
    // beneath and flips the layer above the bar, which is what a statusbar menu looks like
    // everywhere. Only that one, so the picture holds one menu.
    ui::statusbar_item(frame, "2 problems", ui::statusbar_item_kind_t::warning);
    if (compact && frame_index == 0)
    {
        ui::open_popup(frame, "problems");
    }
    if (compact && ui::begin_popup(frame, "problems"))
    {
        ui::menu_item(frame, "shapes.cpp:184  unused parameter");
        ui::menu_item(frame, "ui.cpp:2210  signed / unsigned compare");
        ui::end_popup(frame);
    }
    ui::end_statusbar(frame);
    ui::end_box(frame);
}

static void _declare_chrome_page(ui::builder_t frame, page_t *page, uint32_t frame_index)
{
    ui::begin_box(frame, {.width = ui::grow(), .height = ui::grow(), .gap = ui::points(8.0f), .style = {.fill = ui::solid(page->theme.background)}});
    _chrome_window(frame, page, false, 6, frame_index);
    // The same window with the compact bar, narrow enough that the command set has folded into
    // its "..." - the collapsing row and the overflow control in one picture.
    ui::begin_box(frame, {.id = "narrow", .width = ui::fixed(330.0f), .height = ui::grow()});
    _chrome_window(frame, page, true, 6, frame_index);
    ui::end_box(frame);
    ui::end_box(frame);
}

// Group 10's panes: a sidebar beside an editor over a log - a split inside a split - and a
// proportional three-way under it, which is a third outside and a half inside. Every sash is the
// grab zone filled whole in `divider`; the last one is hovered so its accent tint is pictured.
static void _pane_filler(ui::builder_t frame, const char *title, ui::paint_t fill)
{
    ui::begin_box(frame, {.id = title, .width = ui::grow(), .height = ui::grow(), .padding = ui::edges(8.0f), .style = {.fill = fill}});
    ui::text_muted(frame, title);
    ui::end_box(frame);
}

static void _declare_panes_page(ui::builder_t frame, page_t *page)
{
    const ui::theme_t &theme = page->theme;
    ui::begin_box(frame, {.width = ui::grow(), .height = ui::grow(), .gap = ui::points(8.0f), .padding = ui::edges(8.0f), .style = {.fill = ui::solid(theme.background)}});

    ui::begin_box(frame, {.id = "workspace", .width = ui::grow(), .height = ui::fixed(230.0f), .style = {.border = ui::solid(theme.border), .border_width = ui::pixels(1.0f)}});
    const ui::pane_options_t split = {.split = ui::split_axis_t::columns, .size = &page->sidebar, .minimum_first = 90.0f};
    ui::begin_pane(frame, "split", split);
    _pane_filler(frame, "sidebar", ui::solid(theme.background_recessed));
    ui::split_next(frame, split);
    const ui::pane_options_t editor = {.split = ui::split_axis_t::rows, .size = &page->log_height, .track_second = true};
    ui::begin_pane(frame, "editor", editor);
    _pane_filler(frame, "editor", ui::solid(theme.surface));
    ui::split_next(frame, editor);
    _pane_filler(frame, "log", ui::solid(theme.background_recessed));
    ui::end_pane(frame);
    ui::end_pane(frame);
    ui::end_box(frame);

    ui::begin_box(frame, {.id = "thirds", .width = ui::grow(), .height = ui::grow(), .style = {.border = ui::solid(theme.border), .border_width = ui::pixels(1.0f)}});
    const ui::pane_options_t outer = {.split = ui::split_axis_t::columns, .size = &page->thirds, .proportional = true};
    ui::begin_pane(frame, "outer", outer);
    _pane_filler(frame, "one", ui::solid(theme.background_recessed));
    ui::split_next(frame, outer);
    const ui::pane_options_t inner = {.split = ui::split_axis_t::columns, .proportional = true};
    ui::begin_pane(frame, "inner", inner);
    _pane_filler(frame, "two", ui::solid(theme.surface));
    ui::split_next(frame, inner);
    _pane_filler(frame, "three", ui::solid(theme.background_recessed));
    ui::end_pane(frame);
    ui::end_pane(frame);
    ui::end_box(frame);

    ui::end_box(frame);
}

// The nodes the tree page draws - the same shape the core suite's cases use, with the icons, the
// badge and the dimmed leaf that only a picture can check. Three levels, because a guide has three
// jobs and the third (a through-line past a row whose own subtree continues) needs the depth.
static const ui::tree_node_t _TREE_PAGE_NODES[] = {
    {.id = 1, .depth = 0, .label = "assets", .has_children = true},
    {.id = 2, .depth = 1, .label = "shaders", .badge = "3", .has_children = true},
    {.id = 3, .depth = 2, .label = "cube.psl"},
    {.id = 4, .depth = 2, .label = "sky.psl"},
    {.id = 5, .depth = 1, .label = "textures", .has_children = true},
    {.id = 6, .depth = 2, .label = "noise.png"},
    {.id = 7, .depth = 0, .label = "docs", .has_children = true},
    {.id = 8, .depth = 1, .label = "ui.md", .icon_color = {0.85f, 0.42f, 0.16f, 1.0f}}, // an icon in a color of its own, and the rename tree's row: kept while renamed
    {.id = 9, .depth = 0, .label = "todo.txt", .dimmed = true},
};

static void _tree_page_nodes(ui::tree_node_t *nodes)
{
    uint32_t folder = 0;
    uint32_t file = 0;
    ui::icon_index(ui::builtin_icons(), "folder", &folder);
    ui::icon_index(ui::builtin_icons(), "file", &file);
    for (uint32_t index = 0; index < PYCO_COUNT_OF(_TREE_PAGE_NODES); index++)
    {
        nodes[index] = _TREE_PAGE_NODES[index];
        nodes[index].figures = &ui::builtin_icons();
        nodes[index].icon = nodes[index].has_children ? folder : file;
    }
}

static void _tree_page_well(ui::builder_t frame, const char *id, ui::extent_t height, const ui::theme_t &theme)
{
    ui::begin_box(frame, {.id = id,
                          .width = ui::grow(),
                          .height = height,
                          .style = {.fill = ui::solid(theme.surface), .border = ui::solid(theme.border), .border_width = ui::pixels(1.0f), .corner_radius = ui::corners(theme.corner_radius)},
                          .overflow = ui::overflow_t::clip});
}

// Three trees, because only one thing on a page can hold the keyboard and the tree has more than
// one state worth a picture. The main tree is drawn under a forced `focused`, which is how every
// other control here is pictured in a state a headless run has no keyboard to reach: its active
// row wears the outline the arrows move from, over a selection of two. Beside it a filter, showing
// the matches and the ancestors that lead to them whether or not those were open, and no expanders
// - while a filter is up the shape is the filter's, not the row's. Under that a rename, which
// holds the real keyboard: a rename ends the moment its field is deactivated, so a field that is
// not focused is a state the component never actually has.
static void _declare_tree_page(ui::builder_t frame, page_t *page)
{
    const ui::theme_t &theme = page->theme;
    ui::tree_node_t nodes[PYCO_COUNT_OF(_TREE_PAGE_NODES)];
    _tree_page_nodes(nodes);
    ui::begin_box(frame, {.width = ui::grow(), .height = ui::grow(), .direction = ui::direction_t::row, .gap = ui::points(8.0f), .padding = ui::edges(8.0f), .style = {.fill = ui::solid(theme.background)}});

    ui::begin_box(frame, {.id = "left", .width = ui::fixed(296.0f), .height = ui::grow()});
    _tree_page_well(frame, "main well", ui::grow(), theme);
    ui::push_forced_state(frame, ui::control_state_t::focused);
    ui::tree_view(frame, &page->tree_main, nodes, PYCO_COUNT_OF(nodes), {.multiple_selection = true});
    ui::pop_forced_state(frame);
    ui::end_box(frame);
    ui::end_box(frame);

    ui::begin_box(frame, {.id = "right", .width = ui::grow(), .height = ui::grow(), .gap = ui::points(8.0f)});
    _tree_page_well(frame, "filtered well", ui::fixed(150.0f), theme);
    ui::tree_view(frame, &page->tree_filtered, nodes, PYCO_COUNT_OF(nodes), {.filter = "psl"});
    ui::end_box(frame);
    _tree_page_well(frame, "rename well", ui::grow(), theme);
    ui::tree_view(frame, &page->tree_rename, nodes, PYCO_COUNT_OF(nodes), {});
    ui::end_box(frame);
    ui::end_box(frame);

    ui::end_box(frame);
}

// The table page's rows and columns. A dimmed row, a right-aligned numeric column and a column
// with no width of its own - the three things whose drawing only a picture can check.
static const char *_TABLE_PAGE_NAMES[] = {"pyco_base.h", "core.cpp", "shapes.cpp", "ui.psl", "scene.pdoc", "notes.md", "todo.txt", "atlas.png"};
static const char *_TABLE_PAGE_KINDS[] = {"Header", "Source", "Source", "Shader", "Document", "Markdown", "Text", "Image"};
static const char *_TABLE_PAGE_SIZES[] = {"412 KB", "88 KB", "141 KB", "3 KB", "22 MB", "6 KB", "1 KB", "2 MB"};

static const ui::table_column_t _TABLE_PAGE_COLUMNS[] = {
    {.id = 1, .label = "Name", .minimum_width = 110.0f, .sortable = true}, // no width: it takes what the others leave
    {.id = 2, .label = "Kind", .width = 90.0f, .minimum_width = 60.0f, .sortable = true},
    {.id = 3, .label = "Size", .width = 70.0f, .minimum_width = 55.0f, .sortable = true, .right_aligned = true},
};

static void _table_page_cell(void *user_data, uint32_t row_index, uint64_t row_id, uint64_t column_id, ui::table_cell_t *out_cell)
{
    PYCO_UNUSED(user_data);
    PYCO_UNUSED(row_id);
    out_cell->dimmed = row_index == 6; // todo.txt: present but secondary
    if (column_id == 1)
    {
        out_cell->text = _TABLE_PAGE_NAMES[row_index];
        out_cell->figures = &ui::builtin_icons();
        uint32_t glyph = 0;
        ui::icon_index(ui::builtin_icons(), "file", &glyph);
        out_cell->icon = glyph;
    }
    else if (column_id == 2)
    {
        out_cell->text = _TABLE_PAGE_KINDS[row_index];
    }
    else
    {
        out_cell->text = _TABLE_PAGE_SIZES[row_index];
    }
}

// Two tables, because the second says something the first cannot. Above: the header with the sort
// mark on the column the order is by, stripes under a two-row selection with the active row's
// outline on it - drawn under a forced `focused`, the only state a headless run has no keyboard to
// reach. Below, in half the room its floors need: every column is held at its floor and the table
// scrolls instead, because a floor that can be violated is not a floor.
static void _declare_table_page(ui::builder_t frame, page_t *page)
{
    const ui::theme_t &theme = page->theme;
    uint64_t ids[PYCO_COUNT_OF(_TABLE_PAGE_NAMES)];
    for (uint32_t index = 0; index < PYCO_COUNT_OF(ids); index++)
    {
        ids[index] = index + 1;
    }
    ui::begin_box(frame, {.width = ui::grow(), .height = ui::grow(), .gap = ui::points(10.0f), .padding = ui::edges(10.0f), .style = {.fill = ui::solid(theme.background)}});

    ui::begin_box(frame, {.id = "wide well",
                          .width = ui::grow(),
                          .height = ui::fixed(300.0f),
                          .style = {.fill = ui::solid(theme.surface), .border = ui::solid(theme.border), .border_width = ui::pixels(1.0f), .corner_radius = ui::corners(theme.corner_radius)},
                          .overflow = ui::overflow_t::clip});
    ui::push_forced_state(frame, ui::control_state_t::focused);
    ui::table_view(frame, &page->table_wide, _TABLE_PAGE_COLUMNS, PYCO_COUNT_OF(_TABLE_PAGE_COLUMNS), ids, PYCO_COUNT_OF(ids), {.multiple_selection = true, .striped = true, .cell = _table_page_cell});
    ui::pop_forced_state(frame);
    ui::end_box(frame);

    ui::begin_box(frame, {.id = "narrow holder", .width = ui::fixed(190.0f), .height = ui::grow(), .direction = ui::direction_t::row});
    ui::begin_box(frame, {.id = "narrow well",
                          .width = ui::grow(),
                          .height = ui::grow(),
                          .style = {.fill = ui::solid(theme.surface), .border = ui::solid(theme.border), .border_width = ui::pixels(1.0f), .corner_radius = ui::corners(theme.corner_radius)},
                          .overflow = ui::overflow_t::clip});
    // With `gridlines`: a rule on every column border and under every row, in `border`, which is
    // what turns a list of rows into a grid of cells. It is on the narrow table on purpose - the
    // one held at its floors, where the rules follow the horizontal scroll rather than a layout.
    ui::table_view(frame, &page->table_narrow, _TABLE_PAGE_COLUMNS, PYCO_COUNT_OF(_TABLE_PAGE_COLUMNS), ids, PYCO_COUNT_OF(ids),
                   {.striped = true, .gridlines = true, .cell = _table_page_cell});
    ui::end_box(frame);
    ui::end_box(frame);

    ui::end_box(frame);
}

// ---- the sheet, whole -----------------------------------------------------
// The grid's *drawing* is the half of this component no headless case reaches, because a style is
// a fill, an alignment, a rotation and four borders and every one of those is a picture. So one
// sheet with all of it on at once: headers on both axes, a frozen leading column with its seam,
// stripes under gridlines, two selected ranges with the active cell's outline inside the second,
// a merge drawn as one cell across four, a right-aligned money column, a header rotated in a band
// raised to hold it, a note wrapped in a taller row, a value spilling over the two empty cells
// beside it, one cell per border style, a pending cell the store has not answered for, and a
// column the app draws itself.
//
// The axes address two hundred rows and hold twenty, which is the ordinary shape of a sheet and
// what puts a thumb on both edges - a bar spans what is *used* plus one screenful, so a grid
// measured against its address space would have no aimable thumb at all.
constexpr uint32_t GRID_PAGE_ROWS = 200;
constexpr uint32_t GRID_PAGE_USED_ROWS = 20;
constexpr uint32_t GRID_PAGE_COLUMNS = 12;
constexpr uint32_t GRID_PAGE_USED_COLUMNS = 8;
constexpr uint32_t GRID_PAGE_MERGE_ROW = 0; // the anchor, two rows by two columns
constexpr uint32_t GRID_PAGE_MERGE_COLUMN = 6;
constexpr uint32_t GRID_PAGE_BORDER_ROW = 9; // the four border styles, one under the next in the note column
constexpr uint32_t GRID_PAGE_WRAP_ROW = 6;   // the taller row, whose note wraps
constexpr uint32_t GRID_PAGE_SPILL_ROW = 4;  // ...and the one whose note runs over the two empty cells beside it
constexpr uint32_t GRID_PAGE_NOTE_COLUMN = 5;

// Index 0 is the theme's default and is never read out of the table, which is why it is named.
enum class grid_page_style_t : uint32_t
{
    theme = 0,
    numeric,
    title,
    rotated,
    wrapped,
    border_solid,
    border_dashed,
    border_dotted,
    border_double,
    count,
};

static const char *GRID_PAGE_HEADERS[8] = {"Item", "Region", "Revenue", "Share", "Qty", "Note", "Owner", "Due"};
static const char *GRID_PAGE_ITEMS[10] = {"Anvil", "Bracket", "Cable", "Dowel", "Eyelet", "Flange", "Gasket", "Hinge", "Inlay", "Jig"};
static const char *GRID_PAGE_REGIONS[4] = {"North", "South", "East", "West"};
static const char *GRID_PAGE_OWNERS[5] = {"A. Rau", "M. Kerr", "J. Oduya", "S. Lind", "P. Vance"};
static const char *GRID_PAGE_BORDER_NAMES[4] = {"solid", "dashed", "dotted", "double"};
// The share column's values. A `draw` callback is handed its `user_data` and a rectangle and
// nothing else - the whole row is pulled before any of it is drawn, so a scratch field on the page
// would hold the last cell's number by the time the first one is drawn - so the pull points the
// callback at the app's own datum, which is what an app with a real store does anyway.
static const float32_t GRID_PAGE_SHARE[10] = {0.86f, 0.42f, 0.67f, 0.18f, 0.93f, 0.55f, 0.31f, 0.74f, 0.09f, 0.61f};

// A bar in the cell: `draw` replaces the *content* and nothing else, so the ground, the stripe,
// the selection wash and the rules are already down under it and the clip is the cell's. The
// colors are the app's own, as a data bar's always are - a theme has no token for "what this
// number means".
static void _grid_sheet_bar(void *user_data, ui::render_buffer_t buffer, rectangle_t area)
{
    const float32_t *share = (const float32_t *)user_data;
    float32_t height = area.height * 0.46f;
    rectangle_t track = {area.x + 4.0f, area.y + (area.height - height) * 0.5f, area.width - 8.0f, height};
    ui::add_rect(buffer, track, {.fill = ui::solid({1.0f, 1.0f, 1.0f, 0.08f}), .corner_radius = ui::corners(height * 0.5f)});
    rectangle_t bar = {track.x, track.y, track.width * *share, height};
    ui::add_rect(buffer, bar, {.fill = ui::solid({0.36f, 0.62f, 0.91f, 1.0f}), .corner_radius = ui::corners(height * 0.5f)});
}

static void _grid_sheet_cell(void *user_data, uint32_t row, uint32_t column, ui::grid_cell_t *out)
{
    page_t *page = (page_t *)user_data;
    // The merge's anchor. Its three covered neighbours are never asked for, which is what makes a
    // merge one cell with a bigger rectangle rather than four cells agreeing to look alike.
    if (row == GRID_PAGE_MERGE_ROW && column == GRID_PAGE_MERGE_COLUMN)
    {
        out->text = string("Draft - not final");
        out->style = (uint32_t)grid_page_style_t::title;
        return;
    }
    if (column == GRID_PAGE_NOTE_COLUMN && row >= GRID_PAGE_BORDER_ROW && row < GRID_PAGE_BORDER_ROW + 4)
    {
        // The four styles one under the next in one column, so the only thing that differs
        // between the four pictures is the thing being pictured.
        out->text = string(GRID_PAGE_BORDER_NAMES[row - GRID_PAGE_BORDER_ROW]);
        out->style = (uint32_t)grid_page_style_t::border_solid + row - GRID_PAGE_BORDER_ROW;
        return;
    }
    if (column == 0)
    {
        out->text = string(GRID_PAGE_ITEMS[row % 10]);
        return;
    }
    if (column == 1)
    {
        out->text = string(GRID_PAGE_REGIONS[row % 4]);
        return;
    }
    if (column == 2)
    {
        snprintf(page->grid_page_text, sizeof(page->grid_page_text), "$%u,%03u.00", 1 + row % 9, (row * 137) % 1000);
        out->text = string(page->grid_page_text);
        out->style = (uint32_t)grid_page_style_t::numeric;
        return;
    }
    if (column == 3)
    {
        out->draw = _grid_sheet_bar;
        out->user_data = (void *)&GRID_PAGE_SHARE[row % 10];
        return;
    }
    if (column == 4)
    {
        snprintf(page->grid_page_text, sizeof(page->grid_page_text), "%u", 12 + (row * 7) % 80);
        out->text = string(page->grid_page_text);
        out->style = (uint32_t)grid_page_style_t::numeric;
        return;
    }
    if (column == GRID_PAGE_NOTE_COLUMN)
    {
        if (row == GRID_PAGE_WRAP_ROW)
        {
            out->text = string("Wrapped in a taller row");
            out->style = (uint32_t)grid_page_style_t::wrapped;
            return;
        }
        if (row == GRID_PAGE_SPILL_ROW)
        {
            // Nothing in the two cells to its right, so this one is laid out across all three and
            // clipped there - which is the rule, and the reason the neighbours are left empty.
            out->text = string("Spills over the two empty cells beside it");
            return;
        }
        out->text = string(row % 3 == 0 ? "checked" : "");
        return;
    }
    if (row < GRID_PAGE_MERGE_ROW + 2 || row == GRID_PAGE_SPILL_ROW)
    {
        return; // under the merge, and beside the spill: empty on purpose
    }
    if (column == 6)
    {
        out->text = string(GRID_PAGE_OWNERS[row % 5]);
        return;
    }
    if (column == 7)
    {
        // A store that has not answered yet is a different thing from a cell with nothing in it,
        // and the grid draws the difference - never the stale text.
        if (row == 3 || row == 5)
        {
            out->pending = true;
            return;
        }
        snprintf(page->grid_page_text, sizeof(page->grid_page_text), "%02u Oct", 1 + row % 28);
        out->text = string(page->grid_page_text);
        return;
    }
}

static void _grid_sheet_header(void *user_data, ui::grid_axis_kind_t axis, uint32_t index, ui::grid_header_t *out)
{
    PYCO_UNUSED(user_data);
    if (axis != ui::grid_axis_kind_t::columns || index >= PYCO_COUNT_OF(GRID_PAGE_HEADERS))
    {
        return; // a row header keeps its 1-based number, and an unnamed column its A1 letter
    }
    out->label = string(GRID_PAGE_HEADERS[index]);
    if (index == 4)
    {
        // A header is a cell drawn with the band's defaults, so a style replaces that treatment
        // whole - the rotation included, which is why the band is raised to hold it.
        out->style = (uint32_t)grid_page_style_t::rotated;
    }
}

static uint32_t _grid_sheet_merges(void *user_data, const ui::grid_window_t &window, ui::grid_merge_t *out, uint32_t capacity)
{
    PYCO_UNUSED(user_data);
    bool intersects = window.row_begin < GRID_PAGE_MERGE_ROW + 2 && window.row_end > GRID_PAGE_MERGE_ROW &&
                      window.column_begin < GRID_PAGE_MERGE_COLUMN + 2 && window.column_end > GRID_PAGE_MERGE_COLUMN;
    if (!capacity || !intersects)
    {
        return 0;
    }
    out[0] = {GRID_PAGE_MERGE_ROW, GRID_PAGE_MERGE_COLUMN, 2, 2};
    return 1;
}

// The style table is **copied** by the grid, which is what lets it be built on the stack every
// frame - and building it every frame is the natural thing to write, since a style is derived
// from the theme.
static void _grid_page_styles(const ui::theme_t &theme, ui::grid_style_t *styles)
{
    styles[(uint32_t)grid_page_style_t::numeric].horizontal = ui::grid_align_t::trailing;
    ui::grid_border_t edge = {1.0f, ui::grid_border_style_t::solid, theme.accent};
    styles[(uint32_t)grid_page_style_t::title] = {.fill = ui::solid(theme.surface_active),
                                                  .horizontal = ui::grid_align_t::center,
                                                  .vertical = ui::grid_align_t::center,
                                                  .left = edge,
                                                  .right = edge,
                                                  .top = edge,
                                                  .bottom = edge};
    // A rotation turns about the cell's **leading-bottom corner**, which is where a slanted
    // header turns from in every sheet - so the text has to sit on that corner (`trailing`, which
    // puts its last line's bottom there) and be held off the leading edge by an indent, or the
    // quarter turn swings its first glyph out of the cell and the square clip cuts it off.
    styles[(uint32_t)grid_page_style_t::rotated] = {.vertical = ui::grid_align_t::trailing, .indent = 8.0f, .rotation = -0.7853982f};
    styles[(uint32_t)grid_page_style_t::wrapped] = {.vertical = ui::grid_align_t::center, .wrap = true};
    for (uint32_t which = 0; which < 4; which++)
    {
        ui::grid_border_t border = {2.0f, (ui::grid_border_style_t)((uint32_t)ui::grid_border_style_t::solid + which), theme.accent};
        ui::grid_style_t &style = styles[(uint32_t)grid_page_style_t::border_solid + which];
        style.horizontal = ui::grid_align_t::center;
        style.left = border;
        style.right = border;
        style.top = border;
        style.bottom = border;
    }
}

static void _declare_grid_page(ui::builder_t frame, page_t *page)
{
    const ui::theme_t &theme = page->theme;
    ui::grid_style_t styles[(uint32_t)grid_page_style_t::count] = {};
    _grid_page_styles(theme, styles);

    ui::begin_box(frame, {.width = ui::grow(), .height = ui::grow(), .padding = ui::edges(10.0f), .style = {.fill = ui::solid(theme.background)}});
    ui::begin_box(frame, {.id = "sheet well",
                          .width = ui::grow(),
                          .height = ui::grow(),
                          .style = {.fill = ui::solid(theme.surface), .border = ui::solid(theme.border), .border_width = ui::pixels(1.0f), .corner_radius = ui::corners(theme.corner_radius)},
                          .overflow = ui::overflow_t::clip});
    ui::grid_view(frame, &page->grid_sheet,
                  {.rows = GRID_PAGE_ROWS,
                   .columns = GRID_PAGE_COLUMNS,
                   .used_rows = GRID_PAGE_USED_ROWS,
                   .used_columns = GRID_PAGE_USED_COLUMNS,
                   .gridlines = true,
                   .striped = true,
                   .header_height = 46.0f, // room for the rotated one
                   .cell = _grid_sheet_cell,
                   .header = _grid_sheet_header,
                   .merges = _grid_sheet_merges,
                   .styles = styles,
                   .style_count = PYCO_COUNT_OF(styles),
                   .user_data = page});
    ui::end_box(frame);
    ui::end_box(frame);
}

// ---- the panes -------------------------------------------------------------
// Four panes over two row bands and two column bands, each showing a different region, which is
// the one picture that proves the **band link**: two panes over one scrolling band share that
// band's offset, so the row numbers must run on across the boundary between the two column bands
// and the column letters across the boundary between the two row bands. A broken link shows as
// rows that do not line up across a seam, and no headless assertion states that as plainly as a
// column of numbers that jumps.
//
// **A freeze on one axis and a split on the other**, which is the most one picture can hold: a
// freeze and a split on the *same* axis is a `band_conflict` and no sheet allows it, so asking
// for the split on both axes would leave the page with no frozen boundary at all - and the
// hairline seam and the shadow that falls from it once the band beside it is scrolled away are
// exactly what a still picture is the only check for.
//
// Every cell is its own A1 name and nothing else: the picture is about *where* each pane is, so
// anything else in a cell would only be in the way. The bottom-right pane is the one that carries
// both tracks - the last band that scrolls on each axis grows into whatever the fixed bands leave
// - and it is the one the staged wheel goes to, which leaves the pinned column pinned and moves
// each of the other three on exactly one axis.
constexpr uint32_t GRID_PANES_ROWS = 200;
constexpr uint32_t GRID_PANES_COLUMNS = 26;
constexpr float32_t GRID_PANES_COLUMN_WIDTH = 96.0f; // two wheel notches, so the scroll lands on a whole column
constexpr float32_t GRID_PANES_SPLIT_ROW = 144.0f;   // six rows in the first of the two row bands

static void _grid_panes_cell(void *user_data, uint32_t row, uint32_t column, ui::grid_cell_t *out)
{
    page_t *page = (page_t *)user_data;
    char letter[8];
    ui::grid_column_label(column, letter, sizeof(letter));
    snprintf(page->grid_panes_text, sizeof(page->grid_panes_text), "%s%u", letter, row + 1);
    out->text = string(page->grid_panes_text);
}

static void _declare_grid_panes_page(ui::builder_t frame, page_t *page)
{
    const ui::theme_t &theme = page->theme;
    ui::begin_box(frame, {.width = ui::grow(), .height = ui::grow(), .padding = ui::edges(10.0f), .style = {.fill = ui::solid(theme.background)}});
    ui::begin_box(frame, {.id = "panes well",
                          .width = ui::grow(),
                          .height = ui::grow(),
                          .style = {.fill = ui::solid(theme.surface), .border = ui::solid(theme.border), .border_width = ui::pixels(1.0f), .corner_radius = ui::corners(theme.corner_radius)},
                          .overflow = ui::overflow_t::clip});
    ui::grid_view(frame, &page->grid_split,
                  {.rows = GRID_PANES_ROWS,
                   .columns = GRID_PANES_COLUMNS,
                   .used_rows = GRID_PANES_ROWS,
                   .used_columns = GRID_PANES_COLUMNS,
                   .gridlines = true,
                   .striped = true,
                   .cell = _grid_panes_cell,
                   .user_data = page});
    ui::end_box(frame);
    ui::end_box(frame);
}

// ---- the grid mid-edit ---------------------------------------------------
// A cell being typed into, which is the one thing about this stage a headless run cannot reach by
// itself: there is no keyboard to type with, so the session is **staged open** through the same
// door a Rename command would use - `grid_begin_edit`, which is a request answered by the next
// `grid_view`. What the picture is for is three things a case cannot see. The editor **spills past
// its own column** over the cells to its right, as it does in every spreadsheet, and stops at the
// pane's edge rather than at the cell's - that is the clipping wrapper drawn. The selection stays
// washed behind it and the active cell keeps its outline, so the person can still see where they
// are. And beside it, the same component with the **app's** editor in the cell: a `code_field` on
// a formula, syntax colors and gutter and all, from a grid that has never heard of a formula.
static void _grid_page_cell(void *user_data, uint32_t row, uint32_t column, ui::grid_cell_t *out)
{
    page_t *page = (page_t *)user_data;
    static const char *WORDS[6] = {"North", "2481.00", "Q3", "1904.50", "Berlin", "88%"};
    if (row == 3 && column == 1)
    {
        out->text = string("a long value that does not fit");
        return;
    }
    if (row == 2 && column == 2)
    {
        // The formula grid's cell. The app's editor opens on the grid's own buffer, seeded from
        // the cell - so what a `code_field` colors here is what the sheet actually holds.
        out->text = string("= sum(a1, b2) * 1.5");
        return;
    }
    snprintf(page->grid_cell_text, sizeof(page->grid_cell_text), "%s", WORDS[(row * 3 + column) % 6]);
    out->text = string(page->grid_cell_text);
}

// The app's editor: whatever it declares here *is* the editor. One call, and the cell is a
// syntax-colored code field - which is the whole of what `cell_editor` is for.
static void _grid_page_editor(void *user_data, ui::builder_t frame, const ui::grid_edit_context_t &edit, ui::grid_edit_result_t *out)
{
    PYCO_UNUSED(user_data);
    PYCO_UNUSED(out);
    ui::begin_box(frame, {.id = "formula", .position = ui::position_t::absolute, .offset = {0.0f, 0.0f}, .width = ui::fixed(edit.area.width * 3.0f), .height = ui::fixed(edit.area.height * 3.0f)});
    ui::code_field(frame, "##formula", edit.text, edit.capacity, {.language = pyco::text::language_psl(), .rows = 3, .no_line_numbers = true, .no_find = true});
    ui::end_box(frame);
}

static void _declare_grid_editing_page(ui::builder_t frame, page_t *page)
{
    const ui::theme_t &theme = page->theme;
    ui::begin_box(frame, {.width = ui::grow(), .height = ui::grow(), .gap = ui::points(10.0f), .padding = ui::edges(10.0f), .direction = ui::direction_t::row, .style = {.fill = ui::solid(theme.background)}});

    ui::begin_box(frame, {.id = "library well",
                          .width = ui::grow(),
                          .height = ui::grow(),
                          .style = {.fill = ui::solid(theme.surface), .border = ui::solid(theme.border), .border_width = ui::pixels(1.0f), .corner_radius = ui::corners(theme.corner_radius)},
                          .overflow = ui::overflow_t::clip});
    ui::grid_view(frame, &page->grid_plain, {.rows = 40, .columns = 8, .gridlines = true, .striped = true, .cell = _grid_page_cell, .user_data = page});
    ui::end_box(frame);

    ui::begin_box(frame, {.id = "app well",
                          .width = ui::grow(),
                          .height = ui::grow(),
                          .style = {.fill = ui::solid(theme.surface), .border = ui::solid(theme.border), .border_width = ui::pixels(1.0f), .corner_radius = ui::corners(theme.corner_radius)},
                          .overflow = ui::overflow_t::clip});
    ui::grid_view(frame, &page->grid_formula, {.rows = 40, .columns = 8, .gridlines = true, .cell = _grid_page_cell, .cell_editor = _grid_page_editor, .user_data = page});
    ui::end_box(frame);

    ui::end_box(frame);
}

// The property grid. Two grids, because the second says what the first cannot: on the left the
// ordinary one - the two columns and the rule between them, a modified row's accent strip, a group
// header with its summary, a shut group, a disabled row and a row three lines tall, striped - and
// on the right the same rows under a forced `hovered`, which is the only way a headless run
// reaches the state the revert button and a header's fill are drawn in.
static void _property_page_rows(ui::builder_t frame, page_t *page, const char *key, bool tall)
{
    ui::properties_t *grid = key[0] == 'h' ? &page->properties_hovered : &page->properties_main;
    if (!ui::begin_properties(frame, grid, {.striped = true}))
    {
        return;
    }
    if (ui::begin_property(frame, grid, "Name"))
    {
        ui::text_field(frame, "##name", page->property_name, sizeof(page->property_name));
        ui::end_property(frame, grid);
    }
    if (ui::begin_property(frame, grid, "Visible"))
    {
        ui::checkbox(frame, "##visible", &page->property_visible);
        ui::end_property(frame, grid);
    }
    if (ui::begin_property_group(frame, grid, "Transform", {.summary = "world"}))
    {
        if (ui::begin_property(frame, grid, "Mass", {.modified = true}))
        {
            ui::number_field(frame, "##mass", &page->property_mass, {.step = 0.1, .decimals = 2, .unit = "kg"});
            ui::end_property(frame, grid);
        }
        if (ui::begin_property(frame, grid, "Layer", {.disabled = true}))
        {
            ui::number_field(frame, "##layer", &page->property_layer, {.step = 1.0});
            ui::end_property(frame, grid);
        }
        ui::end_property_group(frame, grid);
    }
    // Collapsed, so the shut chevron is in the picture: nothing inside it is declared at all.
    if (ui::begin_property_group(frame, grid, "Material", {.summary = "4"}))
    {
        if (ui::begin_property(frame, grid, "Shading"))
        {
            ui::checkbox(frame, "##shading", &page->property_visible);
            ui::end_property(frame, grid);
        }
        ui::end_property_group(frame, grid);
    }
    if (tall && ui::begin_property(frame, grid, "Notes"))
    {
        ui::text_area(frame, "##notes", page->property_notes, sizeof(page->property_notes), {.rows = 3});
        ui::end_property(frame, grid);
    }
    ui::end_properties(frame, grid);
}

static void _property_page_well(ui::builder_t frame, const char *id, const ui::theme_t &theme)
{
    ui::begin_box(frame, {.id = id,
                          .width = ui::grow(),
                          .height = ui::grow(),
                          .style = {.fill = ui::solid(theme.surface), .border = ui::solid(theme.border), .border_width = ui::pixels(1.0f), .corner_radius = ui::corners(theme.corner_radius)},
                          .overflow = ui::overflow_t::clip});
}

static void _declare_properties_page(ui::builder_t frame, page_t *page)
{
    const ui::theme_t &theme = page->theme;
    ui::begin_box(frame, {.width = ui::grow(), .height = ui::grow(), .direction = ui::direction_t::row, .gap = ui::points(10.0f), .padding = ui::edges(10.0f), .style = {.fill = ui::solid(theme.background)}});

    ui::begin_box(frame, {.id = "main", .width = ui::grow(), .height = ui::grow()});
    _property_page_well(frame, "main well", theme);
    _property_page_rows(frame, page, "main", true);
    ui::end_box(frame);
    ui::end_box(frame);

    ui::begin_box(frame, {.id = "hovered", .width = ui::grow(), .height = ui::grow()});
    _property_page_well(frame, "hovered well", theme);
    ui::push_forced_state(frame, ui::control_state_t::hovered);
    _property_page_rows(frame, page, "hovered", false);
    ui::pop_forced_state(frame);
    ui::end_box(frame);
    ui::end_box(frame);

    ui::end_box(frame);
}

// The nodes page: a seeded scene of 40 nodes over three types, two of them with the transform - a
// world, its lights (one switched off, so it and its child are dimmed), its props, a few markers with no name - and
// beside its outline the properties of the light the outline has selected. Made again for each backend's run: the
// rows and the grid are the caller's state, put back to a known one, as every page's is.
static const char *const _NODES_PAGE_KINDS[] = {"point", "spot", "area"};

static void _make_nodes_page_tree(page_t *page)
{
    using namespace nodes;
    if (page->nodes_tree._state)
    {
        tree_free(&page->nodes_tree);
    }
    ui::clear_nodes_outline(&page->nodes_outline);
    ui::clear_properties(&page->nodes_properties);
    page->nodes_outline.tree.allocator = page->allocator;
    page->nodes_properties.allocator = page->allocator;
    tree_t *tree = &page->nodes_tree;
    tree_init(tree, page->allocator);
    type_t group = register_type(tree, "group", sizeof(uint32_t), alignof(uint32_t));
    type_builder_t light_builder = begin_type(tree, "light");
    column_t intensity = add_column(&light_builder, "intensity", sizeof(float32_t), alignof(float32_t), value_kind_t::float32);
    column_t tint = add_column(&light_builder, "color", sizeof(color_t), alignof(color_t), value_kind_t::color);
    column_t kind = add_column(&light_builder, "kind", sizeof(uint8_t), alignof(uint8_t), value_kind_t::uint8);
    column_t shadows = add_column(&light_builder, "shadows", sizeof(uint8_t), alignof(uint8_t), value_kind_t::boolean);
    set_column_description(&light_builder, intensity, {.description = "lumens, roughly", .minimum = 0.0, .maximum = 10.0, .step = 0.1});
    set_column_description(&light_builder, kind, {.value_names = _NODES_PAGE_KINDS, .value_count = 3});
    add_transform(&light_builder);
    type_t light = end_type(&light_builder);
    type_builder_t marker_builder = begin_type(tree, "marker");
    add_column(&marker_builder, "label", 16, 1, value_kind_t::string);
    column_t aim = add_column(&marker_builder, "aim", sizeof(node_t), alignof(node_t), value_kind_t::node_reference);
    add_transform(&marker_builder);
    type_t marker = end_type(&marker_builder);
    node_t world = create(tree, group);
    set_name(tree, world, "World");
    set_scope(tree, world, true);
    node_t lights = create(tree, group);
    set_name(tree, lights, "Lights");
    attach(tree, lights, world);
    static const char *const LIGHT_NAMES[] = {"Sun", "Key light", "Fill light", "Rim light", "Lamp", "Candle"};
    node_t made[6] = {};
    for (uint32_t index = 0; index < 6; index++)
    {
        made[index] = create(tree, light);
        set_name(tree, made[index], LIGHT_NAMES[index]);
        attach(tree, made[index], lights);
        *(float32_t *)field(tree, made[index], intensity) = 1.0f + (float32_t)index * 1.5f;
        *(color_t *)field(tree, made[index], tint) = {1.0f, 0.85f - (float32_t)index * 0.1f, 0.6f, 1.0f};
        *(uint8_t *)field(tree, made[index], kind) = (uint8_t)(index % 3);
        *(uint8_t *)field(tree, made[index], shadows) = index % 2 == 0 ? 1 : 0;
        transform(tree, made[index])->position = {(float32_t)index * 2.0f, 4.0f, -1.0f};
        // a turn about y the pane shows as angles: the key light's 30 degrees
        transform(tree, made[index])->rotation = quaternion_from_euler({0.0f, (float32_t)index * 30.0f * PI / 180.0f, 0.0f});
    }
    node_t flame = create(tree, marker);
    set_name(tree, flame, "Flame");
    attach(tree, flame, made[5]);
    set_enabled(tree, made[5], false); // the candle out: it and its flame are dimmed
    node_t props = create(tree, group);
    set_name(tree, props, "Props");
    attach(tree, props, world);
    for (uint32_t index = 0; index < 24; index++)
    {
        node_t prop = create(tree, marker);
        if (index % 4 != 3)
        {
            char name[32];
            snprintf(name, sizeof(name), "Crate %02u", index + 1);
            set_name(tree, prop, name);
        }
        *(node_t *)field(tree, prop, aim) = made[index % 6];
        attach(tree, prop, props);
    }
    for (uint32_t index = 0; index < 3; index++)
    {
        create(tree, marker); // roots with no name: #slot
    }
    update_transforms(tree);
    page->nodes_shown = made[1];
    ui::tree_expand(&page->nodes_outline.tree, world.handle.value, true);
    ui::tree_expand(&page->nodes_outline.tree, lights.handle.value, true);
    page->nodes_outline.tree.active = made[1].handle.value;
    ui::nodes_outline_select(&page->nodes_outline, made[1], true);
}

static void _declare_nodes_page(ui::builder_t frame, page_t *page)
{
    const ui::theme_t &theme = page->theme;
    ui::begin_box(frame, {.width = ui::grow(), .height = ui::grow(), .direction = ui::direction_t::row, .gap = ui::points(10.0f), .padding = ui::edges(10.0f), .style = {.fill = ui::solid(theme.background)}});
    ui::begin_box(frame, {.id = "outline", .width = ui::fixed(260.0f), .height = ui::grow()});
    _property_page_well(frame, "outline well", theme);
    ui::nodes_outline(frame, &page->nodes_tree, &page->nodes_outline, {.height = 520.0f, .rename = true, .statistics = true}); // a height and the line under it, inside it
    ui::end_box(frame);
    ui::end_box(frame);
    ui::begin_box(frame, {.id = "properties", .width = ui::grow(), .height = ui::grow()});
    _property_page_well(frame, "properties well", theme);
    ui::nodes_properties(frame, &page->nodes_tree, page->nodes_shown, &page->nodes_properties);
    ui::end_box(frame);
    ui::end_box(frame);
    ui::end_box(frame);
}

// The dockspace. Two of them, because the second says what the first cannot: on the left a
// workspace with a columns split over a rows split - a selected tab with its accent line, an
// unselected one beside it, the close marks, and the dividers between the regions - and on the
// right the same five panels in one bar with 190 points to put them in, where the collapsing row
// folds what does not fit into the overflow and the angled silhouette is in the picture.
static const char *_DOCK_PAGE_LABELS[] = {"Explorer", "Editor", "Log", "Inspector", "Timeline"};
static const char *_DOCK_PAGE_ICONS[] = {"folder", "file", "list", "settings", "clock"};

static void _dock_page_body(ui::builder_t frame, uint64_t panel)
{
    ui::begin_box(frame, {.width = ui::grow(), .gap = ui::points(4.0f), .padding = ui::edges(10.0f, 8.0f)});
    if (panel == 1)
    {
        ui::text_muted(frame, "chunk_01.pdoc");
        ui::text_muted(frame, "chunk_02.pdoc");
    }
    else if (panel == 2)
    {
        ui::text(frame, "if (rough < 0.04)");
        ui::text(frame, "    return specular;");
    }
    else
    {
        ui::text_muted(frame, "13:04:21  compiled");
    }
    ui::end_box(frame);
}

static void _dock_page_space(ui::builder_t frame, page_t *page, bool narrow, uint32_t frame_index)
{
    ui::dock_t *dock = narrow ? &page->dock_narrow : &page->dock_wide;
    ui::dockspace_options_t options = {};
    // The bar's own shape, which only a picture can check: a strip taller than the tabs standing
    // in it, rounded top corners, and a gap between them - a rounded tab that touches the next
    // one reads as a run rather than as a button.
    options.tab_bar_height = 34.0f;
    options.tab_height = 26.0f;
    options.tab_corner_radius = 5.0f;
    options.tab_gap = narrow ? 0.0f : 3.0f; // the narrow one keeps the hairline between two touching tabs
    options.tab_accent_line = true;
    options.tabs_offset = 8.0f;
    options.tab_shape = narrow ? ui::dock_tab_shape_t::angled : ui::dock_tab_shape_t::rectangle;
    uint64_t shell = ui::id(frame, narrow ? "narrow" : "wide");
    if (!narrow)
    {
        // Where the staged drag picks a tab up and where it drops it: the middle of Explorer's
        // tab, and the boundary between Editor's and Inspector's. Read from the rectangles the
        // last solve gave them, so the staging follows the layout.
        uint64_t left = ui::child_id(ui::child_id(ui::child_id(shell, "bar", 1), "tabs"), "tab", 1);
        uint64_t right = ui::child_id(ui::child_id(ui::child_id(shell, "bar", 3), "tabs"), "tab", 4);
        ui::element_result_t from = ui::element_result(frame, left);
        ui::element_result_t to = ui::element_result(frame, right);
        page->drag_from = from.present ? _window_point(frame, {from.rectangle.x + from.rectangle.width * 0.5f, from.rectangle.y + from.rectangle.height * 0.5f}) : vector2_t{};
        page->drop_at = to.present ? _window_point(frame, {to.rectangle.x + to.rectangle.width * 0.4f, to.rectangle.y + to.rectangle.height * 0.5f}) : vector2_t{};
    }
    // Editor's panel holds the keyboard: its leaf's open tab at full strength
    // beside the wide workspace's other two leaves and the narrow one's bar, each faded - a leaf that
    // holds the keyboard beside leaves that do not, in both tab shapes. Asked for rather than
    // clicked, as the fields page asks, and landing on the frame after - asked in frame 2, since a
    // dockspace lays out no panel in its first frame and a request for an element nobody declared
    // is dropped by the next resolve, and before the staged press on a tab in frame 3, which is
    // `no_blur` and a drag and moves no keyboard. A panel's element is named by its dock and not by
    // the shell it stands in (one id in every window).
    if (!narrow && frame_index == 2)
    {
        ui::focus(frame, ui::dock_panel_id(*dock, 2));
    }
    ui::dockspace(frame, narrow ? "narrow" : "wide", dock, options);
    // Explorer's tab carries a label the app has claimed: `text_muted` on a *selected* tab, which
    // is the shape of a provisional tab in an editor that opens a file on a single click - and
    // the one thing about it only a picture can check. It is the tab the staged drag picks up, so
    // the core's image carries the color too, its label and its icon (a tab's
    // drag is a payload, and its image the core's). The face half of the same option is deliberately not
    // staged here: a wider face would fold a tab into the overflow and take the drag's own tab
    // off the bar with it, and what a face reaches is measured exactly in `pyco-base-tests`.
    ui::panel_options_t claimed = {};
    claimed.tab_text_color = page->theme.text_muted;
    for (uint32_t index = 0; index < (narrow ? 5u : 4u); index++)
    {
        uint32_t glyph = 0;
        ui::icon_index(ui::builtin_icons(), _DOCK_PAGE_ICONS[index], &glyph);
        ui::panel_options_t options_for_panel = index == 0 && !narrow ? claimed : ui::panel_options_t{};
        options_for_panel.figures = &ui::builtin_icons();
        options_for_panel.icon = glyph;
        if (ui::begin_panel(frame, dock, index + 1, _DOCK_PAGE_LABELS[index], options_for_panel))
        {
            _dock_page_body(frame, index + 1);
            ui::end_panel(frame, dock);
        }
    }
    ui::end_dockspace(frame, dock);
}

// one bar of three tabs at rest - two named "main.cpp" told apart by their second texts, the selected one and
// another, dimmer after the label each - and a third with a long name and a long second text at the tab's widest, its
// second text giving way and the label whole. No padding around the dockspace: the three tabs take all but some
// 17 points of the page's 640, and the third must not go to "More tabs".
static void _declare_dock_detail_page(ui::builder_t frame, page_t *page)
{
    const ui::theme_t &theme = page->theme;
    ui::begin_box(frame, {.width = ui::grow(), .height = ui::grow(), .style = {.fill = ui::solid(theme.background)}});
    ui::dockspace_options_t options = {};
    options.tab_bar_height = 34.0f;
    options.tab_height = 26.0f;
    options.tab_corner_radius = 5.0f;
    options.tab_gap = 3.0f;
    options.tab_accent_line = true;
    options.tabs_offset = 8.0f;
    ui::dockspace(frame, "detail", &page->dock_detail, options);
    static const char *const labels[3] = {"main.cpp", "main.cpp", "preferences_dialog.cpp"};
    static const char *const details[3] = {"src/app", "tests/core", "src/ui/dialogs/settings/a/folder/deep/enough/to/give/way"};
    for (uint32_t index = 0; index < 3; index++)
    {
        if (ui::begin_panel(frame, &page->dock_detail, index + 1, labels[index], {.tab_detail = details[index]}))
        {
            ui::text(frame, labels[index]);
            ui::end_panel(frame, &page->dock_detail);
        }
    }
    ui::end_dockspace(frame, &page->dock_detail);
    ui::end_box(frame);
}

static void _declare_dock_page(ui::builder_t frame, page_t *page, uint32_t frame_index)
{
    const ui::theme_t &theme = page->theme;
    ui::begin_box(frame, {.width = ui::grow(), .height = ui::grow(), .direction = ui::direction_t::row, .gap = ui::points(10.0f), .padding = ui::edges(10.0f), .style = {.fill = ui::solid(theme.background)}});
    ui::begin_box(frame, {.id = "wide holder", .width = ui::grow(), .height = ui::grow()});
    _dock_page_space(frame, page, false, frame_index);
    ui::end_box(frame);
    ui::begin_box(frame, {.id = "narrow holder", .width = ui::fixed(190.0f), .height = ui::grow()});
    _dock_page_space(frame, page, true, frame_index);
    ui::end_box(frame);
    ui::end_box(frame);
}

// A staged pointer event. The **deltas matter**: the core's drag threshold is a sum of the motion
// deltas, not a difference of positions, so a move that carries none can never start a drag - a
// staged gesture would hover and press correctly and then simply refuse to drag, which is what it
// did until this took `previous`.
static void _queue_pointer(ui::context_t context, float32_t x, float32_t y, bool down, vector2_t *previous = nullptr, uint32_t modifiers = 0)
{
    application::event_t event = {};
    event.type = down ? application::event_type_t::mouse_down : application::event_type_t::mouse_move;
    event.button = application::mouse_button_t::left;
    event.modifiers = modifiers; // what a payload drag reads its operation from
    event.x = x;
    event.y = y;
    if (previous)
    {
        event.delta_x = x - previous->x;
        event.delta_y = y - previous->y;
        *previous = {x, y};
    }
    ui::_queue_event(context, event);
}

// The left button coming up where the pointer is: the other half of a staged click, on a frame of
// its own - a press and a release in one frame hide every bug the press alone causes.
static void _queue_release(ui::context_t context, float32_t x, float32_t y)
{
    application::event_t event = {};
    event.type = application::event_type_t::mouse_up;
    event.button = application::mouse_button_t::left;
    event.x = x;
    event.y = y;
    ui::_queue_event(context, event);
}

// ---- the drag page --------------------------------------------------------
// A drag in flight is the one thing about drag and drop no forced state can stand in for, so it is
// staged with real pointer events that carry their deltas: a press on a frame of its own, the
// travel on the next, and the pointer held there for the frames after. Two pictures over one
// declaration, since one pointer carries one drag. `drag_page`: the first chip - a selection of
// three pictures, the platform's copy key held - over the well that takes pictures, so the image
// shows its picture, its label, its count and the copy badge on the corner nearest the pointer,
// the well shows the accent border inside its own edge and the wash, and the well beside it, which
// takes only sounds, shows nothing. Both wells decide by what the drag carries - they read its
// file list as they declare - and the chips build theirs only when a drag begins, which are the
// two shapes an application's own file chips and wells have. `drag_tree_page`: a row of the tree held over another row's
// middle, so the image is an icon and a label with no badge - a move - the row has no highlight of
// the core's, and the caller's own indicator says "into" where the row's pointer is.
// What to look for: the image clear of the pointer at both scales, the badge on the sheet's corner,
// the highlight's border not clipped, nothing on the second well, and the tint on the whole row.

#if defined(__APPLE__)
constexpr uint32_t DRAG_PAGE_COPY_KEYS = application::MODIFIER_ALT;
#else
constexpr uint32_t DRAG_PAGE_COPY_KEYS = application::MODIFIER_CONTROL;
#endif

static const ui::tree_node_t _DRAG_PAGE_NODES[] = {
    {.id = 1, .depth = 0, .label = "Scene", .has_children = true},
    {.id = 2, .depth = 1, .label = "Camera"},
    {.id = 3, .depth = 1, .label = "Lights", .has_children = true},
    {.id = 4, .depth = 2, .label = "Key light"},
    {.id = 5, .depth = 2, .label = "Fill light"},
    {.id = 6, .depth = 1, .label = "Props", .has_children = true},
    {.id = 7, .depth = 2, .label = "Crate"},
};

// A point of a rectangle the last solve gave, in window points - what an event is in.
static vector2_t _drag_page_point(ui::builder_t frame, rectangle_t rectangle, float32_t across, float32_t down)
{
    return rectangle.width > 0.0f ? _window_point(frame, {rectangle.x + rectangle.width * across, rectangle.y + rectangle.height * down}) : vector2_t{};
}

// What a re-orderable tree draws for itself while one of its rows is held over another: the whole
// row tinted in its middle zone, a line at the edge it would land on otherwise. The row reads the
// pointer in its own space, which is the only thing this is decided from.
static void _drag_page_row(void *user_data, ui::builder_t frame, const ui::tree_row_t &row)
{
    const page_t *page = (const page_t *)user_data;
    if (!row.drop_source)
    {
        return;
    }
    float32_t device = row.item.scale; // last frame's pixels, by the scale they were solved at
    float32_t width = row.item.rectangle.width / device;
    float32_t height = row.item.rectangle.height / device;
    float32_t y = row.item.pointer.y / device;
    ui::render_buffer_t buffer = ui::element_render(frame, row.item.element);
    if (y >= height * 0.25f && y <= height * 0.75f)
    {
        // "into": the whole row, tinted and outlined - outlined so that the picture tells it from
        // the selection's fill on the row that was pressed, which on a preset with a grey accent
        // is very nearly the same tone
        color_t tint = page->theme.accent;
        tint.a *= 0.25f;
        ui::add_rect(buffer, {1.0f, 1.0f, width - 2.0f, height - 2.0f},
                     {.fill = ui::solid(tint), .border = ui::solid(page->theme.accent), .border_width = ui::points(1.0f), .corner_radius = ui::corners(page->theme.corner_radius)});
        return;
    }
    float32_t edge = y < height * 0.25f ? 1.0f : height - 1.0f;
    vector2_t line[2] = {{row.content_x, edge}, {width, edge}};
    ui::add_stroke(buffer, line, 2, {.paint = ui::solid(page->theme.accent), .width = ui::points(2.0f)});
}

// The chips: what each stands for on disk. The first is a selection of three pictures.
struct drag_page_chip_t
{
    const char *label;
    const char *paths[3];
    uint32_t path_count;
};
static const drag_page_chip_t _DRAG_PAGE_CHIPS[] = {
    {"brick.png", {"/assets/textures/brick.png", "/assets/textures/moss.png", "/assets/textures/slate.png"}, 3},
    {"impact.wav", {"/assets/sounds/impact.wav"}, 1},
    {"notes.txt", {"/assets/notes.txt"}, 1},
};

// The clipboard's own signature, asked once when the drag begins: the lazy form of a source, and a
// file list built by filesystem's own helper - the shapes an application's file chips have.
static bool _drag_page_provide(void *user_data, const char *mime_type, allocator_t *allocator, void **data, size_t *size)
{
    const drag_page_chip_t *chip = (const drag_page_chip_t *)user_data;
    if (strcmp(mime_type, application::FORMAT_FILES) != 0)
    {
        return false;
    }
    return filesystem::uri_list_from_paths(allocator, chip->paths, chip->path_count, data, size) && *data;
}

// Does the drag this frame sees carry files, every one of them with one of these extensions? What
// a well that takes a drag only for what is in it asks as it declares.
static bool _drag_page_carries(ui::builder_t frame, page_t *page, const char *extensions)
{
    const void *list = nullptr;
    size_t list_size = 0;
    if (!ui::drag_data(frame, application::FORMAT_FILES, &list, &list_size))
    {
        return false;
    }
    char **paths = nullptr;
    uint32_t count = filesystem::uri_list_paths(page->allocator, list, list_size, &paths);
    bool every = count > 0;
    for (uint32_t index = 0; index < count; index++)
    {
        every = every && filesystem::path_has_extension(string(paths[index]), extensions);
    }
    if (paths)
    {
        free(page->allocator, paths);
    }
    return every;
}

// A chip: a thing with a name that can be picked up. Its payload is announced and built when the
// drag begins; its image is the picture when it has one and its icon otherwise.
static ui::item_t _drag_page_chip(ui::builder_t frame, page_t *page, const drag_page_chip_t *files, const char *glyph, bool pictured)
{
    static const char *const formats[] = {application::FORMAT_FILES};
    const char *label = files->label;
    uint32_t icon = 0;
    ui::icon_index(ui::builtin_icons(), glyph, &icon);
    ui::drag_source_t source = {};
    source.formats = formats;
    source.format_count = 1;
    source.provide = _drag_page_provide;
    source.user_data = (void *)files; // a constant of the program: it outlives the frame
    source.operations = application::DROP_COPY | application::DROP_MOVE;
    source.image.picture = pictured ? page->picture : ui::paint_t{};
    source.image.figures = &ui::builtin_icons();
    source.image.icon = icon;
    source.image.label = label;
    source.image.count = files->path_count;
    ui::item_t chip = ui::begin_item(frame,
                                     {.id = label,
                                      .direction = ui::direction_t::row,
                                      .gap = ui::points(6.0f),
                                      .padding = ui::edges(10.0f, 6.0f),
                                      .align_y = ui::alignment_t::center,
                                      .style = {.fill = ui::solid(page->theme.surface), .border = ui::solid(page->theme.border), .border_width = ui::pixels(1.0f), .corner_radius = ui::corners(page->theme.corner_radius)}},
                                     {.drag_source = &source});
    ui::icon(frame, ui::builtin_icons(), icon);
    ui::text(frame, label);
    ui::end_box(frame);
    return chip;
}

// A well that takes files only for what they are: it declares that it takes the drag only while
// the drag in view carries nothing but those.
static ui::item_t _drag_page_well(ui::builder_t frame, page_t *page, const char *label, const char *extensions)
{
    static const char *const formats[] = {application::FORMAT_FILES};
    ui::drop_target_t takes = {formats, 1, application::DROP_COPY | application::DROP_MOVE};
    bool wanted = _drag_page_carries(frame, page, extensions);
    ui::item_t well = ui::begin_item(frame,
                                     {.id = label,
                                      .width = ui::grow(),
                                      .height = ui::grow(),
                                      .padding = ui::edges(12.0f),
                                      .style = {.fill = ui::solid(page->theme.surface), .border = ui::solid(page->theme.border), .border_width = ui::pixels(1.0f), .corner_radius = ui::corners(page->theme.corner_radius)}},
                                     {.drop_target = wanted ? &takes : nullptr});
    ui::text_muted(frame, label);
    ui::end_box(frame);
    return well;
}

static void _declare_drag_page(ui::builder_t frame, page_t *page)
{
    const ui::theme_t &theme = page->theme;
    ui::tree_node_t nodes[PYCO_COUNT_OF(_DRAG_PAGE_NODES)];
    uint32_t folder = 0;
    uint32_t file = 0;
    ui::icon_index(ui::builtin_icons(), "folder", &folder);
    ui::icon_index(ui::builtin_icons(), "file", &file);
    for (uint32_t index = 0; index < PYCO_COUNT_OF(_DRAG_PAGE_NODES); index++)
    {
        nodes[index] = _DRAG_PAGE_NODES[index];
        nodes[index].figures = &ui::builtin_icons();
        nodes[index].icon = nodes[index].has_children ? folder : file;
    }
    ui::begin_box(frame, {.width = ui::grow(), .height = ui::grow(), .gap = ui::points(12.0f), .padding = ui::edges(16.0f), .style = {.fill = ui::solid(theme.background)}});

    ui::begin_box(frame, {.id = "chips", .direction = ui::direction_t::row, .gap = ui::points(8.0f)});
    ui::item_t picked = _drag_page_chip(frame, page, &_DRAG_PAGE_CHIPS[0], "file", true);
    _drag_page_chip(frame, page, &_DRAG_PAGE_CHIPS[1], "file", false);
    _drag_page_chip(frame, page, &_DRAG_PAGE_CHIPS[2], "file", false);
    ui::end_box(frame);

    ui::begin_box(frame, {.id = "wells", .width = ui::grow(), .height = ui::fixed(110.0f), .direction = ui::direction_t::row, .gap = ui::points(12.0f)});
    ui::item_t takes_files = _drag_page_well(frame, page, "Takes pictures", "png;jpg;jpeg;bmp");
    _drag_page_well(frame, page, "Takes sounds", "wav;ogg;flac");
    ui::end_box(frame);

    _tree_page_well(frame, "tree well", ui::grow(), theme);
    uint64_t rows = ui::child_id(ui::id(frame, "tree", (uint64_t)(uintptr_t)&page->drag_tree), "rows");
    rectangle_t carried = ui::element_result(frame, ui::child_id(rows, "Camera", 2)).rectangle;
    rectangle_t onto = ui::element_result(frame, ui::child_id(rows, "Lights", 3)).rectangle;
    ui::tree_view(frame, &page->drag_tree, nodes, PYCO_COUNT_OF(nodes), {.drag_rows = true, .row_callback = _drag_page_row, .user_data = page});
    ui::end_box(frame);

    ui::end_box(frame);

    // Where the staged drag picks up and where it is held, from the rectangles the last solve gave:
    // the first chip onto the left of the well that takes it - which leaves the image room - or a
    // row of the tree onto the middle of another.
    if (page->kind == page_kind_t::drag)
    {
        page->drag_from = _drag_page_point(frame, picked.rectangle, 0.5f, 0.5f);
        page->drop_at = _drag_page_point(frame, takes_files.rectangle, 0.25f, 0.4f);
    }
    else
    {
        page->drag_from = _drag_page_point(frame, carried, 0.5f, 0.5f);
        page->drop_at = _drag_page_point(frame, onto, 0.5f, 0.5f);
    }
}

// ---- the drop fields pages -------------------------------------------------
// The places a drag is let go of in a tool, and three pictures of them over one declaration - one
// pointer carries one drag, and a staged drag begins with a press, which closes a popup: so the
// open picker, the asset drag and the text drag are each a picture of their own.
//
// `drop_fields_page`: the reference field in its states - set with a picture, set with an icon,
// none, **missing**, mixed and disabled - a path field with its folder, and one reference field
// with its picker **staged open and filtered**: a press on its leading slot, then "ti" typed into
// the search, so the list holds the tiles and nothing else, the cursor on the first.
// `drop_fields_drag_page`: an asset chip held over the empty texture slot, which takes it - the
// core's highlight on the **frame**, its border inside the frame's own edge and following its
// rounding, which is the thing to look at at 2, and the image with the **link** badge - beside
// the sound slot, which shows nothing under the same drag.
// `drop_fields_text_page`: a sentence held over a text field that **had the keyboard before the
// drag began** (the chip leaves the keyboard alone, as a tree's row does): the frame keeps its
// focused border, there is one mark, at the drop point, and the field's own caret at the end of
// its value is not drawn - with a number field beside it, which shows nothing.

static const char *const _DROP_FIELDS_FORMAT = "application/x-test-asset"; // a uint64_t: the asset's id

struct drop_fields_asset_t
{
    uint64_t id;
    const char *name;
    const char *kind;
    const char *glyph; // null: its picture
};
static const drop_fields_asset_t _DROP_FIELDS_ASSETS[] = {
    {1, "brick", "Texture", nullptr},
    {2, "normals", "Texture", "file"},
    {3, "impact", "Sound", "player-play"},
    {4, "moss", "Texture", nullptr},
    {10, "tile 00", "Texture", nullptr},
    {11, "tile 01", "Texture", "file"},
    {12, "tile 02", "Texture", nullptr},
    {13, "tile 03", "Texture", "file"},
    {14, "tile 04", "Texture", nullptr},
};
constexpr uint64_t DROP_FIELDS_GONE = 99; // an id the table does not hold: a deleted texture

// One field's view of the page: the page for its picture, and the kind the slot holds.
struct drop_fields_slot_t
{
    const page_t *page;
    const char *kind;
};

static const drop_fields_asset_t *_drop_fields_asset(uint64_t id)
{
    for (uint32_t index = 0; index < PYCO_COUNT_OF(_DROP_FIELDS_ASSETS); index++)
    {
        if (_DROP_FIELDS_ASSETS[index].id == id)
        {
            return &_DROP_FIELDS_ASSETS[index];
        }
    }
    return nullptr;
}

static bool _drop_fields_describe(void *user_data, uint64_t value, ui::reference_t *out)
{
    const drop_fields_slot_t *slot = (const drop_fields_slot_t *)user_data;
    const drop_fields_asset_t *asset = _drop_fields_asset(value);
    out->detail = asset ? asset->kind : slot->kind; // a missing texture is still a missing *texture*
    if (!asset)
    {
        return false;
    }
    out->name = asset->name;
    if (asset->glyph)
    {
        out->figures = &ui::builtin_icons();
        ui::icon_index(ui::builtin_icons(), asset->glyph, &out->icon);
    }
    else
    {
        out->picture = slot->page->picture;
    }
    return true;
}

// The index-th asset of the slot's kind whose name holds the filter; 0 past the last.
static uint64_t _drop_fields_match(const drop_fields_slot_t *slot, const char *filter, uint32_t wanted, uint32_t *count)
{
    uint32_t found = 0;
    uint64_t at = 0;
    for (uint32_t index = 0; index < PYCO_COUNT_OF(_DROP_FIELDS_ASSETS); index++)
    {
        const drop_fields_asset_t &asset = _DROP_FIELDS_ASSETS[index];
        if (strcmp(asset.kind, slot->kind) != 0 || (filter && filter[0] && !strstr(asset.name, filter)))
        {
            continue;
        }
        at = found == wanted ? asset.id : at;
        found++;
    }
    if (count)
    {
        *count = found;
    }
    return at;
}

static uint32_t _drop_fields_count(void *user_data, const char *filter)
{
    uint32_t count = 0;
    _drop_fields_match((const drop_fields_slot_t *)user_data, filter, 0, &count);
    return count;
}

static uint64_t _drop_fields_candidate(void *user_data, const char *filter, uint32_t index) { return _drop_fields_match((const drop_fields_slot_t *)user_data, filter, index, nullptr); }

static bool _drop_fields_resolve(void *user_data, const char *format, const void *data, size_t size, uint64_t *value)
{
    const drop_fields_slot_t *slot = (const drop_fields_slot_t *)user_data;
    uint64_t id = 0;
    if (!ui::format_matches(_DROP_FIELDS_FORMAT, format) || size != sizeof(id))
    {
        return false;
    }
    memcpy(&id, data, sizeof(id));
    const drop_fields_asset_t *asset = _drop_fields_asset(id);
    if (!asset || strcmp(asset->kind, slot->kind) != 0)
    {
        return false; // the slot decides by what the bytes are: a sound is no texture
    }
    *value = id;
    return true;
}

// A caption and the reference field it names; the field's frame as the last solve left it.
static rectangle_t _drop_fields_reference(ui::builder_t frame, const drop_fields_slot_t *slot, const char *caption, const char *label, uint64_t *value, ui::reference_field_options_t options)
{
    static const char *const formats[] = {_DROP_FIELDS_FORMAT};
    options.describe = _drop_fields_describe;
    options.candidate_count = _drop_fields_count;
    options.candidate = _drop_fields_candidate;
    options.formats = formats;
    options.format_count = 1;
    options.resolve = _drop_fields_resolve;
    options.user_data = (void *)slot;
    ui::begin_box(frame, {.id = caption, .width = ui::grow(), .direction = ui::direction_t::row, .gap = ui::points(10.0f), .align_y = ui::alignment_t::center});
    ui::text_muted(frame, caption, {.width = ui::fixed(64.0f)});
    rectangle_t solved = ui::element_result(frame, ui::id(frame, label)).rectangle;
    ui::reference_field(frame, label, value, options);
    ui::end_box(frame);
    return solved;
}

// A chip that carries something: an asset by its id, or a sentence.
static ui::item_t _drop_fields_chip(ui::builder_t frame, page_t *page, const char *label, const char *glyph, const uint64_t *asset, const char *sentence)
{
    uint32_t icon = 0;
    ui::icon_index(ui::builtin_icons(), glyph, &icon);
    application::clipboard_flavor_t flavor = {};
    if (asset)
    {
        flavor = {_DROP_FIELDS_FORMAT, asset, sizeof(*asset)};
    }
    else
    {
        flavor = {application::FORMAT_TEXT, sentence, strlen(sentence)};
    }
    ui::drag_source_t source = {};
    source.flavors = &flavor;
    source.flavor_count = 1;
    source.operations = asset ? (application::DROP_COPY | application::DROP_LINK) : application::DROP_COPY;
    source.image.picture = asset ? page->picture : ui::paint_t{};
    source.image.figures = &ui::builtin_icons();
    source.image.icon = icon;
    source.image.label = label;
    ui::item_options_t carrying = {};
    carrying.drag_source = &source;
    carrying.no_blur = sentence != nullptr; // the sentence is carried to a field that keeps the keyboard, as a row of a tree would carry it
    ui::item_t chip = ui::begin_item(frame,
                                     {.id = label,
                                      .direction = ui::direction_t::row,
                                      .gap = ui::points(6.0f),
                                      .padding = ui::edges(10.0f, 6.0f),
                                      .align_y = ui::alignment_t::center,
                                      .style = {.fill = ui::solid(page->theme.surface), .border = ui::solid(page->theme.border), .border_width = ui::pixels(1.0f), .corner_radius = ui::corners(page->theme.corner_radius)}},
                                     carrying);
    ui::icon(frame, ui::builtin_icons(), icon);
    ui::text(frame, label);
    ui::end_box(frame);
    return chip;
}

static void _declare_drop_fields_page(ui::builder_t frame, page_t *page, uint32_t frame_index)
{
    const ui::theme_t &theme = page->theme;
    static const uint64_t carried_asset = 4; // "moss", a texture
    drop_fields_slot_t textures = {page, "Texture"};
    drop_fields_slot_t sounds = {page, "Sound"};
    ui::begin_box(frame, {.width = ui::grow(), .height = ui::grow(), .gap = ui::points(12.0f), .padding = ui::edges(16.0f), .style = {.fill = ui::solid(theme.background)}});

    ui::begin_box(frame, {.id = "chips", .direction = ui::direction_t::row, .gap = ui::points(8.0f)});
    ui::item_t asset_chip = _drop_fields_chip(frame, page, "moss.png", "file", &carried_asset, nullptr);
    ui::item_t text_chip = _drop_fields_chip(frame, page, "A sentence", "pencil", nullptr, "mossy ");
    ui::end_box(frame);

    ui::begin_box(frame, {.id = "columns", .width = ui::grow(), .height = ui::grow(), .direction = ui::direction_t::row, .gap = ui::points(20.0f)});

    ui::begin_box(frame, {.id = "states", .width = ui::fixed(300.0f), .gap = ui::points(8.0f)});
    // The sound slot above the empty texture slot: the image hangs below and right of the pointer,
    // so the field that shows nothing under the drag is the one it does not cover.
    _drop_fields_reference(frame, &textures, "Albedo", "##albedo", &page->reference_albedo, {});
    _drop_fields_reference(frame, &sounds, "Sound", "##sound", &page->reference_sound, {});
    rectangle_t empty_slot = _drop_fields_reference(frame, &textures, "Normal", "##normal", &page->reference_normal, {});
    _drop_fields_reference(frame, &textures, "Missing", "##missing", &page->reference_missing, {});
    _drop_fields_reference(frame, &textures, "Mixed", "##mixed", &page->reference_mixed, {.mixed = true});
    _drop_fields_reference(frame, &textures, "Locked", "##locked", &page->reference_locked, {.disabled = true});
    ui::begin_box(frame, {.id = "Output", .width = ui::grow(), .direction = ui::direction_t::row, .gap = ui::points(10.0f), .align_y = ui::alignment_t::center});
    ui::text_muted(frame, "Output", {.width = ui::fixed(64.0f)});
    ui::path_field(frame, "##output", page->drop_path, sizeof(page->drop_path), {.kind = ui::path_field_kind_t::save_file, .extensions = "png"});
    ui::end_box(frame);
    ui::end_box(frame);

    ui::begin_box(frame, {.id = "typed", .width = ui::grow(), .gap = ui::points(8.0f)});
    uint64_t picked = ui::id(frame, "##picked");
    rectangle_t door = ui::element_result(frame, ui::child_id(picked, "leading")).rectangle;
    ui::reference_field(frame, "##picked", &page->reference_picked,
                        {.describe = _drop_fields_describe, .candidate_count = _drop_fields_count, .candidate = _drop_fields_candidate, .user_data = &textures});
    // Under the field whose picker opens on the first page, and clear of it: a number field and a
    // text field, which are the third page's - the number field first, where the image a text
    // drag carries does not cover it.
    ui::box(frame, {.height = ui::fixed(page->kind == page_kind_t::drop_fields ? 250.0f : 0.0f)});
    ui::number_field(frame, "##gain", &page->drop_gain, {.step = 0.1});
    uint64_t name = ui::id(frame, "##name");
    uint64_t name_value = ui::child_id(name, "value");
    rectangle_t name_box = ui::element_result(frame, name_value).rectangle;
    ui::text_field(frame, "##name", page->drop_name, sizeof(page->drop_name));
    ui::end_box(frame);

    ui::end_box(frame);
    ui::end_box(frame);

    // What each picture stages, from the rectangles the last solve gave.
    if (page->kind == page_kind_t::drop_fields)
    {
        page->drag_from = _drag_page_point(frame, door, 0.5f, 0.5f); // a press on the door: the picker
    }
    else if (page->kind == page_kind_t::drop_fields_drag)
    {
        page->drag_from = _drag_page_point(frame, asset_chip.rectangle, 0.5f, 0.5f);
        page->drop_at = _drag_page_point(frame, empty_slot, 0.3f, 0.6f);
    }
    else
    {
        if (frame_index == 0)
        {
            ui::focus(frame, name_value, ui::focus_reason_t::pointer); // it has the keyboard before the drag begins, and the caret at the end of its value
        }
        page->drag_from = _drag_page_point(frame, text_chip.rectangle, 0.5f, 0.5f);
        // between "Brick" and " wall": a third of the way along the value
        page->drop_at = name_box.width > 0.0f ? _window_point(frame, {name_box.x + 34.0f * ui::scale(frame), name_box.y + name_box.height * 0.5f}) : vector2_t{};
    }
}

// ---- the anchor page --------------------------------------------------------
// Marks an anchored box's function places from this frame's rectangles: one beside each row of an
// open card, straddling its right border level with the row's middle; one beside each row of a card
// whose body is half revealed, held into the row's clip, so the rows cut away stack their marks on the
// body's closing edge; and a line drawn after placement between two marks with a dot anchored half
// way along it - the shape of a probe on a wire. Look for every mark centred on the border, the four
// on the second card's edge two by two, and the dot on the line.

static vector2_t _anchor_page_centre(rectangle_t rectangle) { return {rectangle.x + rectangle.width * 0.5f, rectangle.y + rectangle.height * 0.5f}; }

static vector2_t _anchor_page_place(void *user_data, ui::builder_t builder, ui::element_t element)
{
    using namespace ui;
    PYCO_UNUSED(element);
    const anchor_mark_t *mark = (const anchor_mark_t *)user_data;
    element_result_t parent = element_result(builder, mark->parent);
    element_result_t across = element_result(builder, mark->across);
    vector2_t at = {};
    if (mark->other)
    {
        vector2_t first = _anchor_page_centre(across.rectangle);
        vector2_t second = _anchor_page_centre(element_result(builder, mark->other).rectangle);
        at = {(first.x + second.x) * 0.5f, (first.y + second.y) * 0.5f};
    }
    else
    {
        element_result_t level = element_result(builder, mark->level);
        float32_t y = level.rectangle.y + level.rectangle.height * 0.5f;
        at = {across.rectangle.x + across.rectangle.width, mark->clamp ? clamp(y, level.clip.y, level.clip.y + level.clip.height) : y};
    }
    return {(at.x - parent.rectangle.x) / parent.scale - mark->half, (at.y - parent.rectangle.y) / parent.scale - mark->half};
}

// The line between two marks, drawn after placement in the stage's own points.
static void _anchor_page_line(void *user_data, ui::builder_t builder, ui::element_t element)
{
    using namespace ui;
    const page_t *page = (const page_t *)user_data;
    element_result_t stage = element_result(builder, page->anchor_marks[8].parent);
    vector2_t ends[2] = {_anchor_page_centre(element_result(builder, page->anchor_marks[8].across).rectangle), _anchor_page_centre(element_result(builder, page->anchor_marks[8].other).rectangle)};
    for (uint32_t end_index = 0; end_index < 2; end_index++)
    {
        ends[end_index] = {(ends[end_index].x - stage.rectangle.x) / stage.scale, (ends[end_index].y - stage.rectangle.y) / stage.scale};
    }
    add_stroke(element_render(builder, element), ends, 2, {.width = points(2.0f), .cap = shapes::cap_t::round, .paint = solid(page->theme.text_muted)});
}

static void _anchor_page_card(ui::builder_t frame, const page_t *page, const char *name, vector2_t at, float32_t revealed_share)
{
    using namespace ui;
    const theme_t &tokens = page->theme;
    begin_box(frame, {.id = name, .position = position_t::absolute, .offset = at, .width = fixed(170.0f), .direction = direction_t::column, .style = {.fill = solid(tokens.background_raised), .border = solid(tokens.border), .border_width = pixels(1.0f), .corner_radius = corners(6.0f)}});
    begin_box(frame, {.id = "header", .width = grow(), .height = fixed(26.0f), .padding = edges(8.0f, 0.0f), .align_y = alignment_t::center, .style = {.fill = solid(tokens.surface)}});
    ui::text(frame, name);
    end_box(frame);
    begin_box(frame, {.id = "body", .width = grow(), .height = revealed_share < 1.0f ? revealed(revealed_share) : fit(), .direction = direction_t::column, .overflow = overflow_t::clip});
    static const char *const ROWS[4] = {"Color", "Roughness", "Normal", "Height"};
    for (uint32_t row = 0; row < 4; row++)
    {
        begin_box(frame, {.id = "row", .key = row + 1, .width = grow(), .height = fixed(28.0f), .padding = edges(8.0f, 0.0f), .align_y = alignment_t::center});
        ui::text(frame, ROWS[row]);
        end_box(frame);
    }
    end_box(frame);
    end_box(frame);
}

// ---- the gpu's weighing's cases ------------------------------------------------------------------
// Both pages are laid out in **device pixels**, every coordinate divided by the scale on its way into the buffer: a
// whole pixel then is one at 1.5 as at 1, which is what the weighing's rules turn on.

// Where a record sits against its clip of 30 x 18 pixels: its own box is 12 x 8.
struct clip_placement_t
{
    float32_t x, y;
};
// In order: inside, with room; flush with the left, the right, the top, the bottom; across each side; outside by 0.5 and
// by 0.6 on the left, by 0.5 on the right and by 1 below; at a quarter, a half and three quarters of a pixel.
static const clip_placement_t CLIP_PLACEMENTS[] = {
    {9.0f, 5.0f},
    {0.0f, 5.0f},
    {18.0f, 5.0f},
    {9.0f, 0.0f},
    {9.0f, 10.0f},
    {-6.0f, 5.0f},
    {24.0f, 5.0f},
    {9.0f, -4.0f},
    {9.0f, 14.0f},
    {-12.5f, 5.0f},
    {-12.6f, 5.0f},
    {30.5f, 5.0f},
    {9.0f, 19.0f},
    {9.25f, 5.25f},
    {0.5f, 5.5f},
    {17.75f, 9.75f},
};
// The few the shadowed rect and the stroke take against the clips that are not plain: inside, flush, across, out by 0.5 and 0.6.
static const uint32_t CLIP_PLACEMENTS_FEW[] = {0, 1, 6, 9, 10};
constexpr float32_t CLIP_CELL_WIDTH = 40.0f; // pixels, the clip of 30 x 18 at (5, 6) in it
constexpr float32_t CLIP_CELL_HEIGHT = 30.0f;
constexpr uint32_t CLIP_CELLS_A_ROW = 16;

enum class clip_record_kind_t : uint32_t
{
    rect = 0,
    bordered, // a border and a radius: still a rect without a shadow
    word,
    image,
    shadowed,
    stroke,
};

enum class clip_kind_t : uint32_t
{
    whole = 0,
    fractional,
    rounded,
    turned,
    nested, // a rounded clip inside a plain one
};

static void _clip_verdict_record(ui::render_buffer_t buffer, const page_t *page, const text::paragraph_t &word, clip_record_kind_t kind, float32_t x, float32_t y, float32_t scale)
{
    const ui::theme_t &theme = page->theme;
    rectangle_t box = {x / scale, y / scale, 12.0f / scale, 8.0f / scale};
    switch (kind)
    {
    case clip_record_kind_t::rect:
        ui::add_rect(buffer, box, {.fill = ui::solid(theme.accent)});
        break;
    case clip_record_kind_t::bordered:
        ui::add_rect(buffer, box, {.fill = ui::solid(theme.success), .border = ui::solid(theme.text), .border_width = ui::points(1.0f / scale), .corner_radius = ui::corners(3.0f / scale)});
        break;
    case clip_record_kind_t::word:
        ui::add_text(buffer, word, {x / scale, y / scale}, ui::solid(theme.text));
        break;
    case clip_record_kind_t::image:
        ui::add_rect(buffer, box, {.fill = page->picture});
        break;
    case clip_record_kind_t::shadowed:
        ui::add_rect(buffer, box, {.fill = ui::solid(theme.warning), .shadow = {.blur = ui::points(3.0f / scale), .offset = {1.0f / scale, 2.0f / scale}, .color = {0.0f, 0.0f, 0.0f, 0.6f}}});
        break;
    case clip_record_kind_t::stroke:
    {
        const vector2_t points[3] = {{x / scale, (y + 8.0f) / scale}, {(x + 6.0f) / scale, y / scale}, {(x + 12.0f) / scale, (y + 8.0f) / scale}};
        ui::add_stroke(buffer, points, 3, {.width = ui::points(1.5f / scale), .paint = ui::solid(theme.danger)});
        break;
    }
    }
}

// One cell: its clip pushed, the clip's own area filled (a rect flush with its clip on every side), the record placed.
static void _clip_verdict_cell(ui::render_buffer_t buffer, const page_t *page, const text::paragraph_t &word, clip_kind_t clip, clip_record_kind_t kind, const clip_placement_t &placement, uint32_t cell, float32_t scale)
{
    float32_t left = 5.0f + CLIP_CELL_WIDTH * (float32_t)(cell % CLIP_CELLS_A_ROW);
    float32_t top = 6.0f + CLIP_CELL_HEIGHT * (float32_t)(cell / CLIP_CELLS_A_ROW);
    float32_t width = 30.0f;
    float32_t height = 18.0f;
    bool turned = clip == clip_kind_t::turned;
    if (turned)
    {
        // Turned about the clip's centre: the clip and its record under one transform, the clip's corner at the origin.
        ui::transform_push(buffer, {.translation = {(left + width * 0.5f) / scale, (top + height * 0.5f) / scale}, .rotation = 0.35f});
        left = -width * 0.5f;
        top = -height * 0.5f;
    }
    if (clip == clip_kind_t::fractional)
    {
        left += 0.3f;
        top += 0.3f;
        width -= 0.6f;
        height -= 0.6f;
    }
    rectangle_t area = {left / scale, top / scale, width / scale, height / scale};
    if (clip == clip_kind_t::nested)
    {
        ui::clip_push(buffer, area);
        ui::clip_push(buffer, {(left + 2.0f) / scale, (top + 2.0f) / scale, (width - 4.0f) / scale, (height - 4.0f) / scale}, ui::corners(6.0f / scale));
    }
    else
    {
        ui::clip_push(buffer, area, clip == clip_kind_t::rounded ? ui::corners(6.0f / scale) : ui::corners_t{});
    }
    ui::add_rect(buffer, area, {.fill = ui::solid(page->theme.surface)});
    _clip_verdict_record(buffer, page, word, kind, left + placement.x, top + placement.y, scale);
    ui::clip_pop(buffer);
    if (clip == clip_kind_t::nested)
    {
        ui::clip_pop(buffer);
    }
    if (turned)
    {
        ui::transform_pop(buffer);
    }
}

static void _declare_clip_verdict_page(ui::builder_t frame, page_t *page)
{
    ui::element_t element = ui::box(frame, {.id = "clip verdicts", .width = ui::fixed(page->size.x), .height = ui::fixed(page->size.y), .style = {.fill = ui::solid(page->theme.background)}});
    ui::render_buffer_t buffer = ui::element_render(frame, element);
    float32_t scale = ui::scale(frame);
    text::context_t atlas = ui::text_context(ui::context(frame));
    text::paragraph_t word = text::layout(atlas, {text::builtin_face(atlas, text::font_t::inter), 10.0f}, string("Ag"), {}, allocator_temporary());
    uint32_t cell = 0;
    const clip_record_kind_t tight[4] = {clip_record_kind_t::rect, clip_record_kind_t::bordered, clip_record_kind_t::word, clip_record_kind_t::image};
    for (uint32_t clip_index = 0; clip_index < 2; clip_index++)
    {
        for (uint32_t kind_index = 0; kind_index < PYCO_COUNT_OF(tight); kind_index++)
        {
            for (uint32_t placement = 0; placement < PYCO_COUNT_OF(CLIP_PLACEMENTS); placement++)
            {
                _clip_verdict_cell(buffer, page, word, (clip_kind_t)clip_index, tight[kind_index], CLIP_PLACEMENTS[placement], cell++, scale);
            }
        }
    }
    const clip_kind_t shaped[3] = {clip_kind_t::rounded, clip_kind_t::turned, clip_kind_t::nested};
    for (uint32_t clip_index = 0; clip_index < PYCO_COUNT_OF(shaped); clip_index++)
    {
        for (uint32_t kind = (uint32_t)clip_record_kind_t::shadowed; kind <= (uint32_t)clip_record_kind_t::stroke; kind++)
        {
            for (uint32_t few = 0; few < PYCO_COUNT_OF(CLIP_PLACEMENTS_FEW); few++)
            {
                _clip_verdict_cell(buffer, page, word, shaped[clip_index], (clip_record_kind_t)kind, CLIP_PLACEMENTS[CLIP_PLACEMENTS_FEW[few]], cell++, scale);
            }
        }
    }
}

// Joins from 10 to 170 degrees: a row each of miter (the default limit of 4, which bevels the sharp ones), miter under a
// limit of 20, round and bevel; then thin triangles through add_convex at six angles. Pixels, as the clip page's.
static void _declare_join_sweep_page(ui::builder_t frame, page_t *page)
{
    const ui::theme_t &theme = page->theme;
    ui::element_t element = ui::box(frame, {.id = "join sweep", .width = ui::fixed(page->size.x), .height = ui::fixed(page->size.y), .style = {.fill = ui::solid(page->theme.background)}});
    ui::render_buffer_t buffer = ui::element_render(frame, element);
    float32_t scale = ui::scale(frame);
    const shapes::join_t joins[4] = {shapes::join_t::miter, shapes::join_t::miter, shapes::join_t::round, shapes::join_t::bevel};
    const float32_t limits[4] = {0.0f, 20.0f, 0.0f, 0.0f};
    for (uint32_t row = 0; row < 4; row++)
    {
        for (uint32_t column = 0; column < 9; column++)
        {
            float32_t angle = (10.0f + 20.0f * (float32_t)column) * 3.14159265f / 180.0f;
            vector2_t vertex = {35.0f + 70.0f * (float32_t)column, 60.0f + 90.0f * (float32_t)row};
            const vector2_t pixels[3] = {{vertex.x - 26.0f, vertex.y}, vertex, {vertex.x - 26.0f * cosf(angle), vertex.y - 26.0f * sinf(angle)}};
            vector2_t points[3];
            for (uint32_t point = 0; point < 3; point++)
            {
                points[point] = {pixels[point].x / scale, pixels[point].y / scale};
            }
            ui::add_stroke(buffer, points, 3, {.width = ui::points(3.0f / scale), .join = joins[row], .miter_limit = limits[row], .paint = ui::solid(row % 2 ? theme.accent : theme.text)});
        }
    }
    for (uint32_t sliver = 0; sliver < 6; sliver++)
    {
        float32_t angle = (float32_t)sliver * 15.0f * 3.14159265f / 180.0f;
        vector2_t base = {20.0f + 100.0f * (float32_t)sliver, 440.0f};
        vector2_t along = {cosf(angle), -sinf(angle)};
        vector2_t across = {sinf(angle), cosf(angle)};
        const vector2_t pixels[3] = {base, {base.x + 70.0f * along.x, base.y + 70.0f * along.y}, {base.x + 2.0f * across.x, base.y + 2.0f * across.y}};
        vector2_t points[3];
        for (uint32_t point = 0; point < 3; point++)
        {
            points[point] = {pixels[point].x / scale, pixels[point].y / scale};
        }
        ui::add_convex(buffer, points, 3, ui::solid(theme.success));
    }
}

static void _declare_anchor_page(ui::builder_t frame, page_t *page)
{
    using namespace ui;
    const theme_t &tokens = page->theme;
    begin_box(frame, {.id = "anchor_page", .width = fixed(page->size.x), .height = fixed(page->size.y), .style = {.fill = solid(tokens.background)}});
    uint64_t stage = id(frame, "stage");
    begin_box(frame, {.id = "stage", .width = grow(), .height = grow()});
    _anchor_page_card(frame, page, "open", {40.0f, 40.0f}, 1.0f);
    _anchor_page_card(frame, page, "closing", {330.0f, 40.0f}, 0.5f);
    const char *const cards[2] = {"open", "closing"};
    for (uint32_t card = 0; card < 2; card++)
    {
        uint64_t card_id = child_id(stage, cards[card]);
        for (uint32_t row = 0; row < 4; row++)
        {
            anchor_mark_t *mark = &page->anchor_marks[card * 4 + row];
            *mark = {stage, card_id, child_id(child_id(card_id, "body"), "row", row + 1), 0, 5.0f, card == 1};
            box(frame, {.id = "mark", .key = card * 4 + row + 1, .position = position_t::absolute, .width = fixed(10.0f), .height = fixed(10.0f), .style = {.fill = solid(tokens.accent), .border = solid(tokens.background), .border_width = pixels(1.0f), .corner_radius = pill()}, .anchor = {_anchor_page_place, mark}});
        }
    }
    // a line between the open card's first mark and the closing card's last, and a dot half way along it
    page->anchor_marks[8] = {stage, child_id(stage, "mark", 1), 0, child_id(stage, "mark", 8), 4.0f, false};
    box(frame, {.id = "line", .position = position_t::absolute, .width = fixed(page->size.x), .height = fixed(page->size.y), .placed = {_anchor_page_line, page}});
    box(frame, {.id = "dot", .position = position_t::absolute, .width = fixed(8.0f), .height = fixed(8.0f), .style = {.fill = solid(tokens.text), .corner_radius = pill()}, .anchor = {_anchor_page_place, &page->anchor_marks[8]}});
    end_box(frame);
    end_box(frame);
}

// ---- the diagram pages -----------------------------------------------------
// The diagram view, four times. `diagram_page`: two views side by side over one graph - on the
// left the ground's lines with the overview in its corner, on the right its dots - and in them
// nodes holding a field and a number each, two of them selected, one drawn hovered under a forced
// state, one collapsed to its header, and a frame round two of them. `diagram_marquee_page`: a
// marquee staged from the ground across two nodes - the rectangle at a hairline in the selection's
// paint, and the two it touches selected. `diagram_move_page`: a node dragged by its header into
// the frame - the frame lit, the node where the pointer has it. `diagram_detail_page`: the graph
// zoomed out under the header's zoom - every node its header alone - with the minor lines gone and
// the major ones standing in.

static const char *const _DIAGRAM_PAGE_TITLES[6] = {"Noise", "Levels", "Blend", "Tint", "Output", "Inputs"};

static void _diagram_page_build(page_t *page)
{
    diagram::graph_free(&page->diagram);
    page->diagram = {page->allocator, nullptr};
    if (page->kind == page_kind_t::diagram_guides)
    {
        // a node shut to its header below a row of two: dragged up beside the row, its top lines up with the row's - one line,
        // in the gaps - and it keeps the row's gap, a mark in each gap at a height of its own
        const float64_t places[3][2] = {{40.0, 260.0}, {200.0, 40.0}, {470.0, 40.0}};
        for (uint32_t index = 0; index < 3; index++)
        {
            diagram::node_description_t node = {};
            node.x = places[index][0];
            node.y = places[index][1];
            node.width = 170.0f;
            node.height = 100.0f;
            diagram::add_node(&page->diagram, node);
            snprintf(page->diagram_texts[index], sizeof(page->diagram_texts[index]), "%s", "");
            page->diagram_values[index] = 0.25 * (float64_t)(index + 1);
        }
        diagram::set_collapsed(&page->diagram, diagram::node_t{1}, true);
        page->diagram_lines = {};
        page->diagram_lines.x = -30.0;
        page->diagram_lines.y = -10.0;
        page->diagram_lines.zoom = 0.8f;
        page->diagram_dots = page->diagram_lines;
        return;
    }
    const float64_t places[5][2] = {{20.0, 70.0}, {230.0, 20.0}, {230.0, 190.0}, {460.0, 90.0}, {460.0, 300.0}};
    for (uint32_t index = 0; index < 5; index++)
    {
        diagram::node_description_t node = {};
        node.x = places[index][0];
        node.y = places[index][1];
        node.width = 170.0f;
        node.height = 100.0f;
        diagram::add_node(&page->diagram, node);
        snprintf(page->diagram_texts[index], sizeof(page->diagram_texts[index]), "%s", index == 1 ? "gamma 2.2" : "");
        page->diagram_values[index] = 0.25 * (float64_t)(index + 1);
    }
    diagram::node_description_t frame = {};
    frame.x = 440.0;
    frame.y = 50.0;
    frame.width = 220.0f;
    frame.height = 380.0f;
    frame.is_frame = true;
    diagram::node_t made = diagram::add_node(&page->diagram, frame); // id 6
    const uint64_t members[2] = {4, 5};
    diagram::set_frame(&page->diagram, members, 2, made);
    diagram::node_t blend = {3};
    diagram::set_collapsed(&page->diagram, blend, true);
    if (page->kind == page_kind_t::diagram)
    {
        const uint64_t selected[2] = {1, 4};
        diagram::select(&page->diagram, selected, 2);
        diagram::set_active(&page->diagram, 4);
    }
    page->diagram_lines = {};
    page->diagram_dots = {};
    bool detail = page->kind == page_kind_t::diagram_detail;
    page->diagram_lines.x = detail ? -60.0 : -10.0;
    page->diagram_lines.y = detail ? -40.0 : -10.0;
    page->diagram_lines.zoom = page->kind == page_kind_t::diagram ? 0.48f : (detail ? 0.3f : 0.8f);
    page->diagram_dots = page->diagram_lines;
}

static void _diagram_page_view(ui::builder_t frame, page_t *page, ui::diagram_view_t *view, ui::diagram_ground_t ground, bool overview, float32_t width)
{
    using namespace ui;
    diagram_options_t options = {};
    options.ground = ground;
    options.overview = overview;
    options.interactions = DIAGRAM_INTERACTIVE;
    options.guides = page->kind == page_kind_t::diagram_guides;
    options.box = {.id = ground == diagram_ground_t::dots ? "dots" : "lines", .width = fixed(width), .height = grow()};
    begin_diagram(frame, view, &page->diagram, options);
    uint32_t count = 0;
    const uint64_t *seen = diagram_seen(*view, &count);
    for (uint32_t index = 0; index < count; index++)
    {
        diagram::node_t node = {seen[index]};
        bool hovered = page->kind == page_kind_t::diagram && node.id == 2;
        if (hovered)
        {
            push_forced_state(frame, control_state_t::hovered); // the one state a headless page has no pointer to reach
        }
        diagram_detail_t detail = begin_diagram_node(frame, view, node, {.title = _DIAGRAM_PAGE_TITLES[node.id - 1]});
        if (detail == diagram_detail_t::whole && node.id <= 5)
        {
            text_field(frame, "##words", page->diagram_texts[node.id - 1], sizeof(page->diagram_texts[0]), {.placeholder = "words", .width = 140.0f});
            number_field(frame, "Amount", &page->diagram_values[node.id - 1], {.minimum = 0.0, .maximum = 2.0, .step = 0.05, .width = 140.0f});
        }
        if (detail != diagram_detail_t::none)
        {
            end_diagram_node(frame, view);
        }
        if (hovered)
        {
            pop_forced_state(frame);
        }
    }
    end_diagram(frame, view);
}

static void _declare_diagram_page(ui::builder_t frame, page_t *page, uint32_t frame_index)
{
    using namespace ui;
    begin_box(frame, {.id = "diagram_page", .width = fixed(page->size.x), .height = fixed(page->size.y), .direction = direction_t::row, .gap = points(8.0f), .padding = edges(8.0f), .style = {.fill = solid(page->theme.background)}});
    if (page->kind == page_kind_t::diagram)
    {
        float32_t half = (page->size.x - 24.0f) * 0.5f;
        _diagram_page_view(frame, page, &page->diagram_lines, diagram_ground_t::lines, true, half);
        _diagram_page_view(frame, page, &page->diagram_dots, diagram_ground_t::dots, false, half);
    }
    else
    {
        _diagram_page_view(frame, page, &page->diagram_lines, diagram_ground_t::lines, false, page->size.x - 16.0f);
    }
    end_box(frame);
    // What the staging presses and travels to, from the view the frame laid out: a marquee from the
    // ground left of the first node across it and the second, a node by its header into the frame.
    if (frame_index >= 2)
    {
        float32_t to_pixels = ui::scale(frame);
        const ui::diagram_view_t &view = page->diagram_lines;
        if (page->kind == page_kind_t::diagram_marquee)
        {
            vector2_t from = diagram_to_screen(view, 5.0, 40.0);
            vector2_t to = diagram_to_screen(view, 300.0, 140.0);
            page->drag_from = _window_point(frame, {from.x * to_pixels, from.y * to_pixels});
            page->drop_at = _window_point(frame, {to.x * to_pixels, to.y * to_pixels});
        }
        else if (page->kind == page_kind_t::diagram_move)
        {
            vector2_t from = diagram_to_screen(view, 20.0 + 12.0, 70.0 + 8.0); // on the first node's header
            vector2_t to = diagram_to_screen(view, 480.0 + 12.0, 190.0 + 8.0);
            page->drag_from = _window_point(frame, {from.x * to_pixels, from.y * to_pixels});
            page->drop_at = _window_point(frame, {to.x * to_pixels, to.y * to_pixels});
        }
        else if (page->kind == page_kind_t::diagram_guides && !page->drop_at.x)
        {
            // by the sizes the view wrote back: 3 below the row's top and 2 inside its gap, each within the guides'
            // distance - so it lines up with the top and keeps the gap - aimed once, before the press moves anything
            diagram::node_description_t moving = {};
            diagram::node_description_t first = {};
            diagram::node_description_t second = {};
            diagram::describe(page->diagram, diagram::node_t{1}, &moving);
            diagram::describe(page->diagram, diagram::node_t{2}, &first);
            diagram::describe(page->diagram, diagram::node_t{3}, &second);
            float64_t gap = second.x - (first.x + (float64_t)first.width);
            float64_t to_x = first.x - gap + 2.0 - (float64_t)moving.width;
            float64_t to_y = first.y + 3.0;
            vector2_t from = diagram_to_screen(view, moving.x + 12.0, moving.y + 8.0); // on its header
            vector2_t to = diagram_to_screen(view, to_x + 12.0, to_y + 8.0);
            page->drag_from = _window_point(frame, {from.x * to_pixels, from.y * to_pixels});
            page->drop_at = _window_point(frame, {to.x * to_pixels, to.y * to_pixels});
        }
    }
}

// ---- the diagram's ports and wires -----------------------------------------
// `diagram_wires_page`: one graph across, on the left, and one down, on the right. Across: rows
// with a port beside each - a node's ports on its border and one node's inside it (Blueprint's) -
// spaced ports, `at` ports on a part turned a quarter and mirrored, a junction of three wires, a
// collapsed node whose two ports gather to one point a side and whose unconnected one is not drawn,
// two kinds in the app's table - one a dashed float, one a colored color - a wire run from one
// kind's paint to the other's, an arrow at every `to` end, the three shapes, a marker riding a
// wire, and the pointer staged at rest on the dashed wire: drawn stronger. Down: the same flow
// turned, ports on the top and the bottom by the flow. `diagram_gathered_page`: the across graph at
// its header's detail on the left - every node its header, its connected ports gathered and the
// wires straight between them - and on the right as it is with two nodes collapsed.
// `diagram_connect_page`: a connecting drag held from a float port over another node's float
// port: the port lit and the preview run to its centre, over the nodes.

constexpr uint64_t DIAGRAM_WIRES_NOISE = 1; // the across graph's nodes, by the order they are added in
constexpr uint64_t DIAGRAM_WIRES_LEVELS = 2;
constexpr uint64_t DIAGRAM_WIRES_MIX = 3;
constexpr uint64_t DIAGRAM_WIRES_PART = 4;
constexpr uint64_t DIAGRAM_WIRES_OUTPUT = 5;

static diagram::port_t _diagram_wires_port(diagram::graph_t *graph, uint64_t node, const char *name, diagram::side_t side, diagram::placement_t placement, diagram::direction_t direction, const char *kind,
                                           float32_t offset = 0.0f)
{
    diagram::port_description_t port = {};
    port.node = {node};
    port.name = name;
    port.side = side;
    port.placement = placement;
    port.direction = direction;
    port.kind = kind;
    port.offset = offset;
    return diagram::add_port(graph, port);
}

static void _diagram_wires_build(page_t *page)
{
    diagram::graph_free(&page->diagram);
    page->diagram = {page->allocator, nullptr};
    diagram::graph_free(&page->diagram_down);
    page->diagram_down = {page->allocator, nullptr};
    diagram::graph_t *graph = &page->diagram;
    const float64_t places[5][2] = {{20.0, 30.0}, {250.0, 10.0}, {520.0, 120.0}, {60.0, 270.0}, {520.0, 330.0}};
    for (uint32_t index = 0; index < 5; index++)
    {
        diagram::node_description_t node = {};
        node.x = places[index][0];
        node.y = places[index][1];
        node.width = 150.0f;
        node.height = 90.0f;
        diagram::add_node(graph, node);
    }
    diagram_wires_t &said = page->diagram_wires;
    said.value = _diagram_wires_port(graph, DIAGRAM_WIRES_NOISE, "value", diagram::side_t::right, diagram::placement_t::row, diagram::direction_t::out, "float");
    said.color = _diagram_wires_port(graph, DIAGRAM_WIRES_NOISE, "color", diagram::side_t::right, diagram::placement_t::row, diagram::direction_t::out, "color");
    said.levels_in = _diagram_wires_port(graph, DIAGRAM_WIRES_LEVELS, "in", diagram::side_t::left, diagram::placement_t::row, diagram::direction_t::in, "color");
    said.gamma = _diagram_wires_port(graph, DIAGRAM_WIRES_LEVELS, "gamma", diagram::side_t::left, diagram::placement_t::row, diagram::direction_t::in, "float");
    said.levels_out = _diagram_wires_port(graph, DIAGRAM_WIRES_LEVELS, "out", diagram::side_t::right, diagram::placement_t::row, diagram::direction_t::out, "color");
    said.mix_a = _diagram_wires_port(graph, DIAGRAM_WIRES_MIX, "a", diagram::side_t::left, diagram::placement_t::spaced, diagram::direction_t::in, "color");
    said.mix_b = _diagram_wires_port(graph, DIAGRAM_WIRES_MIX, "b", diagram::side_t::left, diagram::placement_t::spaced, diagram::direction_t::in, "color");
    said.amount = _diagram_wires_port(graph, DIAGRAM_WIRES_MIX, "amount", diagram::side_t::top, diagram::placement_t::spaced, diagram::direction_t::in, "float");
    said.mix_out = _diagram_wires_port(graph, DIAGRAM_WIRES_MIX, "out", diagram::side_t::right, diagram::placement_t::spaced, diagram::direction_t::out, "color");
    said.part_left = _diagram_wires_port(graph, DIAGRAM_WIRES_PART, "p1", diagram::side_t::left, diagram::placement_t::at, diagram::direction_t::both, nullptr, 20.0f);
    said.part_right = _diagram_wires_port(graph, DIAGRAM_WIRES_PART, "p2", diagram::side_t::right, diagram::placement_t::at, diagram::direction_t::both, nullptr, 20.0f);
    said.part_top = _diagram_wires_port(graph, DIAGRAM_WIRES_PART, "p3", diagram::side_t::top, diagram::placement_t::at, diagram::direction_t::both, nullptr, 30.0f);
    said.image = _diagram_wires_port(graph, DIAGRAM_WIRES_OUTPUT, "image", diagram::side_t::left, diagram::placement_t::spaced, diagram::direction_t::in, "color");
    said.mask = _diagram_wires_port(graph, DIAGRAM_WIRES_OUTPUT, "mask", diagram::side_t::left, diagram::placement_t::spaced, diagram::direction_t::in, "float");
    diagram::joint_description_t junction = {};
    junction.x = 430.0;
    junction.y = 250.0;
    diagram::joint_t joint = diagram::add_joint(graph, junction);
    said.color_wire = diagram::connect(graph, {said.color.id}, {said.levels_in.id}, diagram::shape_t::curve);
    said.gamma_wire = diagram::connect(graph, {said.value.id}, {said.gamma.id}, diagram::shape_t::curve);
    said.junction_wire = diagram::connect(graph, {said.levels_out.id}, {joint.id}, diagram::shape_t::orthogonal);
    diagram::connect(graph, {joint.id}, {said.mix_b.id}, diagram::shape_t::curve);
    diagram::connect(graph, {joint.id}, {said.image.id}, diagram::shape_t::straight);
    diagram::connect(graph, {said.part_right.id}, {said.mix_a.id}, diagram::shape_t::orthogonal);
    diagram::set_turn(graph, {DIAGRAM_WIRES_PART}, rotation_t::quarter, true);
    diagram::set_collapsed(graph, {DIAGRAM_WIRES_OUTPUT}, true);
    if (page->kind == page_kind_t::diagram_gathered)
    {
        diagram::set_collapsed(graph, {DIAGRAM_WIRES_LEVELS}, true);
    }
    // down: the flow turned, its automatic ports on the top and the bottom
    diagram::graph_t *down = &page->diagram_down;
    const float64_t down_places[3][2] = {{110.0, 10.0}, {20.0, 200.0}, {200.0, 200.0}};
    for (uint32_t index = 0; index < 3; index++)
    {
        diagram::node_description_t node = {};
        node.x = down_places[index][0];
        node.y = down_places[index][1];
        node.width = 120.0f;
        node.height = 70.0f;
        diagram::add_node(down, node);
    }
    diagram::port_t source = _diagram_wires_port(down, 1, "out", diagram::side_t::automatic, diagram::placement_t::spaced, diagram::direction_t::out, "color");
    diagram::port_t left_in = _diagram_wires_port(down, 2, "in", diagram::side_t::automatic, diagram::placement_t::spaced, diagram::direction_t::in, "color");
    diagram::port_t right_in = _diagram_wires_port(down, 3, "in", diagram::side_t::automatic, diagram::placement_t::spaced, diagram::direction_t::in, "float");
    diagram::connect(down, {source.id}, {left_in.id}, diagram::shape_t::orthogonal);
    diagram::connect(down, {source.id}, {right_in.id}, diagram::shape_t::curve);

    page->diagram_lines = {};
    page->diagram_dots = {};
    page->diagram_lines.x = page->kind == page_kind_t::diagram_gathered ? -40.0 : 0.0;
    page->diagram_lines.y = page->kind == page_kind_t::diagram_gathered ? -40.0 : 0.0;
    page->diagram_lines.zoom = page->kind == page_kind_t::diagram_gathered ? 0.32f : 0.62f;
    page->diagram_dots.x = 0.0;
    page->diagram_dots.y = 0.0;
    page->diagram_dots.zoom = page->kind == page_kind_t::diagram_gathered ? 0.62f : 0.8f;
}

static const char *const _DIAGRAM_WIRES_TITLES[5] = {"Noise", "Levels", "Mix", "Part", "Output"};

static void _diagram_wires_view(ui::builder_t frame, page_t *page, ui::diagram_view_t *view, diagram::graph_t *graph, diagram::flow_t flow, const char *id, float32_t width)
{
    using namespace ui;
    const diagram_kind_t kinds[2] = {
        {"color", solid(color_t{0.94f, 0.58f, 0.22f, 1.0f}), 2.5f, 0.0f, 0.0f},
        {"float", solid(color_t{0.42f, 0.62f, 0.96f, 1.0f}), 2.0f, 6.0f, 4.0f},
    };
    diagram_options_t options = {};
    options.flow = flow;
    options.interactions = DIAGRAM_INTERACTIVE;
    options.kinds = kinds;
    options.kind_count = 2;
    options.wire_run = true;
    options.arrow = true;
    options.box = {.id = id, .width = fixed(width), .height = grow()};
    begin_diagram(frame, view, graph, options);
    uint32_t count = 0;
    const uint64_t *seen = diagram_seen(*view, &count);
    bool across = graph == &page->diagram;
    for (uint32_t index = 0; index < count; index++)
    {
        diagram::node_t node = {seen[index]};
        const char *title = across ? _DIAGRAM_WIRES_TITLES[node.id - 1] : (node.id == 1 ? "Source" : "Sink");
        diagram_detail_t detail = begin_diagram_node(frame, view, node, {.title = title});
        if (detail == diagram_detail_t::whole)
        {
            list_t<diagram::port_t> ports = {};
            list_init(&ports, allocator_temporary());
            diagram::ports_of(*graph, node, &ports);
            uint32_t rows = 0;
            for (uint32_t port_at = 0; port_at < ports.length; port_at++)
            {
                diagram::port_description_t port = {};
                diagram::describe(*graph, ports.data[port_at], &port);
                if (port.placement != diagram::placement_t::row)
                {
                    continue;
                }
                bool right = port.side == diagram::side_t::right;
                bool inside = node.id == DIAGRAM_WIRES_LEVELS && across; // a port inside the border: the row leaves it its room, as Blueprint's rows do
                float32_t room = inside ? DIAGRAM_PORT_SIZE + 4.0f : 0.0f;
                begin_box(frame, {.id = "row",
                                  .key = port.id,
                                  .width = fixed(130.0f),
                                  .height = fixed(22.0f),
                                  .padding = {points(right ? 0.0f : room), {}, points(right ? room : 0.0f), {}},
                                  .direction = direction_t::row,
                                  .align_x = right ? alignment_t::end : alignment_t::start,
                                  .align_y = alignment_t::center});
                ui::text_muted(frame, port.name);
                end_box(frame);
                diagram_port(frame, view, ports.data[port_at], {.inside = inside});
                rows++;
            }
            if (!rows)
            {
                ui::text_muted(frame, across && node.id == DIAGRAM_WIRES_PART ? "turned, mirrored" : "ports spaced");
            }
        }
        if (detail != diagram_detail_t::none)
        {
            end_diagram_node(frame, view);
        }
    }
    if (across)
    {
        // a probe's label riding the color wire, at the interface's size
        begin_diagram_marker(frame, view,
                             {.box = {.id = "probe", .width = fit(), .height = fit(), .padding = edges(6.0f, 2.0f), .style = {.fill = solid(theme(frame).background_raised), .border = solid(theme(frame).accent), .border_width = pixels(1.0f), .corner_radius = pill()}},
                              .wire = page->diagram_wires.junction_wire,
                              .along = 70.0,
                              .align_x = alignment_t::center,
                              .align_y = alignment_t::center,
                              .upright = true});
        ui::text(frame, "0.42 V");
        end_diagram_marker(frame, view);
    }
    end_diagram(frame, view);
}

static void _declare_diagram_wires_page(ui::builder_t frame, page_t *page, uint32_t frame_index)
{
    using namespace ui;
    begin_box(frame, {.id = "diagram_wires_page", .width = fixed(page->size.x), .height = fixed(page->size.y), .direction = direction_t::row, .gap = points(8.0f), .padding = edges(8.0f), .style = {.fill = solid(page->theme.background)}});
    float32_t wide = page->kind == page_kind_t::diagram_wires ? (page->size.x - 24.0f) * 0.64f : (page->size.x - 24.0f) * 0.5f;
    if (page->kind == page_kind_t::diagram_connect)
    {
        wide = page->size.x - 16.0f; // one view: one pointer, over the view it began in
    }
    _diagram_wires_view(frame, page, &page->diagram_lines, &page->diagram, diagram::flow_t::across, "across", wide);
    if (page->kind == page_kind_t::diagram_wires)
    {
        _diagram_wires_view(frame, page, &page->diagram_dots, &page->diagram_down, diagram::flow_t::down, "down", page->size.x - 24.0f - wide);
    }
    else if (page->kind == page_kind_t::diagram_gathered)
    {
        _diagram_wires_view(frame, page, &page->diagram_dots, &page->diagram, diagram::flow_t::across, "expanded", page->size.x - 24.0f - wide);
    }
    end_box(frame);
    // What the staging rests on and drags between, from the frame the view laid out: a point on
    // the dashed wire, and two float ports - from the noise's value over the mix's amount.
    if (frame_index >= 2)
    {
        float32_t to_pixels = ui::scale(frame);
        const diagram_view_t &view = page->diagram_lines;
        if (page->kind == page_kind_t::diagram_wires)
        {
            float64_t x = 0.0;
            float64_t y = 0.0;
            if (diagram_wire_point(frame, view, page->diagram_wires.gamma_wire, 40.0, &x, &y)) // clear of the node its port stands inside
            {
                vector2_t at = diagram_to_screen(view, x, y);
                page->drop_at = _window_point(frame, {at.x * to_pixels, at.y * to_pixels});
            }
        }
        else if (page->kind == page_kind_t::diagram_connect)
        {
            diagram::port_place_t from = {};
            diagram::port_place_t to = {};
            if (diagram::place(page->diagram, page->diagram_wires.value, diagram::flow_t::across, &from) && diagram::place(page->diagram, page->diagram_wires.amount, diagram::flow_t::across, &to))
            {
                vector2_t start = diagram_to_screen(view, from.x, from.y);
                vector2_t end = diagram_to_screen(view, to.x, to.y);
                page->drag_from = _window_point(frame, {start.x * to_pixels, start.y * to_pixels});
                page->drop_at = _window_point(frame, {end.x * to_pixels, end.y * to_pixels});
            }
        }
    }
}

// ---- the looks ---------------------------------------------------------------
// **A look is a style file**: a theme's named styles and nothing else, each page's own in
// tests/ui/assets, loaded into the page's context as it is made - over a graph that says only what an
// app says: its kinds' colors, widths and marks, its nodes' accents, its symbols and their labels.
// `diagram_substance_page`: a material graph - a noise, a gradient map and a blend into an output, each
// header a kind's color, the ports on the border in theirs, curves, a frame round the noise and the
// blend selected. `diagram_blueprint_page`: an event, a branch and a print with two pure nodes feeding
// the branch's condition - every pin inside its border as its kind's figure, hollow where it holds no
// wire, filled where it holds one; each header a wash of its kind. `diagram_schematic_page`: an LED in
// all eight of its turns and mirrors, each with its label beside it, upright; a resistor with two and an
// op-amp, wired orthogonally and routed, the op-amp's output parting at a dot; beside it the op-amp
// close in at a zoom of 4 - 1120 pixels across at a scale of 2, past one atlas entry, so drawn in tiles.
// `diagram_light_page`: the wires page's graph with no look, under the light preset - the flat look
// follows the theme picker.

static const char *const DIAGRAM_LOOK_FILES[3] = {"diagram_substance.pdoc", "diagram_blueprint.pdoc", "diagram_schematic.pdoc"};

// The set as its generated header hands it, kept: the view and a kind's mark read it inside the frame.
static const shapes::figure_set_t &_diagram_look_symbols()
{
    static const shapes::figure_set_t set = diagram_symbols_icons::set();
    return set;
}

static uint32_t _diagram_look_icon(const char *name)
{
    uint32_t index = 0;
    ui::icon_index(_diagram_look_symbols(), name, &index);
    return index;
}

static diagram::node_t _diagram_look_node(diagram::graph_t *graph, float64_t x, float64_t y, float32_t width, float32_t height)
{
    diagram::node_description_t node = {};
    node.x = x;
    node.y = y;
    node.width = width;
    node.height = height;
    return diagram::add_node(graph, node);
}

static const char *const _DIAGRAM_SUBSTANCE_TITLES[5] = {"Perlin Noise", "Gradient Map", "Blend", "Output", "Height"};
static const char *const _DIAGRAM_BLUEPRINT_TITLES[5] = {"Event BeginPlay", "Branch", "Print String", "Get Health", "Greater"};
static const char *const _DIAGRAM_SCHEMATIC_WORDS[11] = {"D1", "D2", "D3", "D4", "D5", "D6", "D7", "D8", "R1", "U1", "R2"};

static void _diagram_looks_build(page_t *page)
{
    diagram::graph_free(&page->diagram);
    page->diagram = {page->allocator, nullptr};
    diagram::graph_t *graph = &page->diagram;
    page->diagram_lines = {};
    page->diagram_dots = {};
    if (page->kind == page_kind_t::diagram_substance)
    {
        const float64_t places[4][2] = {{30.0, 50.0}, {270.0, 30.0}, {270.0, 250.0}, {500.0, 140.0}};
        for (uint32_t index = 0; index < 4; index++)
        {
            _diagram_look_node(graph, places[index][0], places[index][1], 130.0f, 120.0f);
        }
        diagram::node_description_t frame = {};
        frame.x = 10.0;
        frame.y = 10.0;
        frame.width = 180.0f;
        frame.height = 190.0f;
        frame.is_frame = true;
        diagram::node_t height = diagram::add_node(graph, frame); // 5
        const uint64_t members[1] = {1};
        diagram::set_frame(graph, members, 1, height);
        diagram::port_t noise = _diagram_wires_port(graph, 1, "out", diagram::side_t::right, diagram::placement_t::spaced, diagram::direction_t::out, "grayscale");
        diagram::port_t map_in = _diagram_wires_port(graph, 2, "in", diagram::side_t::left, diagram::placement_t::spaced, diagram::direction_t::in, "grayscale");
        diagram::port_t map_out = _diagram_wires_port(graph, 2, "out", diagram::side_t::right, diagram::placement_t::spaced, diagram::direction_t::out, "color");
        diagram::port_t foreground = _diagram_wires_port(graph, 3, "foreground", diagram::side_t::left, diagram::placement_t::spaced, diagram::direction_t::in, "color");
        _diagram_wires_port(graph, 3, "background", diagram::side_t::left, diagram::placement_t::spaced, diagram::direction_t::in, "color");
        diagram::port_t mask = _diagram_wires_port(graph, 3, "mask", diagram::side_t::left, diagram::placement_t::spaced, diagram::direction_t::in, "grayscale");
        diagram::port_t blend = _diagram_wires_port(graph, 3, "out", diagram::side_t::right, diagram::placement_t::spaced, diagram::direction_t::out, "color");
        diagram::port_t base = _diagram_wires_port(graph, 4, "base color", diagram::side_t::left, diagram::placement_t::spaced, diagram::direction_t::in, "color");
        _diagram_wires_port(graph, 4, "height", diagram::side_t::left, diagram::placement_t::spaced, diagram::direction_t::in, "grayscale");
        diagram::connect(graph, {noise.id}, {map_in.id}, diagram::shape_t::curve);
        diagram::connect(graph, {map_out.id}, {foreground.id}, diagram::shape_t::curve);
        diagram::connect(graph, {noise.id}, {mask.id}, diagram::shape_t::curve);
        diagram::connect(graph, {blend.id}, {base.id}, diagram::shape_t::curve);
        const uint64_t selected[1] = {3};
        diagram::select(graph, selected, 1);
        page->diagram_lines.x = -10.0;
        page->diagram_lines.y = -10.0;
        page->diagram_lines.zoom = 0.9f;
    }
    else if (page->kind == page_kind_t::diagram_blueprint)
    {
        const float64_t places[5][2] = {{20.0, 40.0}, {290.0, 40.0}, {560.0, 30.0}, {20.0, 250.0}, {290.0, 250.0}};
        for (uint32_t index = 0; index < 5; index++)
        {
            _diagram_look_node(graph, places[index][0], places[index][1], 170.0f, 100.0f);
        }
        diagram::port_t then = _diagram_wires_port(graph, 1, "then", diagram::side_t::right, diagram::placement_t::row, diagram::direction_t::out, "exec");
        diagram::port_t branch = _diagram_wires_port(graph, 2, "exec", diagram::side_t::left, diagram::placement_t::row, diagram::direction_t::in, "exec");
        diagram::port_t condition = _diagram_wires_port(graph, 2, "Condition", diagram::side_t::left, diagram::placement_t::row, diagram::direction_t::in, "bool");
        diagram::port_t yes = _diagram_wires_port(graph, 2, "True", diagram::side_t::right, diagram::placement_t::row, diagram::direction_t::out, "exec");
        _diagram_wires_port(graph, 2, "False", diagram::side_t::right, diagram::placement_t::row, diagram::direction_t::out, "exec");
        diagram::port_t print = _diagram_wires_port(graph, 3, "exec", diagram::side_t::left, diagram::placement_t::row, diagram::direction_t::in, "exec");
        _diagram_wires_port(graph, 3, "In String", diagram::side_t::left, diagram::placement_t::row, diagram::direction_t::in, "string");
        _diagram_wires_port(graph, 3, "then", diagram::side_t::right, diagram::placement_t::row, diagram::direction_t::out, "exec");
        diagram::port_t health = _diagram_wires_port(graph, 4, "Health", diagram::side_t::right, diagram::placement_t::row, diagram::direction_t::out, "float");
        diagram::port_t a = _diagram_wires_port(graph, 5, "A", diagram::side_t::left, diagram::placement_t::row, diagram::direction_t::in, "float");
        _diagram_wires_port(graph, 5, "B", diagram::side_t::left, diagram::placement_t::row, diagram::direction_t::in, "float");
        diagram::port_t result = _diagram_wires_port(graph, 5, "Result", diagram::side_t::right, diagram::placement_t::row, diagram::direction_t::out, "bool");
        diagram::connect(graph, {then.id}, {branch.id}, diagram::shape_t::curve);
        diagram::connect(graph, {yes.id}, {print.id}, diagram::shape_t::curve);
        diagram::connect(graph, {health.id}, {a.id}, diagram::shape_t::curve);
        diagram::connect(graph, {result.id}, {condition.id}, diagram::shape_t::curve);
        page->diagram_lines.x = -10.0;
        page->diagram_lines.y = -10.0;
        page->diagram_lines.zoom = 0.8f;
    }
    else if (page->kind == page_kind_t::diagram_schematic)
    {
        // every node first - one id space holds nodes, ports and wires, and a node's id is its place
        // here: the LED in its eight orientations, two rows of four with every corner on the grid of
        // 10 (1 to 8), then R1, U1 and R2 (9, 10, 11)
        for (uint32_t index = 0; index < 8; index++)
        {
            diagram::node_t led = _diagram_look_node(graph, 30.0 + 130.0 * (float64_t)(index % 4), 40.0 + 130.0 * (float64_t)(index / 4), 60.0f, 30.0f);
            diagram::set_turn(graph, led, (rotation_t)(index & 3u), index >= 4);
        }
        diagram::node_t r1 = _diagram_look_node(graph, 40.0, 340.0, 60.0f, 20.0f);
        diagram::node_t u1 = _diagram_look_node(graph, 190.0, 300.0, 140.0f, 80.0f);
        diagram::node_t r2 = _diagram_look_node(graph, 430.0, 380.0, 60.0f, 20.0f);
        for (uint64_t led = 1; led <= 8; led++)
        {
            _diagram_wires_port(graph, led, "a", diagram::side_t::left, diagram::placement_t::at, diagram::direction_t::both, nullptr, 20.0f);
            _diagram_wires_port(graph, led, "k", diagram::side_t::right, diagram::placement_t::at, diagram::direction_t::both, nullptr, 20.0f);
        }
        diagram::port_t r1_out = _diagram_wires_port(graph, r1.id, "2", diagram::side_t::right, diagram::placement_t::at, diagram::direction_t::both, nullptr, 10.0f);
        _diagram_wires_port(graph, r1.id, "1", diagram::side_t::left, diagram::placement_t::at, diagram::direction_t::both, nullptr, 10.0f);
        diagram::port_t minus = _diagram_wires_port(graph, u1.id, "-", diagram::side_t::left, diagram::placement_t::at, diagram::direction_t::both, nullptr, 20.0f);
        _diagram_wires_port(graph, u1.id, "+", diagram::side_t::left, diagram::placement_t::at, diagram::direction_t::both, nullptr, 60.0f);
        diagram::port_t out = _diagram_wires_port(graph, u1.id, "out", diagram::side_t::right, diagram::placement_t::at, diagram::direction_t::both, nullptr, 40.0f);
        diagram::port_t r2_in = _diagram_wires_port(graph, r2.id, "1", diagram::side_t::left, diagram::placement_t::at, diagram::direction_t::both, nullptr, 10.0f);
        _diagram_wires_port(graph, r2.id, "2", diagram::side_t::right, diagram::placement_t::at, diagram::direction_t::both, nullptr, 10.0f);
        list_t<diagram::port_t> ports = {};
        list_init(&ports, allocator_temporary());
        diagram::ports_of(*graph, diagram::node_t{8}, &ports); // the eighth LED, turned three quarters and mirrored
        diagram::connect(graph, {r1_out.id}, {minus.id}, diagram::shape_t::orthogonal);
        diagram::connect(graph, {out.id}, {r2_in.id}, diagram::shape_t::orthogonal);
        if (ports.length)
        {
            diagram::connect(graph, {out.id}, {ports.data[0].id}, diagram::shape_t::orthogonal); // one net with the wire to R2: a dot where they part
        }
        page->diagram_lines.x = 0.0;
        page->diagram_lines.y = 0.0;
        page->diagram_lines.zoom = 1.0f;
        // the op-amp's apex and output close in, where at a scale of 2 its mask - 1120 x 640 pixels - is
        // cut into two tiles, the seam 1021 pixels in, at x 317.6. Its body is no taller than it needs to
        // be: a zoom that moves keeps the old size's tiles in the atlas for the frame it moves in, beside
        // the new size's (the atlas's room), and the two sizes of a part much
        // larger pass the eight pages the atlas has
        page->diagram_dots.x = 262.0;
        page->diagram_dots.y = 290.0;
        page->diagram_dots.zoom = 4.0f;
    }
}

static void _diagram_looks_view(ui::builder_t frame, page_t *page, ui::diagram_view_t *view, const char *id, float32_t width)
{
    using namespace ui;
    const shapes::figure_set_t &symbols = _diagram_look_symbols();
    diagram_kind_t kinds[4] = {};
    uint32_t kind_count = 0;
    diagram_options_t options = {};
    options.interactions = DIAGRAM_INTERACTIVE;
    options.box = {.id = id, .width = fixed(width), .height = grow()};
    const paint_t *accents = nullptr;
    paint_t accent[5] = {};
    if (page->kind == page_kind_t::diagram_substance)
    {
        kinds[kind_count++] = {"grayscale", solid({0.77f, 0.77f, 0.77f, 1.0f}), 2.0f};
        kinds[kind_count++] = {"color", solid({0.90f, 0.70f, 0.31f, 1.0f}), 2.5f};
        accent[0] = solid({0.49f, 0.36f, 0.75f, 1.0f});
        accent[1] = solid({0.18f, 0.62f, 0.56f, 1.0f});
        accent[2] = solid({0.78f, 0.45f, 0.17f, 1.0f});
        accent[3] = solid({0.31f, 0.42f, 0.56f, 1.0f});
        accents = accent;
    }
    else if (page->kind == page_kind_t::diagram_blueprint)
    {
        const color_t colors[4] = {{1.0f, 1.0f, 1.0f, 1.0f}, {0.78f, 0.16f, 0.16f, 1.0f}, {0.49f, 0.83f, 0.13f, 1.0f}, {0.90f, 0.29f, 0.73f, 1.0f}};
        const char *const names[4] = {"exec", "bool", "float", "string"};
        for (uint32_t index = 0; index < 4; index++)
        {
            kinds[kind_count] = {names[index], solid(colors[index]), index == 0 ? 3.0f : 2.0f};
            kinds[kind_count].figures = &symbols;
            kinds[kind_count].icon = _diagram_look_icon(index == 0 ? "exec_open" : "pin_open");
            kinds[kind_count].icon_wired = _diagram_look_icon(index == 0 ? "exec_wired" : "pin_wired");
            kind_count++;
        }
        const color_t washes[5] = {{0.75f, 0.12f, 0.12f, 1.0f}, {0.42f, 0.45f, 0.50f, 1.0f}, {0.16f, 0.42f, 0.78f, 1.0f}, {0.30f, 0.62f, 0.20f, 1.0f}, {0.30f, 0.62f, 0.20f, 1.0f}};
        for (uint32_t index = 0; index < 5; index++)
        {
            color_t faded = washes[index];
            faded.a = 0.18f;
            accent[index] = gradient(washes[index], faded, {0.0f, 0.5f}, {1.0f, 0.5f});
        }
        accents = accent;
        options.major = 8;
    }
    else
    {
        options.ground = diagram_ground_t::dots;
        options.grid = 10.0f;
        options.overlaps.wires = true;
        options.dots = true;
        options.wire_shape = diagram::shape_t::orthogonal;
    }
    options.kinds = kinds;
    options.kind_count = kind_count;
    begin_diagram(frame, view, &page->diagram, options);
    uint32_t count = 0;
    const uint64_t *seen = diagram_seen(*view, &count);
    for (uint32_t index = 0; index < count; index++)
    {
        diagram::node_t node = {seen[index]};
        diagram_node_options_t said = {};
        if (page->kind == page_kind_t::diagram_schematic)
        {
            said.figures = &symbols;
            said.icon = _diagram_look_icon(node.id <= 8 ? "led" : (node.id == 10 ? "opamp" : "resistor"));
        }
        else
        {
            said.title = page->kind == page_kind_t::diagram_substance ? _DIAGRAM_SUBSTANCE_TITLES[node.id - 1] : _DIAGRAM_BLUEPRINT_TITLES[node.id - 1];
            said.accent = accents && node.id <= 5 ? accents[node.id - 1] : paint_t{};
        }
        diagram_detail_t detail = begin_diagram_node(frame, view, node, said);
        if (detail == diagram_detail_t::whole && page->kind == page_kind_t::diagram_substance)
        {
            // a thumbnail of what the node makes
            const color_t from[4] = {{0.05f, 0.05f, 0.05f, 1.0f}, {0.12f, 0.20f, 0.55f, 1.0f}, {0.85f, 0.45f, 0.15f, 1.0f}, {0.30f, 0.30f, 0.30f, 1.0f}};
            const color_t to[4] = {{0.95f, 0.95f, 0.95f, 1.0f}, {0.98f, 0.72f, 0.25f, 1.0f}, {0.10f, 0.08f, 0.06f, 1.0f}, {0.85f, 0.80f, 0.70f, 1.0f}};
            uint32_t at = (uint32_t)(node.id - 1) % 4;
            box(frame, {.width = fixed(96.0f), .height = fixed(72.0f), .style = {.fill = gradient(from[at], to[at], {0.0f, 0.0f}, {1.0f, 1.0f}), .corner_radius = corners(2.0f)}});
        }
        else if (detail == diagram_detail_t::whole && page->kind == page_kind_t::diagram_blueprint)
        {
            // each pin's row, its pin inside the border beside its name
            list_t<diagram::port_t> ports = {};
            list_init(&ports, allocator_temporary());
            diagram::ports_of(page->diagram, node, &ports);
            for (uint32_t port_at = 0; port_at < ports.length; port_at++)
            {
                diagram::port_description_t port = {};
                diagram::describe(page->diagram, ports.data[port_at], &port);
                bool right = port.side == diagram::side_t::right;
                float32_t room = DIAGRAM_PORT_SIZE + 4.0f;
                begin_box(frame, {.id = "row",
                                  .key = port.id,
                                  .width = fixed(150.0f),
                                  .height = fixed(22.0f),
                                  .padding = {points(right ? 0.0f : room), {}, points(right ? room : 0.0f), {}},
                                  .direction = direction_t::row,
                                  .align_x = right ? alignment_t::end : alignment_t::start,
                                  .align_y = alignment_t::center});
                bool flow = port.kind && strcmp(port.kind, "exec") == 0 && (strcmp(port.name, "exec") == 0 || strcmp(port.name, "then") == 0); // an exec pin in or out: its arrow alone
                if (!flow)
                {
                    ui::text(frame, port.name);
                }
                end_box(frame);
                diagram_port(frame, view, ports.data[port_at], {.inside = true});
            }
        }
        if (detail != diagram_detail_t::none)
        {
            if (page->kind == page_kind_t::diagram_schematic)
            {
                bool resistor = node.id == 9 || node.id == 11;
                diagram_label(frame, view, _DIAGRAM_SCHEMATIC_WORDS[node.id - 1], {.side = diagram::side_t::top, .offset = node.id == 10 ? 70.0f : 30.0f, .gap = 3.0f});
                if (resistor)
                {
                    diagram_label(frame, view, node.id == 9 ? "10k" : "4k7", {.side = diagram::side_t::bottom, .offset = 30.0f, .gap = 3.0f});
                }
            }
            end_diagram_node(frame, view);
        }
    }
    end_diagram(frame, view);
}

// ---- the shaped nodes --------------------------------------------------------
// `diagram_flowchart_page`: every outline as a shaped node on the flat look, each sized round its words -
// a process held to a width wrapping into two lines - with a parallelogram turned a quarter and another
// mirrored, a document mirrored and another turned; the decision accented and selected, its selection
// stroked along its outline; orthogonal wires routed with hops, an arrow at each `to` end, their ports on
// the outlines: a decision's ways out at its vertices, data's way in on its slant.

static const char *const DIAGRAM_FLOWCHART_TITLES[14] = {"Start", "Read the cart", "In stock?", "Take the payment from the card", "Back order", "Count tries", "Invoice",
                                                         "Orders", "Ship it", "A", "Data", "Mirrored", "Notes", "Turned"};
static const diagram::outline_t DIAGRAM_FLOWCHART_OUTLINES[14] = {
    diagram::outline_t::pill,
    diagram::outline_t::parallelogram,
    diagram::outline_t::diamond,
    diagram::outline_t::rectangle,
    diagram::outline_t::subroutine,
    diagram::outline_t::hexagon,
    diagram::outline_t::document,
    diagram::outline_t::cylinder,
    diagram::outline_t::rounded,
    diagram::outline_t::ellipse,
    diagram::outline_t::parallelogram,
    diagram::outline_t::parallelogram,
    diagram::outline_t::document,
    diagram::outline_t::document,
};

static diagram::port_t _diagram_flowchart_port(diagram::graph_t *graph, uint64_t node, const char *name, diagram::side_t side, diagram::direction_t direction)
{
    diagram::port_description_t port = {};
    port.node = diagram::node_t{node};
    port.name = name;
    port.side = side;
    port.placement = diagram::placement_t::spaced;
    port.direction = direction;
    return diagram::add_port(graph, port);
}

static void _diagram_flowchart_build(page_t *page)
{
    diagram::graph_free(&page->diagram);
    page->diagram = {page->allocator, nullptr};
    diagram::graph_t *graph = &page->diagram;
    // every node first, its id its place in the tables: three rows, the last the turned and mirrored ones
    const float64_t places[14][2] = {{20, 30}, {190, 30}, {400, 20}, {640, 30}, {640, 150}, {20, 220}, {190, 220}, {400, 220}, {640, 260}, {800, 260}, {20, 380}, {190, 400}, {400, 390}, {600, 380}};
    for (uint32_t index = 0; index < 14; index++)
    {
        diagram::node_description_t node = {};
        node.x = places[index][0];
        node.y = places[index][1];
        node.width = 100.0f;
        node.height = 50.0f;
        node.outline = DIAGRAM_FLOWCHART_OUTLINES[index];
        node.turn = index == 10 || index == 13 ? rotation_t::quarter : rotation_t::none;
        node.mirror = index == 11 || index == 12;
        diagram::add_node(graph, node);
    }
    diagram::port_t start = _diagram_flowchart_port(graph, 1, "out", diagram::side_t::right, diagram::direction_t::out);
    diagram::port_t read_in = _diagram_flowchart_port(graph, 2, "in", diagram::side_t::left, diagram::direction_t::in);
    diagram::port_t read_out = _diagram_flowchart_port(graph, 2, "out", diagram::side_t::right, diagram::direction_t::out);
    diagram::port_t asked = _diagram_flowchart_port(graph, 3, "in", diagram::side_t::left, diagram::direction_t::in);
    diagram::port_t yes = _diagram_flowchart_port(graph, 3, "yes", diagram::side_t::right, diagram::direction_t::out);
    diagram::port_t no = _diagram_flowchart_port(graph, 3, "no", diagram::side_t::bottom, diagram::direction_t::out);
    diagram::port_t pay = _diagram_flowchart_port(graph, 4, "in", diagram::side_t::left, diagram::direction_t::in);
    diagram::port_t order = _diagram_flowchart_port(graph, 5, "in", diagram::side_t::left, diagram::direction_t::in);
    diagram::port_t stored = _diagram_flowchart_port(graph, 8, "in", diagram::side_t::top, diagram::direction_t::in);
    diagram::port_t counted = _diagram_flowchart_port(graph, 6, "out", diagram::side_t::right, diagram::direction_t::out);
    diagram::port_t invoice = _diagram_flowchart_port(graph, 7, "in", diagram::side_t::left, diagram::direction_t::in);
    diagram::connect(graph, diagram::endpoint(start), diagram::endpoint(read_in), diagram::shape_t::orthogonal);
    diagram::connect(graph, diagram::endpoint(read_out), diagram::endpoint(asked), diagram::shape_t::orthogonal);
    diagram::connect(graph, diagram::endpoint(yes), diagram::endpoint(pay), diagram::shape_t::orthogonal);
    diagram::connect(graph, diagram::endpoint(no), diagram::endpoint(stored), diagram::shape_t::orthogonal);
    diagram::connect(graph, diagram::endpoint(no), diagram::endpoint(order), diagram::shape_t::orthogonal);
    diagram::connect(graph, diagram::endpoint(counted), diagram::endpoint(invoice), diagram::shape_t::orthogonal);
    const uint64_t selected[1] = {3};
    diagram::select(graph, selected, 1);
    page->diagram_lines.x = 0.0;
    page->diagram_lines.y = 0.0;
    page->diagram_lines.zoom = 1.0f;
}

static void _declare_diagram_flowchart_page(ui::builder_t frame, page_t *page)
{
    using namespace ui;
    begin_box(frame, {.id = "diagram_flowchart_page", .width = fixed(page->size.x), .height = fixed(page->size.y), .padding = edges(8.0f), .style = {.fill = solid(theme(frame).background)}});
    diagram_options_t options = {};
    options.interactions = DIAGRAM_INTERACTIVE;
    options.wire_shape = diagram::shape_t::orthogonal;
    options.arrow = true;
    options.overlaps.wires = true;
    options.hops = true;
    options.dots = true;
    options.box = {.id = "flowchart", .width = grow(), .height = grow()};
    begin_diagram(frame, &page->diagram_lines, &page->diagram, options);
    uint32_t count = 0;
    const uint64_t *seen = diagram_seen(page->diagram_lines, &count);
    for (uint32_t index = 0; index < count; index++)
    {
        diagram::node_t node = {seen[index]};
        if (node.id < 1 || node.id > 14)
        {
            continue;
        }
        diagram_node_options_t said = {.title = DIAGRAM_FLOWCHART_TITLES[node.id - 1]};
        if (node.id == 3)
        {
            said.accent = solid({0.96f, 0.74f, 0.26f, 1.0f}); // a decision's amber, the app's word
        }
        if (node.id == 1)
        {
            said.accent = solid({0.30f, 0.62f, 0.42f, 1.0f}); // a terminator's green
        }
        if (node.id == 4)
        {
            said.width = 130.0f; // held: its words wrap
        }
        if (begin_diagram_node(frame, &page->diagram_lines, node, said) != diagram_detail_t::none)
        {
            end_diagram_node(frame, &page->diagram_lines);
        }
    }
    end_diagram(frame, &page->diagram_lines);
    end_box(frame);
}

static void _declare_diagram_looks_page(ui::builder_t frame, page_t *page)
{
    using namespace ui;
    begin_box(frame, {.id = "diagram_looks_page", .width = fixed(page->size.x), .height = fixed(page->size.y), .direction = direction_t::row, .gap = points(8.0f), .padding = edges(8.0f), .style = {.fill = solid(theme(frame).background)}});
    if (page->kind == page_kind_t::diagram_light)
    {
        _diagram_wires_view(frame, page, &page->diagram_lines, &page->diagram, diagram::flow_t::across, "across", page->size.x - 16.0f);
    }
    else if (page->kind == page_kind_t::diagram_schematic)
    {
        float32_t wide = 600.0f;
        _diagram_looks_view(frame, page, &page->diagram_lines, "schematic", wide);
        _diagram_looks_view(frame, page, &page->diagram_dots, "close", page->size.x - 24.0f - wide);
    }
    else
    {
        _diagram_looks_view(frame, page, &page->diagram_lines, "graph", page->size.x - 16.0f);
    }
    end_box(frame);
}

// ---- the routed wires ------------------------------------------------------
// `diagram_routed_page`: one view with the router on and its marks drawn. Source's two outputs wired
// to Sink's two inputs with Filter in their way: routed round it, and spread apart where the two nets
// run in one channel; a third wire from Source's first output to Probe, sharing its lead with the
// first and parting from it at a dot; a wire up from Clock to Gate between Filter and Sink, crossing
// the wires that run across - which hop it; and Gate's output to Sink through a joint, one net of two
// connectors.

static void _diagram_routed_build(page_t *page)
{
    diagram::graph_free(&page->diagram);
    page->diagram = {page->allocator, nullptr};
    diagram::graph_t *graph = &page->diagram;
    const float64_t places[6][2] = {{20.0, 150.0}, {250.0, 140.0}, {560.0, 150.0}, {560.0, 380.0}, {410.0, 430.0}, {410.0, -20.0}}; // Source, Filter, Sink, Probe, Clock, Gate
    for (uint32_t index = 0; index < 6; index++)
    {
        diagram::node_description_t node = {};
        node.x = places[index][0];
        node.y = places[index][1];
        node.width = 120.0f;
        node.height = 70.0f;
        diagram::add_node(graph, node);
    }
    diagram::port_t first = _diagram_wires_port(graph, 1, "o1", diagram::side_t::right, diagram::placement_t::at, diagram::direction_t::out, nullptr, 40.0f);
    diagram::port_t second = _diagram_wires_port(graph, 1, "o2", diagram::side_t::right, diagram::placement_t::at, diagram::direction_t::out, nullptr, 60.0f);
    diagram::port_t in_first = _diagram_wires_port(graph, 3, "i1", diagram::side_t::left, diagram::placement_t::at, diagram::direction_t::in, nullptr, 40.0f);
    diagram::port_t in_second = _diagram_wires_port(graph, 3, "i2", diagram::side_t::left, diagram::placement_t::at, diagram::direction_t::in, nullptr, 60.0f);
    diagram::port_t in_top = _diagram_wires_port(graph, 3, "i3", diagram::side_t::top, diagram::placement_t::at, diagram::direction_t::in, nullptr, 60.0f);
    diagram::port_t probe = _diagram_wires_port(graph, 4, "in", diagram::side_t::left, diagram::placement_t::at, diagram::direction_t::in, nullptr, 40.0f);
    diagram::port_t clock = _diagram_wires_port(graph, 5, "out", diagram::side_t::top, diagram::placement_t::at, diagram::direction_t::out, nullptr, 40.0f);
    diagram::port_t gate_in = _diagram_wires_port(graph, 6, "in", diagram::side_t::bottom, diagram::placement_t::at, diagram::direction_t::in, nullptr, 40.0f);
    diagram::port_t gate_out = _diagram_wires_port(graph, 6, "out", diagram::side_t::right, diagram::placement_t::at, diagram::direction_t::out, nullptr, 40.0f);
    diagram::connect(graph, {first.id}, {in_first.id}, diagram::shape_t::orthogonal);
    diagram::connect(graph, {second.id}, {in_second.id}, diagram::shape_t::orthogonal);
    diagram::connect(graph, {first.id}, {probe.id}, diagram::shape_t::orthogonal);
    diagram::connect(graph, {clock.id}, {gate_in.id}, diagram::shape_t::orthogonal);
    diagram::joint_description_t at = {};
    at.x = 680.0;
    at.y = 60.0;
    diagram::joint_t joint = diagram::add_joint(graph, at);
    diagram::connect(graph, {gate_out.id}, {joint.id}, diagram::shape_t::orthogonal);
    diagram::connect(graph, {joint.id}, {in_top.id}, diagram::shape_t::orthogonal);
    page->diagram_lines = {};
    page->diagram_lines.x = -10.0;
    page->diagram_lines.y = -40.0;
    page->diagram_lines.zoom = 0.7f;
}

static const char *const _DIAGRAM_ROUTED_TITLES[6] = {"Source", "Filter", "Sink", "Probe", "Clock", "Gate"};

static void _declare_diagram_routed_page(ui::builder_t frame, page_t *page)
{
    using namespace ui;
    begin_box(frame, {.id = "diagram_routed_page", .width = fixed(page->size.x), .height = fixed(page->size.y), .padding = edges(8.0f), .style = {.fill = solid(page->theme.background)}});
    diagram_options_t options = {};
    options.interactions = DIAGRAM_INTERACTIVE;
    options.overlaps.wires = true;
    options.hops = true;
    options.dots = true;
    options.arrow = true;
    options.box = {.id = "routed", .width = grow(), .height = grow()};
    begin_diagram(frame, &page->diagram_lines, &page->diagram, options);
    uint32_t count = 0;
    const uint64_t *seen = diagram_seen(page->diagram_lines, &count);
    for (uint32_t index = 0; index < count; index++)
    {
        diagram::node_t node = {seen[index]};
        diagram_detail_t detail = begin_diagram_node(frame, &page->diagram_lines, node, {.title = _DIAGRAM_ROUTED_TITLES[node.id - 1]});
        if (detail == diagram_detail_t::whole)
        {
            box(frame, {.width = fixed(90.0f), .height = fixed(24.0f)});
        }
        if (detail != diagram_detail_t::none)
        {
            end_diagram_node(frame, &page->diagram_lines);
        }
    }
    end_diagram(frame, &page->diagram_lines);
    end_box(frame);
}

// ---- the runs the person drew ------------------------------------------------
// `diagram_runs_page`: Source's output drawn to Sink's input by hand - a run up and over through four bends, its
// bends drawn as nothing but its wires - with a junction split onto its last piece down and a straight wire from there
// to a loose end, an open square; and Clock's output routed up to Gate's input across the run's top piece, which hops
// it: the run takes the router's hop as a route does.

static void _diagram_runs_build(page_t *page)
{
    diagram::graph_free(&page->diagram);
    page->diagram = {page->allocator, nullptr};
    diagram::graph_t *graph = &page->diagram;
    const float64_t places[4][2] = {{20.0, 150.0}, {560.0, 150.0}, {300.0, 420.0}, {300.0, -60.0}}; // Source, Sink, Clock, Gate
    for (uint32_t index = 0; index < 4; index++)
    {
        diagram::node_description_t node = {};
        node.x = places[index][0];
        node.y = places[index][1];
        node.width = 120.0f;
        node.height = 70.0f;
        diagram::add_node(graph, node);
    }
    diagram::port_t out = _diagram_wires_port(graph, 1, "out", diagram::side_t::right, diagram::placement_t::at, diagram::direction_t::out, nullptr, 40.0f);
    diagram::port_t in = _diagram_wires_port(graph, 2, "in", diagram::side_t::left, diagram::placement_t::at, diagram::direction_t::in, nullptr, 40.0f);
    diagram::port_t clock = _diagram_wires_port(graph, 3, "out", diagram::side_t::top, diagram::placement_t::at, diagram::direction_t::out, nullptr, 60.0f);
    diagram::port_t gate = _diagram_wires_port(graph, 4, "in", diagram::side_t::bottom, diagram::placement_t::at, diagram::direction_t::in, nullptr, 60.0f);
    diagram::wire_t drawn = diagram::connect(graph, {out.id}, {in.id}, diagram::shape_t::straight);
    const diagram::route_point_t corners[4] = {{220.0, 190.0}, {220.0, 110.0}, {480.0, 110.0}, {480.0, 190.0}};
    diagram::own(graph, drawn, corners, 4);
    // the junction on its last piece down, and a straight wire from it to a loose end
    list_t<diagram::wire_t> pieces = {};
    list_init(&pieces, page->allocator);
    diagram::run_t run = {};
    diagram::run_of(*graph, drawn, &pieces, &run);
    diagram::joint_t junction = diagram::split(graph, pieces.data[3], 480.0, 150.0);
    diagram::joint_description_t loose = {};
    loose.x = 520.0;
    loose.y = 50.0;
    diagram::joint_t end = diagram::add_joint(graph, loose);
    diagram::joint_description_t bend = {};
    bend.x = 520.0;
    bend.y = 150.0;
    diagram::joint_t corner = diagram::add_joint(graph, bend);
    diagram::connect(graph, {junction.id}, {corner.id}, diagram::shape_t::straight);
    diagram::connect(graph, {corner.id}, {end.id}, diagram::shape_t::straight);
    list_free(&pieces);
    diagram::connect(graph, {clock.id}, {gate.id}, diagram::shape_t::orthogonal);
    page->diagram_lines = {};
    page->diagram_lines.x = -10.0;
    page->diagram_lines.y = -80.0;
    page->diagram_lines.zoom = 0.7f;
}

static const char *const _DIAGRAM_RUNS_TITLES[4] = {"Source", "Sink", "Clock", "Gate"};

// ---- a wire's own look, and flow -------------------------------------------
// `diagram_flow_page`, the ui tests' motion at 0, so every flow is drawn at its phase at time 0: still, its first mark at
// its from end, its way shown. Two wires of a kind painted blue - one in its kind's look, one the app paints red at 4 with
// chevrons over it - three wires of no kind: beads in the look's paint mixed to the text, green chevrons run back from
// their `to` end, orange dashes selected (the selection's paint under them, the dashes in their own); a purple run of three
// pieces through two bends, its beads lining up round them; and Clock routed up to Gate across the run, which hops it in
// the run's purple.

static const char *const _DIAGRAM_FLOW_TITLES[6] = {"In", "Out", "Source", "Sink", "Clock", "Gate"};

static bool _diagram_flow_page_look(void *user_data, diagram::wire_t wire, ui::diagram_wire_look_t *out)
{
    const page_t *page = (const page_t *)user_data;
    for (uint32_t index = 0; index < 6; index++)
    {
        if (page->diagram_flow_wires[index] == wire.id)
        {
            *out = page->diagram_flow_looks[index];
            if (page->resting)
            {
                out->flow.speed = 0.0f; // stopped by run B, which named the flows by design: the rest comes to rest
            }
            return true;
        }
    }
    return false;
}

static void _diagram_flow_build(page_t *page)
{
    using namespace ui;
    diagram::graph_free(&page->diagram);
    page->diagram = {page->allocator, nullptr};
    diagram::graph_t *graph = &page->diagram;
    const float64_t places[6][2] = {{20.0, 20.0}, {440.0, 20.0}, {20.0, 110.0}, {440.0, 110.0}, {330.0, 560.0}, {330.0, 320.0}};
    for (uint32_t index = 0; index < 6; index++)
    {
        diagram::node_description_t node = {};
        node.x = places[index][0];
        node.y = places[index][1];
        node.width = 120.0f;
        node.height = 70.0f;
        diagram::add_node(graph, node);
    }
    diagram::port_t outs[2] = {_diagram_wires_port(graph, 1, "out", diagram::side_t::right, diagram::placement_t::at, diagram::direction_t::out, "painted", 35.0f),
                               _diagram_wires_port(graph, 3, "out", diagram::side_t::right, diagram::placement_t::at, diagram::direction_t::out, "painted", 35.0f)};
    diagram::port_t ins[2] = {_diagram_wires_port(graph, 2, "in", diagram::side_t::left, diagram::placement_t::at, diagram::direction_t::in, "painted", 35.0f),
                              _diagram_wires_port(graph, 4, "in", diagram::side_t::left, diagram::placement_t::at, diagram::direction_t::in, "painted", 35.0f)};
    diagram::port_t clock = _diagram_wires_port(graph, 5, "out", diagram::side_t::top, diagram::placement_t::at, diagram::direction_t::out, nullptr, 60.0f);
    diagram::port_t gate = _diagram_wires_port(graph, 6, "in", diagram::side_t::bottom, diagram::placement_t::at, diagram::direction_t::in, nullptr, 60.0f);
    diagram::connect(graph, {outs[0].id}, {ins[0].id}, diagram::shape_t::straight);
    diagram::wire_t red = diagram::connect(graph, {outs[1].id}, {ins[1].id}, diagram::shape_t::straight);
    uint64_t lines[3] = {};
    for (uint32_t index = 0; index < 3; index++)
    {
        diagram::joint_description_t from = {};
        from.x = 20.0;
        from.y = 220.0 + 35.0 * (float64_t)index;
        diagram::joint_description_t to = from;
        to.x = 560.0;
        diagram::joint_t first = diagram::add_joint(graph, from);
        diagram::joint_t last = diagram::add_joint(graph, to);
        lines[index] = diagram::connect(graph, {first.id}, {last.id}, diagram::shape_t::straight).id;
    }
    diagram::joint_description_t run_from = {};
    run_from.x = 20.0;
    run_from.y = 450.0;
    diagram::joint_description_t run_to = {};
    run_to.x = 560.0;
    run_to.y = 510.0;
    diagram::joint_t start = diagram::add_joint(graph, run_from);
    diagram::joint_t end = diagram::add_joint(graph, run_to);
    diagram::wire_t run = diagram::connect(graph, {start.id}, {end.id}, diagram::shape_t::straight);
    const diagram::route_point_t corners[2] = {{250.0, 450.0}, {250.0, 510.0}}; // pieces of 230, 60 and 310: none a whole number of periods
    diagram::own(graph, run, corners, 2);
    diagram::connect(graph, {clock.id}, {gate.id}, diagram::shape_t::orthogonal);
    diagram::select(graph, &lines[2], 1);
    const color_t purple = {0.6f, 0.3f, 0.85f, 1.0f};
    // 6 units a second: a step of a quarter pixel outlasts a frame at both scales, so run A compares frames between steps
    const diagram_wire_look_t looks[6] = {
        {.paint = solid({0.9f, 0.15f, 0.15f, 1.0f}), .width = 4.0f, .flow = {.speed = 6.0f, .pattern = diagram_pattern_t::arrows}},
        {.flow = {.speed = 6.0f, .pattern = diagram_pattern_t::dots}},
        {.paint = solid({0.15f, 0.75f, 0.3f, 1.0f}), .flow = {.speed = -6.0f, .pattern = diagram_pattern_t::arrows}},
        {.paint = solid({0.95f, 0.55f, 0.1f, 1.0f}), .flow = {.speed = 6.0f, .pattern = diagram_pattern_t::dashes}},
        {.paint = solid(purple), .flow = {.speed = 6.0f, .pattern = diagram_pattern_t::dots}},
        {},
    };
    const uint64_t wires[6] = {red.id, lines[0], lines[1], lines[2], run.id, 0};
    memcpy(page->diagram_flow_wires, wires, sizeof(wires));
    memcpy(page->diagram_flow_looks, looks, sizeof(looks));
    page->diagram_lines = {};
    page->diagram_lines.x = -10.0;
    page->diagram_lines.y = -10.0;
    page->diagram_lines.zoom = 0.85f;
}

static void _declare_diagram_flow_page(ui::builder_t frame, page_t *page)
{
    using namespace ui;
    begin_box(frame, {.id = "diagram_flow_page", .width = fixed(page->size.x), .height = fixed(page->size.y), .padding = edges(8.0f), .style = {.fill = solid(page->theme.background)}});
    const diagram_kind_t kinds[1] = {{"painted", solid({0.2f, 0.45f, 0.95f, 1.0f}), 3.0f}};
    diagram_options_t options = {};
    options.interactions = DIAGRAM_INTERACTIVE;
    options.kinds = kinds;
    options.kind_count = 1;
    options.wire_look = _diagram_flow_page_look;
    options.user_data = page;
    options.overlaps.wires = true;
    options.hops = true;
    options.box = {.id = "flow", .width = grow(), .height = grow()};
    // an animation by design, which run B names by this call's line - the flows ask their frames through it - and stops
    source_t flow = here();
    begin_diagram(frame, &page->diagram_lines, &page->diagram, options, flow);
    page->flow_source = flow;
    page->animates = true;
    uint32_t count = 0;
    const uint64_t *seen = diagram_seen(page->diagram_lines, &count);
    for (uint32_t index = 0; index < count; index++)
    {
        diagram::node_t node = {seen[index]};
        diagram_detail_t detail = begin_diagram_node(frame, &page->diagram_lines, node, {.title = _DIAGRAM_FLOW_TITLES[node.id - 1]});
        if (detail == diagram_detail_t::whole)
        {
            box(frame, {.width = fixed(90.0f), .height = fixed(24.0f)});
        }
        if (detail != diagram_detail_t::none)
        {
            end_diagram_node(frame, &page->diagram_lines);
        }
    }
    end_diagram(frame, &page->diagram_lines);
    end_box(frame);
}

static void _declare_diagram_runs_page(ui::builder_t frame, page_t *page)
{
    using namespace ui;
    begin_box(frame, {.id = "diagram_runs_page", .width = fixed(page->size.x), .height = fixed(page->size.y), .padding = edges(8.0f), .style = {.fill = solid(page->theme.background)}});
    diagram_options_t options = {};
    options.interactions = DIAGRAM_INTERACTIVE;
    options.overlaps.wires = true;
    options.hops = true;
    options.dots = true;
    options.box = {.id = "runs", .width = grow(), .height = grow()};
    begin_diagram(frame, &page->diagram_lines, &page->diagram, options);
    uint32_t count = 0;
    const uint64_t *seen = diagram_seen(page->diagram_lines, &count);
    for (uint32_t index = 0; index < count; index++)
    {
        diagram::node_t node = {seen[index]};
        diagram_detail_t detail = begin_diagram_node(frame, &page->diagram_lines, node, {.title = _DIAGRAM_RUNS_TITLES[node.id - 1]});
        if (detail == diagram_detail_t::whole)
        {
            box(frame, {.width = fixed(90.0f), .height = fixed(24.0f)});
        }
        if (detail != diagram_detail_t::none)
        {
            end_diagram_node(frame, &page->diagram_lines);
        }
    }
    end_diagram(frame, &page->diagram_lines);
    end_box(frame);
}

// ---- the separation --------------------------------------------------------
// `diagram_separated_page`: one view with `overlaps.nodes` on, and a move held inside a frame - the
// first member dragged by its header level with the second, 70 across into it, so the second gives way
// across, past the frame's right edge. The preview: the second outlined where letting go would put it,
// the margin right of the one held, and the frame outlined grown right round it - each a hairline in
// `diagram.separation` over the nodes. A node at the top level beside the frame, which nothing moves.
// `diagram_joined_page`: the same graph, and that node dragged from the top level wholly into the
// frame, over the second member - the frame lit, as a move that would join it is, and the preview
// planned with the membership the release would leave: the member outlined where it would give way
// inside the frame, and the frame outlined grown round them, where a plan over the graph as it stands
// would have pushed the frame away from the node as a block.

static const char *const _DIAGRAM_SEPARATED_TITLES[4] = {"Group", "Moved", "Pushed", "Beside"};

static void _diagram_separated_build(page_t *page)
{
    diagram::graph_free(&page->diagram);
    page->diagram = {page->allocator, nullptr};
    diagram::graph_t *graph = &page->diagram;
    diagram::node_description_t frame = {};
    frame.x = 220.0;
    frame.y = 40.0;
    frame.width = 400.0f;
    frame.height = 300.0f;
    frame.is_frame = true;
    diagram::node_t group = diagram::add_node(graph, frame); // id 1
    const float64_t places[3][2] = {{250.0, 110.0}, {470.0, 110.0}, {20.0, 140.0}};
    for (uint32_t index = 0; index < 3; index++)
    {
        diagram::node_description_t node = {};
        node.x = places[index][0];
        node.y = places[index][1];
        node.width = 120.0f;
        node.height = 70.0f;
        diagram::add_node(graph, node); // ids 2, 3, 4
    }
    const uint64_t members[2] = {2, 3};
    diagram::set_frame(graph, members, 2, group);
    page->diagram_lines = {};
    page->diagram_lines.x = -10.0;
    page->diagram_lines.y = -10.0;
    page->diagram_lines.zoom = 0.8f;
}

static void _declare_diagram_separated_page(ui::builder_t frame, page_t *page, uint32_t frame_index)
{
    using namespace ui;
    begin_box(frame, {.id = "diagram_separated_page", .width = fixed(page->size.x), .height = fixed(page->size.y), .padding = edges(8.0f), .style = {.fill = solid(page->theme.background)}});
    diagram_options_t options = {};
    options.interactions = DIAGRAM_INTERACTIVE;
    options.overlaps.nodes = true;
    options.box = {.id = "separated", .width = grow(), .height = grow()};
    begin_diagram(frame, &page->diagram_lines, &page->diagram, options);
    uint32_t count = 0;
    const uint64_t *seen = diagram_seen(page->diagram_lines, &count);
    for (uint32_t index = 0; index < count; index++)
    {
        diagram::node_t node = {seen[index]};
        diagram_detail_t detail = begin_diagram_node(frame, &page->diagram_lines, node, {.title = _DIAGRAM_SEPARATED_TITLES[node.id - 1]});
        if (detail == diagram_detail_t::whole)
        {
            box(frame, {.width = fixed(90.0f), .height = fixed(24.0f)});
        }
        if (detail != diagram_detail_t::none)
        {
            end_diagram_node(frame, &page->diagram_lines);
        }
    }
    end_diagram(frame, &page->diagram_lines);
    end_box(frame);
    // the first member's header pressed and travelled level with the second, 70 across into it - or,
    // joining, the node beside the frame travelled wholly into it over the second member
    if (frame_index >= 2)
    {
        float32_t to_pixels = ui::scale(frame);
        const ui::diagram_view_t &view = page->diagram_lines;
        bool joined = page->kind == page_kind_t::diagram_joined;
        vector2_t from = joined ? diagram_to_screen(view, 20.0 + 12.0, 140.0 + 8.0) : diagram_to_screen(view, 250.0 + 12.0, 110.0 + 8.0);
        vector2_t to = joined ? diagram_to_screen(view, 450.0 + 12.0, 140.0 + 8.0) : diagram_to_screen(view, 400.0 + 12.0, 110.0 + 8.0);
        page->drag_from = _window_point(frame, {from.x * to_pixels, from.y * to_pixels});
        page->drop_at = _window_point(frame, {to.x * to_pixels, to.y * to_pixels});
    }
}

// ---- the tile pages --------------------------------------------------------
// The tile view, three times over one declaration - one pointer carries one gesture, so the
// marquee and the drag are each a picture of their own, as the fields' drags were.
//
// `tile_page`: fourteen tiles, six across. Pictures of three shapes - square, wide and tall, the
// tall one the wide one's own source under a quarter turn - each **fitted into its square with its
// aspect kept**, which is `image_size` and `rectangle_fit` and the thing to look at; icons where
// there is no picture; a badge on a folder; a dimmed tile; names of one line, of two, and of more
// than two cut with an ellipsis on the second; the detail's line under each. Three are selected
// and the cursor's tile wears its outline, under a forced `focused` - a headless page has no
// keyboard to drive with - and one tile's name is a field holding the page's real keyboard.
// `tile_marquee_page`: a marquee staged from the gap before the second column down into the third
// tile of the second row - the rectangle at a hairline in the selection's paint, and the four
// tiles it crosses selected.
// `tile_drag_page`: the three selected tiles dragged from one of them and held over a folder: the
// three drawn dimmed, the folder lit by the core's highlight, and the image saying three.

static const char *const _TILE_PAGE_FORMAT = "application/x-test-tiles"; // the ids dragged, a uint64_t each

struct tile_page_asset_t
{
    uint64_t id;
    const char *label;
    const char *detail;
    uint32_t shape; // 0 = an icon; 1 = a square picture, 2 = a wide one, 3 = a tall one
    const char *glyph;
    const char *badge;
    bool dimmed;
    bool folder; // takes a drop
};
static const tile_page_asset_t _TILE_PAGE_ASSETS[] = {
    {1, "textures", "Folder", 0, "folder", "12", false, true},
    {2, "brick.png", "Texture", 1, nullptr, nullptr, false, false},
    {3, "moss_wall_albedo_2k.png", "Texture", 2, nullptr, nullptr, false, false},
    {4, "banner.png", "Texture", 3, nullptr, nullptr, false, false},
    {5, "sounds", "Folder", 0, "folder", nullptr, false, true},
    {6, "impact.wav", "Sound", 0, "player-play", nullptr, false, false},
    {7, ".cache", "Folder", 0, "folder", nullptr, true, true},
    {8, "noise.png", "Texture", 1, nullptr, nullptr, false, false},
    {9, "a name of several words that runs on to a third line", "Text", 0, "file", nullptr, false, false},
    {10, "readme.md", "Text", 0, "file", nullptr, false, false},
    {11, "sky panorama.png", "Texture", 2, nullptr, "new", false, false},
    {12, "notes.txt", "Text", 0, "file", nullptr, false, false},
    {13, "icon.png", "Texture", 3, nullptr, nullptr, true, false},
    {14, "scene.pdoc", "Document", 0, "file", nullptr, false, false},
};
static const uint64_t _TILE_PAGE_IDS[] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14};

static void _tile_page_tile(void *user_data, uint32_t index, uint64_t id, ui::tile_t *out)
{
    const page_t *page = (const page_t *)user_data;
    const tile_page_asset_t &asset = _TILE_PAGE_ASSETS[index];
    PYCO_UNUSED(id);
    out->label = asset.label;
    out->detail = asset.detail;
    out->badge = asset.badge;
    out->dimmed = asset.dimmed;
    out->no_drop = !asset.folder;
    if (asset.shape == 1)
    {
        out->picture = page->picture;
    }
    else if (asset.shape >= 2)
    {
        out->picture = page->atlas;
        out->picture.rotation = asset.shape == 3 ? rotation_t::quarter : rotation_t::none;
    }
    else
    {
        out->figures = &ui::builtin_icons();
        ui::icon_index(ui::builtin_icons(), asset.glyph, &out->icon);
    }
}

static const char *_tile_page_label(void *user_data, uint32_t index, uint64_t id)
{
    PYCO_UNUSED(user_data);
    PYCO_UNUSED(id);
    return _TILE_PAGE_ASSETS[index].label;
}

static bool _tile_page_provide(void *user_data, const uint64_t *ids, uint32_t count, const char *mime_type, allocator_t *allocator, void **data, size_t *size)
{
    PYCO_UNUSED(user_data);
    PYCO_UNUSED(mime_type);
    *size = sizeof(uint64_t) * (size_t)count;
    *data = allocate(allocator, *size, alignof(uint64_t));
    memcpy(*data, ids, *size);
    return true;
}

static void _declare_tile_page(ui::builder_t frame, page_t *page, uint32_t frame_index)
{
    static const char *const formats[] = {_TILE_PAGE_FORMAT};
    static const ui::drop_target_t takes = {formats, 1, application::DROP_COPY | application::DROP_MOVE};
    const ui::theme_t &theme = page->theme;
    ui::begin_box(frame, {.width = ui::grow(), .height = ui::grow(), .padding = ui::edges(12.0f), .style = {.fill = ui::solid(theme.background)}});
    if (frame_index == 0 && page->kind == page_kind_t::tiles)
    {
        ui::tile_view_rename(&page->tiles, 10, "readme.md"); // a name being edited, holding the keyboard
    }
    ui::tile_view_options_t options = {};
    options.tile = _tile_page_tile;
    options.label = _tile_page_label;
    options.user_data = page;
    options.tile_size = 64.0f;
    options.details = true;
    options.multiple_selection = true;
    options.marquee = true;
    options.drag_formats = formats;
    options.drag_format_count = 1;
    options.drag_provide = _tile_page_provide;
    options.drag_operations = application::DROP_COPY | application::DROP_MOVE;
    options.drop_target = &takes;
    // The cursor's outline is the keyboard's, and a headless page has none to drive with: a
    // forced `focused` is how a picture shows the tile the arrows would move from.
    bool forced = page->kind != page_kind_t::tiles_marquee;
    if (forced)
    {
        ui::push_forced_state(frame, ui::control_state_t::focused);
    }
    ui::tile_view(frame, &page->tiles, _TILE_PAGE_IDS, PYCO_COUNT_OF(_TILE_PAGE_IDS), options);
    if (forced)
    {
        ui::pop_forced_state(frame);
    }
    ui::end_box(frame);

    // What each picture stages, from the rectangles the last solve gave.
    rectangle_t second = ui::element_result(frame, ui::tile_view_id(frame, page->tiles, 2)).rectangle;
    rectangle_t first = ui::element_result(frame, ui::tile_view_id(frame, page->tiles, 1)).rectangle;
    if (page->kind == page_kind_t::tiles_marquee && second.width > 0.0f)
    {
        rectangle_t ninth = ui::element_result(frame, ui::tile_view_id(frame, page->tiles, 9)).rectangle;
        page->drag_from = _window_point(frame, {(first.x + first.width + second.x) * 0.5f, second.y + second.height * 0.25f}); // the gap before the second column
        page->drop_at = _drag_page_point(frame, ninth, 0.6f, 0.35f);
    }
    else if (page->kind == page_kind_t::tiles_drag && second.width > 0.0f)
    {
        page->drag_from = _drag_page_point(frame, ui::element_result(frame, ui::tile_view_id(frame, page->tiles, 3)).rectangle, 0.5f, 0.3f); // one of the three selected
        page->drop_at = _drag_page_point(frame, ui::element_result(frame, ui::tile_view_id(frame, page->tiles, 5)).rectangle, 0.35f, 0.3f);  // a folder
    }
}

// ---- the game pages -------------------------------------------------------
// The family's two pictures, and between them they carry the half of it no headless case reaches.
//
// `game_page` is **the same screen twice**: the left column skinned from
// `tests/ui/assets/game.pdoc` and the right one drawn from the flat defaults, with the skin
// cleared between the two halves - which is legitimate and is the point, since a named style
// table is read at declaration and swapping a skin from code is what a skin is for.
// Every control is there in its five states through `push_forced_state`, because a skin says
// only what changed and a state it says nothing about has to come out as the base merged, not as
// nothing. A list holds the cursor on the row the runner focuses - the one part of the family
// with a picture the skin owns that no state can force - and a dialog is open over it with the
// bar under it mid-pulse at a pinned clock.
//
// `game_scale_page` is the stage-0 measurement kept as a picture: the same sliced panel, button
// and bar at scale 1, 1.5 and 2, three goldens per backend. What to look at is the **seams** -
// a nine-slice's corners must land on whole pixels at every scale, which is what `_snap_corner`
// and the rounded-down pixel scale are for - and the **lip**, since the button beside it is
// forced `active` and its label must sit exactly two points lower than the one at rest whatever
// the scale is.

static const char *const GAME_STATE_LABELS[5] = {"Rest", "Hover", "Press", "Focus", "Off"};

// The skin, as an app would write it: one `set_style` per name, every image a sprite out of the
// registered sheet. A state the skin says nothing about is the base merged - which is why the
// button's hovered and active faces set **only a tint**: `merge_paint` goes one level down
// between two image paints, so the region, the insets and the fits come from `normal` and the
// variant says the one thing that differs.
static void _game_skin(ui::context_t context, bool on)
{
    using namespace ui;
    static const char *const NAMES[22] = {"game.panel", "game.panel.inset", "game.button", "game.toggle", "game.toggle.checked",
                                          "game.slider.track", "game.slider.fill", "game.slider.handle",
                                          "game.progress.track", "game.progress.fill", "game.progress.ghost",
                                          "game.list.row", "game.list.cursor", "game.tab", "game.tab.selected", "game.dialog",
                                          "game.button.primary", "game.tooltip", "game.banner", "game.slot", "game.slot.count", "game.hand"};
    if (!on)
    {
        for (uint32_t index = 0; index < PYCO_COUNT_OF(NAMES); index++)
        {
            set_style(context, NAMES[index], {});
        }
        set_style(context, "game.text", {});
        set_style(context, "game.text.title", {});
        return;
    }
    named_style_t one = {};
    one.normal.fill = sprite_paint(context, "game/panel_brown");
    // A skin says its text look **once**, on the container: the scope carries it down, so every
    // label inside a panel is the skin's color without a single control naming it. That is what
    // `style_t`'s inherited fields are for, and it is why `game.text` is a style and not a token.
    one.normal.text = solid({0.26f, 0.17f, 0.09f, 1.0f});
    set_style(context, "game.panel", one);
    one = {};
    one.normal.fill = sprite_paint(context, "game/panel_brown_dark");
    set_style(context, "game.panel.inset", one);

    // The one control whose states are a tint: the adventure pack ships no hover or pressed art,
    // which is exactly the case the field-by-field paint merge exists for.
    paint_t tint = {};
    tint.kind = paint_kind_t::image;
    one = {};
    one.normal.fill = sprite_paint(context, "game/button_brown");
    one.normal.text = solid({0.26f, 0.17f, 0.09f, 1.0f}); // a face carries its own label color, so a button reads the same in a brown panel and on a blue dialog
    tint.color = {1.0f, 1.0f, 1.0f, 1.0f};
    one.hovered.fill = tint;
    tint.color = {0.82f, 0.82f, 0.82f, 1.0f};
    one.active.fill = tint;
    tint.color = {1.0f, 0.95f, 0.72f, 1.0f};
    one.focused.fill = tint;
    tint.color = {1.0f, 1.0f, 1.0f, 0.45f};
    one.disabled.fill = tint;
    set_style(context, "game.button", one);
    // The primary variant is the same face in a warmer tint: a name a skin leaves unset falls
    // through to the flat default, which on a skinned sheet reads as a control somebody forgot.
    one.normal.fill = sprite_paint(context, "game/button_brown");
    tint.color = {1.0f, 0.82f, 0.45f, 1.0f};
    one.normal.fill = merge_paint(one.normal.fill, tint);
    one.normal.text = solid({0.22f, 0.13f, 0.05f, 1.0f});
    set_style(context, "game.button.primary", one);

    one = {};
    one.normal.fill = sprite_paint(context, "game/checkbox_brown_empty");
    set_style(context, "game.toggle", one);
    one = {};
    one.normal.fill = sprite_paint(context, "game/checkbox_brown_checked");
    set_style(context, "game.toggle.checked", one);

    // **The bar art is a vertical capsule and these bars are horizontal**, so the source is turned
    // a quarter before it is sampled: a nine-slice can only stretch an edge that is uniform along
    // the stretched axis, and unturned the arc at each end *is* the stretched edge.
    // The same sprite unrotated is a vertical bar, which is why the sheet carries no rotation.
    one = {};
    one.normal.fill = sprite_paint(context, "game/progress_blue_border");
    one.normal.fill.rotation = rotation_t::quarter;
    set_style(context, "game.slider.track", one);
    set_style(context, "game.progress.track", one);
    one = {};
    one.normal.fill = sprite_paint(context, "game/progress_blue");
    one.normal.fill.rotation = rotation_t::quarter;
    set_style(context, "game.slider.fill", one);
    set_style(context, "game.progress.fill", one);
    one = {};
    one.normal.fill = sprite_paint(context, "game/progress_red");
    one.normal.fill.rotation = rotation_t::quarter;
    set_style(context, "game.progress.ghost", one);
    one = {};
    one.normal.fill = sprite_paint(context, "game/checkbox_brown_empty");
    set_style(context, "game.slider.handle", one);

    one = {};
    one.normal.fill = sprite_paint(context, "game/button_grey");
    tint = {};
    tint.kind = paint_kind_t::image;
    tint.color = {1.0f, 0.95f, 0.72f, 1.0f};
    one.focused.fill = sprite_paint(context, "game/button_brown");
    one.hovered.fill = tint;
    set_style(context, "game.list.row", one);
    one = {};
    one.normal.fill = sprite_paint(context, "game/minimap_arrow_b");
    set_style(context, "game.list.cursor", one);

    one = {};
    one.normal.fill = sprite_paint(context, "game/button_grey");
    set_style(context, "game.tab", one);
    one = {};
    one.normal.fill = sprite_paint(context, "game/button_brown");
    set_style(context, "game.tab.selected", one);

    one = {};
    one.normal.fill = sprite_paint(context, "game/banner_hanging");
    one.normal.text = solid({1.0f, 0.96f, 0.90f, 1.0f});
    set_style(context, "game.banner", one);

    // A slot: the inset's art, and its states a tint over it, as the button's
    // are - the art as drawn where the pointer or a drag it takes is over it, darker where it is
    // held or its thing is in the hand, gold under the cursor. Its count stands on a chip of
    // the skin's own - dark, with light digits - said once and worn by the hand's count too.
    // And the hand: a plate behind what is carried, which the flat default does not have.
    tint = {};
    tint.kind = paint_kind_t::image;
    one = {};
    tint.color = {0.80f, 0.80f, 0.80f, 1.0f};
    one.normal.fill = merge_paint(sprite_paint(context, "game/panel_brown_dark"), tint); // at rest a shade under the art, so that lit is the art as drawn: a tint can only darken
    one.normal.text = solid({1.0f, 0.96f, 0.90f, 1.0f});
    tint.color = {1.0f, 1.0f, 1.0f, 1.0f};
    one.hovered.fill = tint;
    tint.color = {0.55f, 0.55f, 0.55f, 1.0f};
    one.active.fill = tint;
    tint.color = {1.0f, 0.80f, 0.35f, 1.0f};
    one.focused.fill = tint;
    tint.color = {0.80f, 0.80f, 0.80f, 0.45f};
    one.disabled.fill = tint;
    set_style(context, "game.slot", one);
    one = {};
    one.normal.fill = solid({0.26f, 0.17f, 0.09f, 1.0f});
    one.normal.text = solid({1.0f, 0.96f, 0.90f, 1.0f});
    one.normal.corner_radius = corners(3.0f);
    set_style(context, "game.slot.count", one);
    one = {};
    one.normal.fill = sprite_paint(context, "game/button_brown");
    one.normal.text = solid({0.26f, 0.17f, 0.09f, 1.0f});
    set_style(context, "game.hand", one);
    one = {};
    one.normal.fill = sprite_paint(context, "game/panel_grey_bolts_dark");
    one.normal.text = solid({0.90f, 0.92f, 0.96f, 1.0f});
    set_style(context, "game.dialog", one);
    one = {};
    one.normal.fill = sprite_paint(context, "game/panel_grey_bolts");
    one.normal.text = solid({0.16f, 0.18f, 0.22f, 1.0f});
    set_style(context, "game.tooltip", one);

    // A style whose whole content is the inherited fields: what "this color, this size" said
    // once looks like, and the reason `_style_set` asks about every field rather than the fill.
    // `game.text` is deliberately **not** set: a skin that names a text color per container
    // reaches every label inside it through the scope, and a `game.text` set here would override
    // the dialog's and the tooltip's, which paint their sheets in another color entirely.
    one = {};
    one.normal.text = solid({1.0f, 0.86f, 0.42f, 1.0f});
    one.normal.font_size = points(22.0f);
    set_style(context, "game.text.title", one);
}

static void _declare_game_column(ui::builder_t frame, page_t *page, bool skinned)
{
    using namespace ui;
    game_state_t *state = &page->game;
    const char *suffix = skinned ? "##skin" : "##flat";
    game::begin_panel(frame, {.id = skinned ? "skinned" : "flat", .width = fixed(296.0f), .height = grow(), .gap = points(6.0f), .padding = edges(10.0f)});
    // A **banner**: the panel's first child, absolute, rising by its own height so it sits in the
    // panel's top padding and overhangs the panel's top edge by whatever that padding falls short
    // of - which is the shape the three banner sprites are drawn for and the one thing a title
    // merely sitting inside the panel cannot be. Out of the flow, so every child below it is laid
    // out as though it were not there. It is pictured *here* rather than on the layers page
    // because a modal dims the whole window it is over, and a banner behind a wash is a picture
    // of the wash.
    game::banner(frame, skinned ? "Adventure" : "No skin");

    // Every state at once, which is what `push_forced_state` is for: a skin says only what
    // changed, so a state it says nothing about must come out as the base merged rather than as
    // nothing at all - and the flat default's own five faces are beside it for comparison.
    for (uint32_t row = 0; row < 2; row++)
    {
        begin_box(frame, {.id = row ? "states b" : "states a", .width = grow(), .direction = direction_t::row, .gap = points(4.0f)});
        for (uint32_t index = row * 3; index < minimum((row + 1) * 3, 5u); index++)
        {
            push_forced_state(frame, (control_state_t)(index + 1));
            game::button(frame, format(frame, "%s%s", GAME_STATE_LABELS[index], suffix), {.width = fixed(88.0f)});
            pop_forced_state(frame);
        }
        end_box(frame);
    }

    begin_box(frame, {.width = grow(), .direction = direction_t::row, .gap = points(10.0f)});
    game::toggle(frame, format(frame, "Mute%s", suffix), &state->sound_off);
    game::toggle(frame, format(frame, "Sound%s", suffix), &state->sound_on);
    end_box(frame);

    game::slider(frame, format(frame, "##volume%s", suffix), &state->volume, 0.0f, 100.0f);
    game::progress(frame, 0.65f, {.id = "progress", .no_ghost = true});
    // The health bar mid-pulse: `sinf` of the frame's time and nothing else, which is why the
    // runner pins the clock for this page. Under the pulse threshold, so it is *in* the picture -
    // and an animation by design, which asks for every frame it is drawn in: run B names it by
    // this call's line, and then stops it.
    source_t pulse = here();
    game::bar(frame, 0.22f, {.id = "health", .pulse_below = page->resting || page->pulse_still ? 0.0f : 0.3f}, pulse);
    page->pulse_source = pulse;
    page->animates = true;

    game::list_t list = game::begin_list(frame, {.id = "menu", .width = grow(), .wrap = true});
    static const char *const ROWS[3] = {"Continue", "Inventory", "Quit"};
    for (uint32_t index = 0; index < 3; index++)
    {
        // The cursor mark is drawn beside the row that really has the focus, and a forced state
        // cannot stand in for it - which is the point: it is the one picture in the family that
        // belongs to focus itself rather than to a face. So the skinned half takes the keyboard
        // and the unskinned half is forced `focused`, and between them both faces and the mark
        // are in the picture.
        bool forced = !skinned && index == 1;
        if (forced)
        {
            push_forced_state(frame, control_state_t::focused);
        }
        game::row(frame, &list, format(frame, "%s%s", ROWS[index], suffix), {.detail = index == 1 ? "12" : nullptr});
        if (index == 1)
        {
            state->row_id[skinned ? 0 : 1] = element_id(frame, last(frame));
        }
        if (forced)
        {
            pop_forced_state(frame);
        }
    }
    game::end_list(frame, &list);

    static const char *const TABS[3] = {"Gear", "Map", "Log"};
    game::tabs(frame, TABS, 3, &state->tab, {.id = "tabs", .width = grow(), .stretch = true});

    begin_box(frame, {.width = grow(), .direction = direction_t::row, .gap = points(8.0f), .align_y = alignment_t::center});
    game::sprite(frame, "game/minimap_icon_star_yellow", {20.0f, 20.0f});
    game::counter(frame, 1350, {.id = "score", .immediate = true});
    end_box(frame);
    game::end_panel(frame);
}

static void _declare_game_page(ui::context_t context, ui::builder_t frame, page_t *page)
{
    using namespace ui;
    begin_box(frame, {.width = grow(), .height = grow(), .direction = direction_t::row, .gap = points(12.0f), .padding = edges(12.0f, 44.0f), .style = {.fill = solid(page->theme.background)}});
    if (page->game.row_id[0])
    {
        focus(frame, page->game.row_id[0], focus_reason_t::keyboard); // the cursor is on a row that really has the keyboard
    }
    _game_skin(context, true);
    _declare_game_column(frame, page, true);
    _game_skin(context, false); // the same screen, unskinned - and the flat default is a real look
    _declare_game_column(frame, page, false);
    end_box(frame);
}

// ---- the slot pages ---------------------------------------------------------
// What a carry looks like in a game, which is the half of the slot and the hand no headless case
// reaches. **One screen twice**, as `game_page` is - skinned on the left, the flat defaults on
// the right - and in each half: a slot's five faces under forced states; a satchel of four slots
// (a figure with a count, a sprite with a count, a sprite alone, an empty one); and a bench of
// three - one that takes nothing, one that takes a thing, one disabled.
//
// **One pointer carries one drag and one cursor is in one place**, so each page has one half in
// which something is really carried and the other at rest, and between the two pages each skin
// is seen both ways. `game_drag_page`: in the skinned half the star is dragged with the button
// held from the satchel and held over the bench's slot that takes it - look for that slot's
// hovered face, the slot beside it, which takes nothing, showing nothing, the star's own slot
// pressed with its picture dimmed, and the hand beside the pointer, clear of it, wearing the
// skin's plate. `game_carry_page`: in the flat half the same star is picked up by Enter and
// walked by Tab onto the slot that takes it - look for the hand lifted off that slot, its far
// edge on the slot's and its foot half its own height inside the slot's top, the picture alone
// with no plate, and the star's own slot pressed and dimmed three slots back.
static const char *const GAME_SLOT_THING = "application/x-test-ui-thing"; // the page's own format: an int32_t
constexpr float32_t GAME_SLOT_SIDE = 52.0f;

static void _declare_game_slots_column(ui::builder_t frame, page_t *page, bool skinned)
{
    using namespace ui;
    game_state_t *state = &page->game;
    static const char *const TAKES[1] = {GAME_SLOT_THING};
    static const int32_t THINGS[3] = {1, 2, 3};
    const char *suffix = skinned ? "##skin" : "##flat";
    uint32_t half = skinned ? 0 : 1;
    uint32_t file_figure = 0;
    icon_index(builtin_icons(), "file", &file_figure);
    game::begin_panel(frame, {.id = skinned ? "skinned" : "flat", .width = fixed(296.0f), .height = grow(), .gap = points(6.0f), .padding = edges(10.0f)});
    game::banner(frame, skinned ? "Adventure" : "No skin");

    // The five faces, as every control of the family is pictured: a state the skin says nothing
    // about is the base merged. Pictures only - nothing is carried from these and nothing put down.
    game::label(frame, "A slot's five faces");
    begin_box(frame, {.id = "faces", .width = grow(), .direction = direction_t::row, .gap = points(4.0f)});
    for (uint32_t index = 0; index < 5; index++)
    {
        push_forced_state(frame, (control_state_t)(index + 1));
        game::slot(frame, format(frame, "##face %u%s", index, suffix), {.sprite = "game/minimap_icon_star_yellow", .detail = "3", .width = fixed(GAME_SLOT_SIDE), .height = fixed(GAME_SLOT_SIDE)});
        pop_forced_state(frame);
    }
    end_box(frame);

    game::label(frame, "Satchel");
    begin_box(frame, {.id = "satchel", .width = grow(), .direction = direction_t::row, .gap = points(6.0f)});
    game::slot_options_t held = {};
    held.width = fixed(GAME_SLOT_SIDE);
    held.height = fixed(GAME_SLOT_SIDE);
    held.format = GAME_SLOT_THING;
    held.size = sizeof(int32_t);
    held.takes = TAKES;
    held.take_count = 1;
    game::slot_options_t one = held;
    one.figures = &builtin_icons(); // a slot that is not skinned shows a figure, and its count
    one.figure = file_figure;
    one.detail = "12";
    one.data = &THINGS[0];
    game::slot(frame, format(frame, "##scroll%s", suffix), one);
    one = held;
    one.sprite = "game/minimap_icon_star_yellow";
    one.detail = "3";
    one.data = &THINGS[1];
    game::slot(frame, format(frame, "##star%s", suffix), one);
    state->slot_from[half] = element_id(frame, last(frame));
    one = held;
    one.sprite = "game/minimap_arrow_b";
    one.data = &THINGS[2];
    game::slot(frame, format(frame, "##arrow%s", suffix), one);
    one = held;
    one.format = nullptr; // an empty slot: nothing to pick up, and a thing may be put down on it
    one.size = 0;
    game::slot(frame, format(frame, "##empty%s", suffix), one);
    end_box(frame);

    game::label(frame, "Bench - the first takes nothing");
    begin_box(frame, {.id = "bench", .width = grow(), .direction = direction_t::row, .gap = points(6.0f)});
    game::slot(frame, format(frame, "##refuses%s", suffix), {.width = fixed(GAME_SLOT_SIDE), .height = fixed(GAME_SLOT_SIDE)});
    one = held;
    one.format = nullptr;
    one.size = 0;
    game::slot(frame, format(frame, "##takes%s", suffix), one);
    state->slot_onto[half] = element_id(frame, last(frame));
    one = held;
    one.sprite = "game/minimap_icon_star_yellow";
    one.data = &THINGS[1];
    one.disabled = true;
    game::slot(frame, format(frame, "##off%s", suffix), one);
    end_box(frame);
    game::end_panel(frame);
}

static void _declare_game_slots_page(ui::context_t context, ui::builder_t frame, page_t *page, uint32_t frame_index)
{
    using namespace ui;
    game_state_t *state = &page->game;
    bool carry = page->kind == page_kind_t::game_carry;
    uint32_t half = carry ? 1 : 0; // the half something is really carried in
    if (frame_index == 0)
    {
        state->slot_from[0] = state->slot_from[1] = 0;
        state->slot_onto[0] = state->slot_onto[1] = 0;
        state->carry_arrived = false;
        page->drag_from = {};
        page->drop_at = {};
    }
    // The staging reads the frame before: where the two slots stand, and - for the carry - whether
    // the cursor has brought the thing onto the second yet.
    if (state->slot_from[half] && state->slot_onto[half])
    {
        page->drag_from = _drag_page_point(frame, element_result(frame, state->slot_from[half]).rectangle, 0.5f, 0.5f);
        page->drop_at = _drag_page_point(frame, element_result(frame, state->slot_onto[half]).rectangle, 0.4f, 0.4f);
        drag_place_t place = drag_place(frame);
        state->carry_arrived = place.in_flight && place.on_focus && place.element == state->slot_onto[half];
    }
    begin_box(frame, {.width = grow(), .height = grow(), .direction = direction_t::row, .gap = points(12.0f), .padding = edges(12.0f, 44.0f), .style = {.fill = solid(page->theme.background)}});
    if (carry && frame_index == 1 && state->slot_from[half])
    {
        focus(frame, state->slot_from[half], focus_reason_t::keyboard); // the cursor on the star's slot, as the keyboard's own move: once, since Tab walks it on from there
    }
    _game_skin(context, true);
    _declare_game_slots_column(frame, page, true);
    _game_skin(context, false);
    _declare_game_slots_column(frame, page, false);
    end_box(frame);
    // The hand, once, after the screen - in the skin of the half the thing is carried in.
    _game_skin(context, !carry);
    game::hand(frame, {.size = GAME_SLOT_SIDE});
    _game_skin(context, false);
}

// The family's two floating sheets, which are the one part of it a states page cannot hold: a
// modal dims the window it is over, so a dialog declared on `game_page` would turn a picture of
// ten controls in five states into a picture of a wash - measured, not guessed, on the first run
// of that page. So they get a page, as the code editor's layers do: a short screen with the
// family's dialog over it, and beside it a control under a forced `hovered` scope, which is the
// only way a headless run pictures a tooltip at all.
static void _declare_game_layers_page(ui::context_t context, ui::builder_t frame, page_t *page)
{
    using namespace ui;
    begin_box(frame, {.width = grow(), .height = grow(), .direction = direction_t::row, .gap = points(16.0f), .padding = edges(16.0f), .style = {.fill = solid(page->theme.background)}});
    _game_skin(context, true);
    // A **banner**: the panel's first child, absolute, overhanging its top edge - which is the
    // shape the art is drawn for and the one thing a title merely sitting inside the panel cannot
    // be. The panel carries the top padding the overhang wants; the banner itself is out of the
    // flow, so the rest of the panel is laid out as though it were not there.
    game::begin_panel(frame, {.id = "screen", .width = fixed(300.0f), .height = fit(), .gap = points(8.0f), .padding = {points(12.0f), points(26.0f), points(12.0f), points(12.0f)}});
    game::banner(frame, "Dungeon");
    game::progress(frame, 0.4f, {.id = "bar", .no_ghost = true});
    game::button(frame, "Rest", {.width = grow()});
    game::end_panel(frame);

    // A tooltip needs no staging: a forced `hovered` scope shows one, which is the same escape
    // every other state in this library has and the only one a headless window can take.
    push_forced_state(frame, control_state_t::hovered);
    game::begin_panel(frame, {.id = "anchored", .width = fixed(180.0f), .height = fit(), .padding = edges(12.0f)});
    game::button(frame, "Torch", {.width = grow(), .tooltip = "Lights the room, and burns down while it does."});
    game::end_panel(frame);
    pop_forced_state(frame);
    end_box(frame);

    // Its sheet is the family's (`game.dialog`, skinned here) and its wash is the core's own
    // modal dim: the family's `game.dialog.dimmer` has **no** flat default, because a modal is
    // already dimmed and a skin cannot subtract.
    if (!game::is_dialog_open(frame, "quit"))
    {
        game::open_dialog(frame, "quit"); // a state write: declared from the frame after
    }
    if (game::begin_dialog(frame, "quit", nullptr, {.title = "Leave the dungeon?", .width = 300.0f}))
    {
        game::label(frame, "Your progress since the last shrine will be lost.", {.width = grow(), .wrap = pyco::text::wrap_t::word});
        begin_box(frame, {.width = grow(), .direction = direction_t::row, .gap = points(8.0f)});
        game::button(frame, "Stay", {.width = grow()});
        game::button(frame, "Leave", {.style = "game.button.primary", .width = grow()});
        end_box(frame);
        game::end_dialog(frame);
    }
    _game_skin(context, false);
}

// The stage-0 measurement kept as a picture. One column at the page's own scale: a sliced panel
// with a sliced button at rest beside one forced `active` - the lip is two points of travel at
// every scale and the face is the same size in both - and a sliced bar under them, whose ends
// are the seam a fractional scale used to open.
static void _declare_game_scale_page(ui::context_t context, ui::builder_t frame, page_t *page)
{
    using namespace ui;
    begin_box(frame, {.width = grow(), .height = grow(), .gap = points(10.0f), .padding = edges(16.0f), .style = {.fill = solid(page->theme.background)}});
    _game_skin(context, true);
    game::begin_panel(frame, {.id = "frame", .width = fixed(300.0f), .gap = points(10.0f), .padding = edges(14.0f)});
    game::label(frame, format(frame, "scale %.2f", (float64_t)scale(frame)), {.style = "game.text.title"});
    begin_box(frame, {.width = grow(), .direction = direction_t::row, .gap = points(10.0f)});
    game::button(frame, "Rest", {.width = fixed(120.0f)});
    push_forced_state(frame, control_state_t::active);
    game::button(frame, "Held", {.width = fixed(120.0f)});
    pop_forced_state(frame);
    end_box(frame);
    game::progress(frame, 0.55f, {.id = "bar", .no_ghost = true});
    game::end_panel(frame);
    _game_skin(context, false);
    // ... and the same three unskinned, so a scale that broke the flat default's square corners
    // would show here rather than nowhere.
    game::begin_panel(frame, {.id = "flat", .width = fixed(300.0f), .gap = points(10.0f), .padding = edges(14.0f)});
    begin_box(frame, {.width = grow(), .direction = direction_t::row, .gap = points(10.0f)});
    game::button(frame, "Rest##f", {.width = fixed(120.0f)});
    push_forced_state(frame, control_state_t::active);
    game::button(frame, "Held##f", {.width = fixed(120.0f)});
    pop_forced_state(frame);
    end_box(frame);
    game::progress(frame, 0.55f, {.id = "bar", .no_ghost = true});
    game::end_panel(frame);
    end_box(frame);
}

// ---- the components' clocks ------------------------------------------------
// Every clock of the components' own that asks for its frames, on one page that reads no clock:
// drawn at the runner's pinned time, the time moved by the staging alone. A tooltip brought by a
// real pointer resting on its anchor and the clock moved past the delay, as the editor's layers
// page brings a hover; a caret in a field that holds the keyboard, in the half of its blink it
// shows in; a sprite that loops and one that plays once, at the step the pinned clock puts them
// on; and a bar under its pulse. What the page is for is the two runs after its picture - each of
// these asks for the frames it changes in, and run A finds a frame that changed unasked - and its
// golden is what says each of them is drawn where the runs find it.
static const char *const CLOCKS_LOOP[2] = {"game/minimap_icon_star_yellow", "game/minimap_arrow_b"};
static const char *const CLOCKS_ONCE[2] = {"game/checkbox_brown_empty", "game/checkbox_brown_checked"};

static void _declare_clocks_page(ui::builder_t frame, page_t *page)
{
    using namespace ui;
    begin_box(frame, {.id = "clocks", .width = grow(), .height = grow(), .direction = direction_t::column, .gap = points(12.0f), .padding = edges(16.0f), .style = {.fill = solid(page->theme.background)}});
    text_field(frame, "##held", page->clocks_text, sizeof(page->clocks_text), {.width = 220.0f, .auto_focus = true});
    begin_box(frame, {.id = "hud", .width = grow(), .direction = direction_t::row, .gap = points(12.0f), .align_y = alignment_t::center});
    // An animation by design, as the pulse below is: run B names it by this call's line and then
    // stops it. The one that plays once is not one - it is at rest from its last step on.
    source_t loop = here();
    game::animated_sprite(frame, "looping", {CLOCKS_LOOP, 2, 4.0f, !page->resting}, {32.0f, 32.0f}, loop);
    game::animated_sprite(frame, "once", {CLOCKS_ONCE, 2, 4.0f, false}, {32.0f, 32.0f});
    source_t pulse = here();
    game::bar(frame, 0.2f, {.id = "health", .width = fixed(140.0f), .pulse_below = page->resting || page->pulse_still ? 0.0f : 0.3f}, pulse);
    end_box(frame);
    // Last, so its tooltip opens below it over nothing else on the page.
    button(frame, "Rest here", {.tooltip = "Brought by a pointer at rest"});
    element_result_t anchor = element_result(frame, id(frame, "Rest here"));
    if (anchor.rectangle.width > 0.0f)
    {
        page->hover_at = _window_point(frame, {anchor.rectangle.x + anchor.rectangle.width * 0.5f, anchor.rectangle.y + anchor.rectangle.height * 0.5f});
    }
    end_box(frame);
    page->loop_source = loop;
    page->pulse_source = pulse;
    page->animates = true;
}

// One frame of a page's declaration, by its kind: what `_run_page` runs between `begin` and its
// staging, and what the runs after the picture run alone.
static void _declare_any(ui::context_t context, ui::builder_t frame, page_t *page, uint32_t frame_index)
{
    if (page->kind == page_kind_t::inspector)
    {
        _declare_inspector_page(frame, page);
    }
    else if (page->kind == page_kind_t::interaction)
    {
        _declare_interaction_page(frame, page, frame_index);
    }
    else if (page->kind == page_kind_t::text)
    {
        _declare_text_page(context, frame, page);
    }
    else if (page->kind == page_kind_t::color_text)
    {
        _declare_color_text_page(context, frame, page);
    }
    else if (page->kind == page_kind_t::inline_code || page->kind == page_kind_t::inline_code_light)
    {
        _declare_inline_code_page(context, frame, page);
    }
    else if (page->kind == page_kind_t::code_block || page->kind == page_kind_t::code_block_light)
    {
        _declare_code_block_page(context, frame, page);
    }
    else if (page->kind == page_kind_t::components)
    {
        _declare_components_page(frame, page, frame_index);
    }
    else if (page->kind == page_kind_t::fields)
    {
        _declare_fields_page(frame, page, frame_index);
    }
    else if (page->kind == page_kind_t::editor)
    {
        _declare_editor_page(frame, page, frame_index);
    }
    else if (page->kind == page_kind_t::editor_layers)
    {
        _declare_editor_layers_page(frame, page, frame_index);
    }
    else if (page->kind == page_kind_t::editor_minimap)
    {
        _declare_editor_minimap_page(frame, page, frame_index);
    }
    else if (page->kind == page_kind_t::editor_lines)
    {
        _declare_editor_lines_page(frame, page);
    }
    else if (page->kind == page_kind_t::editor_grid)
    {
        _declare_editor_grid_page(context, frame, page);
    }
    else if (page->kind == page_kind_t::editor_remote)
    {
        _declare_editor_remote_page(frame, page);
    }
    else if (page->kind == page_kind_t::markup || page->kind == page_kind_t::markup_light)
    {
        _declare_editor_markup_page(frame, page);
    }
    else if (page->kind == page_kind_t::editor_sections)
    {
        _declare_editor_sections_page(frame, page);
    }
    else if (page->kind == page_kind_t::text_areas)
    {
        _declare_text_areas_page(frame, page, frame_index);
    }
    else if (page->kind == page_kind_t::numbers)
    {
        _declare_numbers_page(frame, page);
    }
    else if (page->kind == page_kind_t::menus)
    {
        _declare_menus_page(frame, page, frame_index);
    }
    else if (page->kind == page_kind_t::pickers)
    {
        _declare_pickers_page(frame, page, frame_index);
    }
    else if (page->kind == page_kind_t::dates)
    {
        _declare_dates_page(frame, page, frame_index);
    }
    else if (page->kind == page_kind_t::tooltips)
    {
        _declare_tooltips_page(frame, page);
    }
    else if (page->kind == page_kind_t::dialogs)
    {
        _declare_dialogs_page(frame, page, frame_index);
    }
    else if (page->kind == page_kind_t::chrome)
    {
        _declare_chrome_page(frame, page, frame_index);
    }
    else if (page->kind == page_kind_t::panes)
    {
        _declare_panes_page(frame, page);
    }
    else if (page->kind == page_kind_t::charts)
    {
        _declare_charts_page(frame, page);
    }
    else if (page->kind == page_kind_t::charts3)
    {
        _declare_charts3_page(frame, page);
    }
    else if (page->kind == page_kind_t::charts_scale)
    {
        _declare_charts_scale_page(frame, page);
    }
    else if (page->kind == page_kind_t::levels)
    {
        _declare_levels_page(frame, page, frame_index);
    }
    else if (page->kind == page_kind_t::ribbons)
    {
        _declare_ribbons_page(frame, page);
    }
    else if (page->kind == page_kind_t::strokes)
    {
        _declare_strokes_page(frame, page);
    }
    else if (page->kind == page_kind_t::gradient_render)
    {
        _declare_gradient_render_page(frame, page);
    }
    else if (page->kind == page_kind_t::sampling)
    {
        _declare_sampling_page(frame, page);
    }
    else if (page->kind == page_kind_t::canvas)
    {
        _declare_canvas_page(frame, page, frame_index);
    }
    else if (page->kind == page_kind_t::waveform)
    {
        _declare_waveform_page(frame, page, frame_index);
    }
    else if (page->kind == page_kind_t::gradients)
    {
        _declare_gradients_page(frame, page, frame_index);
    }
    else if (page->kind == page_kind_t::curves)
    {
        _declare_curves_page(frame, page, frame_index);
    }
    else if (page->kind == page_kind_t::motion)
    {
        _declare_motion_page(frame, page, frame_index);
    }
    else if (page->kind == page_kind_t::ramp)
    {
        _declare_ramp_page(frame, page, frame_index);
    }
    else if (page->kind == page_kind_t::tree)
    {
        _declare_tree_page(frame, page);
    }
    else if (page->kind == page_kind_t::table)
    {
        _declare_table_page(frame, page);
    }
    else if (page->kind == page_kind_t::grid)
    {
        _declare_grid_page(frame, page);
    }
    else if (page->kind == page_kind_t::grid_panes)
    {
        _declare_grid_panes_page(frame, page);
    }
    else if (page->kind == page_kind_t::grid_editing)
    {
        _declare_grid_editing_page(frame, page);
    }
    else if (page->kind == page_kind_t::nodes)
    {
        _declare_nodes_page(frame, page);
    }
    else if (page->kind == page_kind_t::properties)
    {
        _declare_properties_page(frame, page);
    }
    else if (page->kind == page_kind_t::dock)
    {
        _declare_dock_page(frame, page, frame_index);
    }
    else if (page->kind == page_kind_t::dock_detail)
    {
        _declare_dock_detail_page(frame, page);
    }
    else if (page->kind == page_kind_t::drag || page->kind == page_kind_t::drag_tree)
    {
        _declare_drag_page(frame, page);
    }
    else if (page->kind == page_kind_t::drop_fields || page->kind == page_kind_t::drop_fields_drag || page->kind == page_kind_t::drop_fields_text)
    {
        _declare_drop_fields_page(frame, page, frame_index);
    }
    else if (page->kind == page_kind_t::tiles || page->kind == page_kind_t::tiles_marquee || page->kind == page_kind_t::tiles_drag)
    {
        _declare_tile_page(frame, page, frame_index);
    }
    else if (page->kind == page_kind_t::diagram || page->kind == page_kind_t::diagram_marquee || page->kind == page_kind_t::diagram_move || page->kind == page_kind_t::diagram_detail ||
             page->kind == page_kind_t::diagram_guides)
    {
        _declare_diagram_page(frame, page, frame_index);
    }
    else if (page->kind == page_kind_t::diagram_wires || page->kind == page_kind_t::diagram_gathered || page->kind == page_kind_t::diagram_connect)
    {
        _declare_diagram_wires_page(frame, page, frame_index);
    }
    else if (page->kind == page_kind_t::diagram_routed)
    {
        _declare_diagram_routed_page(frame, page);
    }
    else if (page->kind == page_kind_t::diagram_runs)
    {
        _declare_diagram_runs_page(frame, page);
    }
    else if (page->kind == page_kind_t::diagram_flow)
    {
        _declare_diagram_flow_page(frame, page);
    }
    else if (page->kind == page_kind_t::diagram_substance || page->kind == page_kind_t::diagram_blueprint || page->kind == page_kind_t::diagram_schematic || page->kind == page_kind_t::diagram_light)
    {
        _declare_diagram_looks_page(frame, page);
    }
    else if (page->kind == page_kind_t::diagram_separated || page->kind == page_kind_t::diagram_joined)
    {
        _declare_diagram_separated_page(frame, page, frame_index);
    }
    else if (page->kind == page_kind_t::diagram_flowchart)
    {
        _declare_diagram_flowchart_page(frame, page);
    }
    else if (page->kind == page_kind_t::anchor)
    {
        _declare_anchor_page(frame, page);
    }
    else if (page->kind == page_kind_t::clip_verdict)
    {
        _declare_clip_verdict_page(frame, page);
    }
    else if (page->kind == page_kind_t::join_sweep)
    {
        _declare_join_sweep_page(frame, page);
    }
    else if (page->kind == page_kind_t::game)
    {
        _declare_game_page(context, frame, page);
    }
    else if (page->kind == page_kind_t::game_layers)
    {
        _declare_game_layers_page(context, frame, page);
    }
    else if (page->kind == page_kind_t::game_scale)
    {
        _declare_game_scale_page(context, frame, page);
    }
    else if (page->kind == page_kind_t::game_drag || page->kind == page_kind_t::game_carry)
    {
        _declare_game_slots_page(context, frame, page, frame_index);
    }
    else if (page->kind == page_kind_t::clocks)
    {
        _declare_clocks_page(frame, page);
    }
    else
    {
        _declare_page(context, frame, page);
    }
}

// How many frames a page runs before its picture is taken: what its staging needs to have
// happened and settled. Asked by the runs after the picture too, which declare
// the page as its last frame does and stage nothing.
static uint32_t _page_frames(const page_t *page)
{
    bool three = page->kind == page_kind_t::interaction || page->kind == page_kind_t::inspector || page->kind == page_kind_t::components || page->kind == page_kind_t::fields ||
                 page->kind == page_kind_t::text_areas || page->kind == page_kind_t::menus || page->kind == page_kind_t::pickers ||
                 page->kind == page_kind_t::dates || page->kind == page_kind_t::tooltips || page->kind == page_kind_t::dialogs ||
                 page->kind == page_kind_t::chrome || page->kind == page_kind_t::panes || page->kind == page_kind_t::tree || page->kind == page_kind_t::table ||
                 page->kind == page_kind_t::properties || page->kind == page_kind_t::nodes || page->kind == page_kind_t::dock || page->kind == page_kind_t::dock_detail || page->kind == page_kind_t::editor || page->kind == page_kind_t::editor_grid ||
                 page->kind == page_kind_t::grid || page->kind == page_kind_t::grid_panes || page->kind == page_kind_t::grid_editing ||
                 page->kind == page_kind_t::game || page->kind == page_kind_t::game_layers;
    // The dock page stages a tab drag: three frames to settle and lay the tabs out, then the
    // press, the travel, and the frames that show the drag - the core's image, and the dock's
    // preview in an overlay under it.
    // The layers page needs the most of any: the view has to be laid out, the pointer staged on a
    // word, the dwell reached, the two doors counted and the layers declared from the frame after
    // each opens - which is the one-frame rule three times over.
    // The motion page is the one that runs *for* a number of frames rather than until it has
    // settled: six, at a pinned sixtieth each, so every animation on it is a known distance along
    // its curve. See the clock below.
    // The curves page needs four: the field's layer opens at the end of the first, is declared for
    // the first time on the second with the editor inside it not yet solved, draws with a
    // rectangle on the third - and the selection an app asked for is a request the editor takes on
    // the frame after, which is the same one-frame rule twice over.
    if (page->kind == page_kind_t::editor)
    {
        return 4; // the find strip opened in frame 1, its query's keyboard taken back by the source view in frame 2, and frame 3 drawn so
    }
    if (page->kind == page_kind_t::clocks)
    {
        return 5; // the pointer staged after frame 1, rested on in frame 2, the delay reached in frame 3 at the moved clock - whose `open` lands at its end - and the tooltip drawn from frame 4
    }
    if (page->kind == page_kind_t::diagram || page->kind == page_kind_t::diagram_marquee || page->kind == page_kind_t::diagram_move || page->kind == page_kind_t::diagram_guides ||
        page->kind == page_kind_t::diagram_detail || page->kind == page_kind_t::diagram_wires ||
        page->kind == page_kind_t::diagram_gathered || page->kind == page_kind_t::diagram_connect || page->kind == page_kind_t::diagram_routed || page->kind == page_kind_t::diagram_runs || page->kind == page_kind_t::diagram_separated ||
        page->kind == page_kind_t::diagram_joined || page->kind == page_kind_t::diagram_substance || page->kind == page_kind_t::diagram_blueprint || page->kind == page_kind_t::diagram_schematic ||
        page->kind == page_kind_t::diagram_light || page->kind == page_kind_t::diagram_flowchart || page->kind == page_kind_t::diagram_flow)
    {
        return 8; // the view's first frame learns its room and declares nothing, the second lays the nodes out and writes their sizes back, the press on the fourth and the travel after
    }
    return page->kind == page_kind_t::motion
               ? 7
           : page->kind == page_kind_t::ramp ? 5 // two frames at rest, the frame the state arrives in - which takes nothing - and two steps of a sixtieth: a third of the way along its nine hundredths
                                             : (page->kind == page_kind_t::game_carry ? 12 : page->kind == page_kind_t::dock || page->kind == page_kind_t::game_drag || page->kind == page_kind_t::drag || page->kind == page_kind_t::drag_tree || page->kind == page_kind_t::drop_fields || page->kind == page_kind_t::drop_fields_drag || page->kind == page_kind_t::drop_fields_text || page->kind == page_kind_t::tiles || page->kind == page_kind_t::tiles_marquee || page->kind == page_kind_t::tiles_drag ? 7
                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                 : (page->kind == page_kind_t::editor_layers ? 8 : (page->kind == page_kind_t::levels || page->kind == page_kind_t::gradients ? 6 : (page->kind == page_kind_t::curves ? 4 : (page->kind == page_kind_t::canvas ? 7 : (page->kind == page_kind_t::waveform ? 4 : (three ? 3 : 2)))))));
}

// A page's code views are the page's, as an app's are - and every run of a page is a
// window showing it for the first time, so every view starts afresh: what one run left in a view, its
// scroll and its find strip, is not the next run's to start from.
static void _reset_code_views(page_t *page)
{
    ui::free_code_view(&page->code, &page->code_view);
    ui::free_code_view(&page->code_found, &page->code_found_view);
    ui::free_code_view(&page->code_wrapped, &page->code_wrapped_view);
    ui::free_code_view(&page->code_readonly, &page->code_readonly_view);
    ui::free_code_view(&page->code_disabled, &page->code_disabled_view);
    ui::free_code_view(&page->code_sections, &page->code_sections_view);
    ui::free_code_view(&page->code_peek, &page->code_peek_view);
    ui::free_code_view(&page->code_long, &page->code_long_small_view);
    ui::free_code_view(&page->code_long, &page->code_long_big_view);
    ui::free_code_view(&page->code_long, &page->code_long_wrapped_view);
    ui::free_code_view(&page->code_layers, &page->code_layers_view);
    ui::free_code_view(&page->code_lines, &page->code_lines_view);
    ui::free_code_view(&page->code_grid, &page->code_grid_view);
    ui::free_code_view(&page->code_remote, &page->code_remote_view);
    ui::free_code_view(&page->code_markup, &page->code_markup_view);
}

static void _run_page(ui::context_t context, page_t *page)
{
    uint32_t frames = _page_frames(page);
    _reset_code_views(page);
    if (page->kind == page_kind_t::diagram_substance || page->kind == page_kind_t::diagram_blueprint || page->kind == page_kind_t::diagram_schematic)
    {
        // a look is a style file and nothing else: the context's named styles, loaded as an app loads them
        uint32_t look = page->kind == page_kind_t::diagram_substance ? 0u : (page->kind == page_kind_t::diagram_blueprint ? 1u : 2u);
        char path[512];
        snprintf(path, sizeof(path), "%s/assets/%s", PYCO_UI_TESTS_DIR, DIAGRAM_LOOK_FILES[look]);
        if (!ui::styles_load(context, path))
        {
            printf("diagram looks: %s did not load whole\n", path);
        }
    }
    if (page->kind == page_kind_t::diagram_light || page->kind == page_kind_t::inline_code_light || page->kind == page_kind_t::code_block_light)
    {
        ui::set_theme(context, ui::theme_preset_t::light); // the flat look follows the theme picker; inline code's fill and text in the light preset's
    }
    if (page->kind == page_kind_t::markup || page->kind == page_kind_t::markup_light)
    {
        ui::set_theme(context, page->kind == page_kind_t::markup ? ui::theme_preset_t::dark : ui::theme_preset_t::light); // markup's colors are judged in both
    }
    if (page->kind == page_kind_t::motion || page->kind == page_kind_t::ramp)
    {
        // The opposite of every other page here. The rule is that a golden image must never read
        // the clock; the way to picture an animation without breaking it is to make the clock a
        // **constant**, so the scale goes back to 1 and `_set_time` is driven by hand below - a
        // fixed start and a fixed step, which makes the frame count the only input and the
        // picture reproducible on any machine at any speed.
        ui::set_motion_scale(context, 1.0f);
    }
    if (page->kind == page_kind_t::dock)
    {
        // `chrome_border` is what draws a bar's content-facing rule and the selected tab's
        // outline, and only the presets whose chrome draws its edges set it - the two light ones
        // and Tiniri Dark. The page's own preset leaves it unset, so it is set here at the value
        // those presets use: an outline round a silhouette is a thing only a picture can check.
        ui::theme_t tokens = ui::theme(context);
        tokens.chrome_border = tokens.border;
        ui::set_theme(context, tokens); // the context's alone: `page->theme` is shared by every page
    }
    if (page->kind == page_kind_t::tooltips)
    {
        // Every preset leaves `tooltip_arrow` at 0, since whether an app's tooltips point at
        // what they explain is its own decision. The page sets it, because the arrow is drawn by
        // the core from geometry only the solve has - which side the placement resolved to and
        // where the anchor fell along that edge - and a picture is the only check for it.
        ui::theme_t tokens = ui::theme(context);
        tokens.tooltip_arrow = 5.0f;
        ui::set_theme(context, tokens);
    }
    if (page->kind == page_kind_t::editor || page->kind == page_kind_t::editor_sections || page->kind == page_kind_t::editor_minimap)
    {
        // The change bar's three colors **pinned to what the goldens were made with**: every
        // preset ships its own green / blue / red now, and a preset's tuning must never move an
        // editor page's picture.
        ui::theme_t tokens = ui::theme(context);
        tokens.editor.change_added = {0.30f, 0.69f, 0.31f, 1.0f};
        tokens.editor.change_modified = {0.26f, 0.55f, 0.90f, 1.0f};
        tokens.editor.change_removed = {0.90f, 0.35f, 0.35f, 1.0f};
        ui::set_theme(context, tokens);
    }
    if (page->kind == page_kind_t::game || page->kind == page_kind_t::game_layers || page->kind == page_kind_t::game_drag || page->kind == page_kind_t::game_carry)
    {
        // The health bar's pulse is `sinf` of the frame's time and nothing else - stateless, so
        // it costs no entry - and a golden image must never read the clock, so the clock is a
        // constant here instead. One value, every frame. The slot pages hold a drag in flight,
        // and everything a drag does by the clock - a spring, an edge's wait - stands still too.
        ui::_set_time(context, 1.0);
    }
    if (page->kind == page_kind_t::components)
    {
        // The tag input's entry: its value, and the tags it already carries. The caret blinks
        // against the frame's time, so a golden run drives it - one value, every frame.
        ui::_set_time(context, 1.0);
        ui::clear_tags(&page->tags);
        ui::clear_tags(&page->empty_tags);
        ui::add_tag(&page->tags, "metal");
        ui::add_tag(&page->tags, "rough");
        snprintf(page->tags.text, sizeof(page->tags.text), "brass");
    }
    if (page->kind == page_kind_t::markup || page->kind == page_kind_t::markup_light)
    {
        // A markdown text with no language set: every color on it is the provider's, published at its first
        // analysis, which goes at once - so the page is colored with no delay to wait out.
        ui::_set_time(context, 1.0);
        static const char MARKUP[] = "# A heading\n"
                                     "\n"
                                     "Some *emphasis* and **strong** words.\n"
                                     "A [link](https://example.com \"its title\") and `inline code`.\n"
                                     "\n"
                                     "> a quoted line\n"
                                     "\n"
                                     "- a list item\n"
                                     "\n"
                                     "---\n";
        ui::set_code_text(&page->code_markup, string(MARKUP), nullptr);
        markup_provider_t *markup = &page->markup_provider;
        *markup = {};
        markup->provider.user_data = markup;
        markup->provider.analyse = _markup_analyse;
        markup->provider.tokens = _markup_tokens;
        using pyco::text::token_kind_t;
        uint32_t at = 0;
        at = _markup_mark(markup, MARKUP, at, "#", token_kind_t::punctuation);
        at = _markup_mark(markup, MARKUP, at, "A heading", token_kind_t::heading);
        at = _markup_mark(markup, MARKUP, at, "*", token_kind_t::punctuation);
        at = _markup_mark(markup, MARKUP, at, "emphasis", token_kind_t::emphasis);
        at = _markup_mark(markup, MARKUP, at, "*", token_kind_t::punctuation);
        at = _markup_mark(markup, MARKUP, at, "**", token_kind_t::punctuation);
        at = _markup_mark(markup, MARKUP, at, "strong", token_kind_t::strong);
        at = _markup_mark(markup, MARKUP, at, "**", token_kind_t::punctuation);
        at = _markup_mark(markup, MARKUP, at, "[", token_kind_t::punctuation);
        at = _markup_mark(markup, MARKUP, at, "link", token_kind_t::link);
        at = _markup_mark(markup, MARKUP, at, "](", token_kind_t::punctuation);
        at = _markup_mark(markup, MARKUP, at, "https://example.com \"its title\"", token_kind_t::link_target);
        at = _markup_mark(markup, MARKUP, at, ")", token_kind_t::punctuation);
        at = _markup_mark(markup, MARKUP, at, "`", token_kind_t::punctuation);
        at = _markup_mark(markup, MARKUP, at, "inline code", token_kind_t::code);
        at = _markup_mark(markup, MARKUP, at, "`", token_kind_t::punctuation);
        at = _markup_mark(markup, MARKUP, at, ">", token_kind_t::punctuation);
        at = _markup_mark(markup, MARKUP, at, "a quoted line", token_kind_t::quote);
        at = _markup_mark(markup, MARKUP, at, "-", token_kind_t::punctuation);
        _markup_mark(markup, MARKUP, at, "---", token_kind_t::punctuation);
        ui::set_code_provider(&page->code_markup, &markup->provider);
        ui::analyse_code(&page->code_markup, 0.0, 0.0); // the first look: answered here, before the page's first frame
        ui::attach_code_view(&page->code_markup, &page->code_markup_view);
    }
    if (page->kind == page_kind_t::editor_remote)
    {
        // Three others' sets of the document's editor, attached as an app attaches them, each placed
        // where the picture needs it; the time pinned as on every page with a caret.
        ui::_set_time(context, 1.0);
        ui::set_code_language(&page->code_remote, pyco::text::language_psl());
        ui::set_code_text(&page->code_remote,
                          string("float4 shade(float2 uv, texture2d<float> albedo)\n"
                                 "{\n"
                                 "    float3 color = sample(albedo, uv).rgb;\n"
                                 "    float3 light = lighting(uv);\n"
                                 "    return float4(color * light, 1.0); // the light the surface sends back, said at length so the line runs on\n"
                                 "}\n"),
                          nullptr);
        const pyco::text::buffer_t &buffer = page->code_remote.editor.buffer;
        for (uint32_t index = 0; index < 3; index++)
        {
            page->code_remote_sets[index] = pyco::text::attach_carets(&page->code_remote.editor);
        }
        pyco::text::editor_set_selection(&page->code_remote.editor, page->code_remote_sets[0], 7, 7); // `shade`, the first visible row
        uint32_t third = pyco::text::buffer_line_offset(buffer, 3);
        pyco::text::editor_set_selection(&page->code_remote.editor, page->code_remote_sets[1], third + 11, third + 16); // `light`, selected
        uint32_t fifth = pyco::text::buffer_line_offset(buffer, 4);
        pyco::text::editor_set_selection(&page->code_remote.editor, page->code_remote_sets[2], fifth + 68, fifth + 68); // far along the long line
        ui::attach_code_view(&page->code_remote, &page->code_remote_view);
    }
    if (page->kind == page_kind_t::editor_grid)
    {
        // Every row's bar at column 7, whatever is before it: two columns for 直, 😀, Ａ, a flag, ☺️, a family, 👋🏽 and
        // a keycap; one for a letter, ☺︎, ○ and ① (Ambiguous, ① the Japanese face's em wide and centred over its
        // column); and an indented block for the guides
        ui::_set_time(context, 1.0);
        ui::set_code_text(&page->code_grid,
                          string("a\xE7\x9B\xB4"
                                 "b\xF0\x9F\x98\x80"
                                 "c|\n"
                                 "abcdefg|\n"
                                 "\xE7\x9B\xB4\xE7\x9B\xB4\xE7\x9B\xB4"
                                 "x|\n"
                                 "\xF0\x9F\x87\xAF\xF0\x9F\x87\xB5\xE2\x98\xBA\xEF\xB8\x8F\xE2\x98\xBA\xEF\xB8\x8E"
                                 "ab|\n"
                                 "\xE2\x91\xA0\xE2\x97\x8B\xEF\xBC\xA1"
                                 "xyz|\n"
                                 "\xF0\x9F\x91\xA8\xE2\x80\x8D\xF0\x9F\x91\xA9\xE2\x80\x8D\xF0\x9F\x91\xA7\xE2\x80\x8D\xF0\x9F\x91\xA6\xF0\x9F\x91\x8B\xF0\x9F\x8F\xBD"
                                 "1\xEF\xB8\x8F\xE2\x83\xA3"
                                 "x|\n"
                                 "{\n"
                                 "    \xE6\x96\x87\xE5\xAD\x97 = 1;\n"
                                 "}\n"),
                          nullptr);
        ui::attach_code_view(&page->code_grid, &page->code_grid_view);
    }
    if (page->kind == page_kind_t::editor_lines)
    {
        // A line each, the styled words after a label: the paints are the page's own, fixed, so the
        // picture says where each line is drawn and nothing about a theme.
        ui::_set_time(context, 1.0);
        ui::set_code_text(&page->code_lines,
                          string("straight:  under these words\n"
                                 "wavy:      under these words\n"
                                 "dotted:    under these words\n"
                                 "struck:    through these words\n"
                                 "both:      under and through\n"),
                          nullptr);
        page->code_lines_source = ui::add_code_source(&page->code_lines);
        uint64_t version = 0;
        ui::take_code_version(&page->code_lines, page->code_lines_source, &version);
        const pyco::text::buffer_t &buffer = page->code_lines.editor.buffer;
        for (uint32_t line = 0; line < 5; line++)
        {
            uint32_t begin = pyco::text::buffer_line_offset(buffer, line) + 11; // past the label
            uint32_t end = pyco::text::buffer_line_offset(buffer, line + 1) - 1;
            page->code_line_styles[line] = {begin, end, {}};
        }
        page->code_line_styles[0].style.underline = ui::code_underline_t::straight;
        page->code_line_styles[0].style.underline_paint = ui::solid({0.26f, 0.55f, 0.90f, 1.0f});
        page->code_line_styles[1].style.underline = ui::code_underline_t::wavy;
        page->code_line_styles[1].style.underline_paint = ui::solid({0.90f, 0.35f, 0.35f, 1.0f});
        page->code_line_styles[2].style.underline = ui::code_underline_t::dotted;
        page->code_line_styles[2].style.underline_paint = ui::solid({0.30f, 0.69f, 0.31f, 1.0f});
        page->code_line_styles[3].style.strikethrough = ui::solid({0.90f, 0.62f, 0.20f, 1.0f});
        page->code_line_styles[4].style.underline = ui::code_underline_t::straight;
        page->code_line_styles[4].style.underline_paint = ui::solid({0.26f, 0.55f, 0.90f, 1.0f});
        page->code_line_styles[4].style.strikethrough = ui::solid({0.90f, 0.62f, 0.20f, 1.0f});
        ui::publish_code_styles(&page->code_lines, page->code_lines_source, version, page->code_line_styles, 5);
        ui::attach_code_view(&page->code_lines, &page->code_lines_view);
    }
    if (page->kind == page_kind_t::editor_minimap)
    {
        // The middle view holds the keyboard, so its carets are drawn, and a caret blinks against
        // the frame's time (`_caret_drawn`, components/editing.cpp) - which an unpinned page reads
        // from the machine's clock. Pinned, as on every page with a caret in it.
        ui::_set_time(context, 1.0);
        // One short file, and one made long by repeating it: the strip's two states are "the whole
        // file fits" and "the window is a slice", and only a document longer than the strip can
        // hold reaches the second. The text is `.psl` so the blocks carry real syntax colors -
        // a minimap drawn in one paint is a picture of nothing.
        const char *block = "@fragment\n"
                            "float4 shade(float2 uv, texture2d<float> albedo)\n"
                            "{\n"
                            "    float3 color = sample(albedo, uv).rgb;\n"
                            "    float3 light = lighting(uv);\n"
                            "    // the light the surface sends back\n"
                            "    return float4(color * light, 1.0);\n"
                            "}\n"
                            "\n";
        ui::set_code_language(&page->code_short, pyco::text::language_psl());
        ui::set_code_text(&page->code_short,
                          string("@fragment\n"
                                 "float4 shade_the_surface(float2 uv, texture2d<float> albedo, float3 light, float roughness)\n"
                                 "{\n"
                                 "    float3 color = sample(albedo, uv).rgb * light * (1.0 - roughness);\n"
                                 "    return float4(color, 1.0);\n"
                                 "}\n"),
                          nullptr);
        char *many = allocate_array<char>(allocator_temporary(), 40000);
        uint32_t written = 0;
        for (uint32_t repeat = 0; repeat < 40 && written + 256 < 40000; repeat++)
        {
            written += (uint32_t)snprintf(many + written, 40000 - written, "// block %u\n%s", repeat, block);
        }
        ui::set_code_language(&page->code_long, pyco::text::language_psl());
        ui::set_code_text(&page->code_long, {many, written}, nullptr);
        page->code_long_changes = _publish_line_changes(&page->code_long, _MINIMAP_CHANGES, PYCO_COUNT_OF(_MINIMAP_CHANGES), page->code_long_change_ranges);
        // A selection across a few lines well outside the viewport: what the strip is for is
        // saying *where in the file*, and a selection nobody can see from the code is the case
        // that makes the point.
        // ... and two bare carets above it, which the strip marks the same way: on a picture of a
        // file "where the person is" is one idea, and a caret with nothing selected is still where
        // they are. It is the case the first cut drew nothing at all for.
        uint32_t from = pyco::text::buffer_line_offset(page->code_long.editor.buffer, 96);
        uint32_t to = pyco::text::buffer_line_offset(page->code_long.editor.buffer, 101);
        uint32_t first_caret = pyco::text::buffer_line_offset(page->code_long.editor.buffer, 66);
        uint32_t second_caret = pyco::text::buffer_line_offset(page->code_long.editor.buffer, 74);
        pyco::text::caret_t carets[3] = {{.anchor = from, .head = to},
                                         {.anchor = first_caret, .head = first_caret},
                                         {.anchor = second_caret, .head = second_caret}};
        ui::code_view_t *views[] = {&page->code_long_small_view, &page->code_long_big_view, &page->code_long_wrapped_view};
        for (uint32_t index = 0; index < PYCO_COUNT_OF(views); index++)
        {
            ui::attach_code_view(&page->code_long, views[index]); // the same selection in each of its three views
            pyco::text::editor_set_carets(&page->code_long.editor, views[index]->carets, carets, PYCO_COUNT_OF(carets));
        }
    }
    if (page->kind == page_kind_t::editor_sections)
    {
        ui::_set_time(context, 1.0);
        ui::set_code_language(&page->code_sections, pyco::text::language_psl());
        ui::set_code_text(&page->code_sections,
                          string("@fragment\n"
                                 "float4 shade(float2 uv, texture2d<float> albedo)\n"
                                 "{\n"
                                 "    float3 color = sample(albedo, uv).rgb;\n"
                                 "    float3 light = lighting(uv);\n"
                                 "    return float4(color, 1.0);\n"
                                 "}\n"),
                          nullptr);
        ui::set_code_language(&page->code_peek, pyco::text::language_psl());
        ui::set_code_text(&page->code_peek,
                          string("float3 lighting(float2 uv)\n"
                                 "{\n"
                                 "    float3 key = float3(1.0, 0.96, 0.9);\n"
                                 "    return key * saturate(1.0 - length(uv));\n"
                                 "}\n"),
                          nullptr);
    }
    if (page->kind == page_kind_t::editor)
    {
        // The document, its fold, its markers and its carets, set before the first frame: what a
        // person would have typed and clicked. The time is pinned like every other page with a
        // caret in it, so the blink is solid and the picture is the same tomorrow.
        ui::_set_time(context, 1.0);
        ui::set_code_language(&page->code, pyco::text::language_psl());
        ui::set_code_text(&page->code,
                          string("// the shader's own vertex stage\n"
                                 "@vertex\n"
                                 "float4 main(float3 position, float2 uv)\n"
                                 "{\n"
                                 "    if (uv.x > 0.5)\n"
                                 "    {\n"
                                 "        position.y += 1.0;\n"
                                 "        position.z *= 2.0;\n"
                                 "    }\n"
                                 "    float4 clip = mul(view_projection, float4(position, 1.0));\n"
                                 "    return clip;\n"
                                 "}\n"
                                 "\n"
                                 "#define TAU 6.2831853\n"),
                          nullptr);
        page->code_changes = _publish_line_changes(&page->code, _EDITOR_CHANGES, PYCO_COUNT_OF(_EDITOR_CHANGES), page->code_change_ranges);
        ui::fold_code(&page->code, &page->code_view, 5, true); // the `if`'s block, with its chevron in the gutter
        pyco::text::caret_t carets[3] = {};
        uint32_t line_nine = pyco::text::buffer_line_offset(page->code.editor.buffer, 9);
        // The primary caret selects exactly `clip`, which is a word - so the view lights its other
        // occurrence on the line below as well, under the warning's squiggle. A selection wider
        // than one word is a phrase and lights nothing, which is what the find strip is for.
        carets[0] = {line_nine + 11, line_nine + 15, 0.0f};
        carets[1] = {pyco::text::buffer_line_offset(page->code.editor.buffer, 10) + 11, pyco::text::buffer_line_offset(page->code.editor.buffer, 10) + 11, 0.0f};
        // The third runs from the end of `}` across the blank line and into `#define`, which is
        // the only way a still picture shows a **selected line break**: a short block past the
        // last glyph of every line whose newline is in the range, and on the blank line a block
        // and nothing else - without it that line is drawn exactly as an unselected one.
        carets[2] = {pyco::text::buffer_line_offset(page->code.editor.buffer, 11) + 1, pyco::text::buffer_line_offset(page->code.editor.buffer, 13) + 8, 0.0f};
        ui::attach_code_view(&page->code, &page->code_view);
        pyco::text::editor_set_carets(&page->code.editor, page->code_view.carets, carets, PYCO_COUNT_OF(carets));
        // The provider: an error under `view_projection` on line 9 with a semantic `variable`
        // color on the same word - one run carrying both - and a warning under `clip` on line 10.
        page->code_provider.provider.user_data = &page->code_provider;
        page->code_provider.provider.analyse = _page_analyse;
        page->code_provider.provider.diagnostics = _page_diagnostics;
        page->code_provider.provider.tokens = _page_tokens;
        uint32_t line_ten = pyco::text::buffer_line_offset(page->code.editor.buffer, 10);
        page->code_provider.diagnostics[0] = {line_nine + 22, line_nine + 37, pyco::text::severity_t::error, string("view_projection is not declared"), {}};
        page->code_provider.diagnostics[1] = {line_ten + 11, line_ten + 15, pyco::text::severity_t::warning, string("clip is never read"), {}};
        page->code_provider.diagnostic_count = 2;
        page->code_provider.semantic[0] = {line_nine + 22, line_nine + 37, pyco::text::token_kind_t::variable, 0};
        page->code_provider.semantic_count = 1;
        ui::set_code_provider(&page->code, &page->code_provider.provider);
        ui::analyse_code(&page->code, 0.0, 0.0);   // the delay starts
        ui::analyse_code(&page->code, 100.0, 0.0); // and is over: the page's own frames run at a pinned time and would never reach it
        ui::set_code_language(&page->code_wrapped, pyco::text::language_psl());
        ui::set_code_text(&page->code_wrapped, string("float3 lighting = ambient + diffuse * shadow + specular * fresnel;\nfloat2 uv = coordinates;\n"), nullptr);
        ui::set_code_language(&page->code_readonly, pyco::text::language_psl());
        ui::set_code_text(&page->code_readonly, string("// generated - do not edit\nconst int count = 12;\nfloat weights[4];\n"), nullptr);
        ui::set_code_language(&page->code_disabled, pyco::text::language_psl());
        ui::set_code_text(&page->code_disabled, string("// unavailable\nfloat x = 0.0;\n"), nullptr);
        // The find document: a word that occurs several times, selected - which is what the strip
        // seeds its query from - with the caret left beside a bracket so the pair is boxed too.
        ui::set_code_language(&page->code_found, pyco::text::language_psl());
        ui::set_code_text(&page->code_found,
                          string("float2 warp(float2 uv)\n"
                                 "{\n"
                                 "    uv = uv * 2.0 - 1.0;\n"
                                 "\n"
                                 "    return uv * length(uv);\n"
                                 "}\n"),
                          nullptr);
        uint32_t warp = pyco::text::buffer_line_offset(page->code_found.editor.buffer, 0);
        ui::attach_code_view(&page->code_found, &page->code_found_view);
        pyco::text::editor_set_selection(&page->code_found.editor, page->code_found_view.carets, warp + 19, warp + 21); // the "uv" just inside the closing bracket
    }
    if (page->kind == page_kind_t::editor_layers)
    {
        // One document, one provider that answers all four, and a caret parked where the
        // completion list has something to say. The clock is the page's: the hover's dwell is
        // reached because `_run_page` moves the time on, never because the machine is slow.
        ui::_set_time(context, 1.0);
        ui::set_code_language(&page->code_layers, pyco::text::language_psl());
        // Long enough that the three layers land in three different places: the hover near the
        // top, the signature above the caret and the list below it. Three tooltips on one line
        // would be a picture of overlap rather than of what each of them is.
        ui::set_code_text(&page->code_layers,
                          string("// a provider answers what a lexer cannot know\n"
                                 "@fragment\n"
                                 "float4 main(float2 uv, float4 view_projection)\n"
                                 "{\n"
                                 "    float4 base = sample(albedo, uv);\n"
                                 "    float4 tint = float4(1.0, 1.0, 1.0, 1.0);\n"
                                 "\n"
                                 "    if (uv.x > 0.5)\n"
                                 "    {\n"
                                 "        base = base * tint;\n"
                                 "    }\n"
                                 "\n"
                                 "    return sam\n"
                                 "}\n"),
                          nullptr);
        page->layers_provider = {};
        page->layers_provider.provider.user_data = &page->layers_provider;
        page->layers_provider.provider.analyse = _page_analyse;
        page->layers_provider.provider.diagnostics = _page_diagnostics;
        page->layers_provider.provider.hover = _layers_hover;
        page->layers_provider.provider.completions = _layers_completions;
        page->layers_provider.provider.signature = _layers_signature;
        const pyco::text::buffer_t &layers_text = page->code_layers.editor.buffer;
        uint32_t line_four = pyco::text::buffer_line_offset(layers_text, 4);
        page->layers_provider.diagnostics[0] = {line_four + 25, line_four + 31, pyco::text::severity_t::warning, string("albedo is never written"), {}};
        page->layers_provider.diagnostic_count = 1;
        page->layers_provider.hover_line_begin = pyco::text::buffer_line_offset(layers_text, 2);
        page->layers_provider.hover_line_end = pyco::text::buffer_line_offset(layers_text, 3);
        page->layers_provider.hover_begin = page->layers_provider.hover_line_begin + 30;
        page->layers_provider.hover_end = page->layers_provider.hover_line_begin + 45;
        ui::set_code_provider(&page->code_layers, &page->layers_provider.provider);
        ui::analyse_code(&page->code_layers, 0.0, 0.0);
        ui::analyse_code(&page->code_layers, 100.0, 0.0);
        uint32_t tail = pyco::text::buffer_line_offset(page->code_layers.editor.buffer, 12) + 14; // after `sam`
        ui::attach_code_view(&page->code_layers, &page->code_layers_view);
        pyco::text::editor_set_selection(&page->code_layers.editor, page->code_layers_view.carets, tail, tail);
    }
    if (page->kind == page_kind_t::fields)
    {
        ui::_set_time(context, 1.0); // the caret blinks against the frame's time: a golden run drives it
        snprintf(page->field_text, sizeof(page->field_text), "pyco.dev");
        snprintf(page->field_focused, sizeof(page->field_focused), "selected");
        snprintf(page->field_password, sizeof(page->field_password), "hunter2");
        page->field_empty[0] = 0;
    }
    if (page->kind == page_kind_t::numbers)
    {
        ui::_set_time(context, 1.0);
        page->number = 1.5;
        page->vector = {1.0f, 0.0f, -2.5f};
        page->slider_value = 0.65f;
        page->range_low = 2.5f;
        page->range_high = 7.0f;
        snprintf(page->group_text, sizeof(page->group_text), "textures/brass");
        for (uint32_t index = 0; index < PYCO_COUNT_OF(page->states_number); index++)
        {
            page->states_number[index] = 1.5;
        }
    }
    if (page->kind == page_kind_t::menus)
    {
        page->format = 1;
        page->word_wrap = true;
    }
    if (page->kind == page_kind_t::dialogs)
    {
        // The dialog's dropdown and the checkbox beneath it, set here and not left to the menus page's setup: one
        // page_t serves every page, so a page sets each field it reads and holds alone and in any order
        page->format = 1;
        page->word_wrap = true;
    }
    if (page->kind == page_kind_t::drag || page->kind == page_kind_t::drag_tree)
    {
        ui::_set_time(context, 1.0);
        page->drag_tree.selection.length = 0;
        page->drag_tree.expanded.length = 0;
        page->drag_tree.default_expanded = true;
        page->drag_from = {};
        page->drop_at = {};
        page->staged_pointer = {};
    }
    if (page->kind == page_kind_t::tree)
    {
        ui::_set_time(context, 1.0);
        // Each backend runs the same page struct, so the trees are put back to a known state
        // rather than carrying the previous run's selection into the next picture.
        page->tree_main.selection.length = 0;
        page->tree_main.expanded.length = 0;
        page->tree_main.default_expanded = true;
        // A range of two with the anchor on the first of them. The gesture that builds one is
        // case 121's to prove; what only a picture can check is how it is drawn.
        page->tree_main.active = 3;
        ui::tree_select(&page->tree_main, 3);
        ui::tree_select(&page->tree_main, 4);
        ui::tree_expand(&page->tree_main, 5, false); // "textures" closed, so a shut expander is in the picture
        page->tree_filtered.selection.length = 0;
        page->tree_filtered.expanded.length = 0;
        page->tree_filtered.default_expanded = false; // the filter opens what it needs, and nothing else
        page->tree_rename.selection.length = 0;
        page->tree_rename.expanded.length = 0;
        page->tree_rename.default_expanded = true;
        page->tree_rename.active = 8;
        ui::tree_select(&page->tree_rename, 8);
        ui::tree_rename(&page->tree_rename, 8, "ui.md");
    }
    if (page->kind == page_kind_t::table)
    {
        // Each backend runs the same page struct, so the tables are put back to a known state.
        page->table_wide.selection.length = 0;
        page->table_wide.widths.length = 0;
        page->table_wide.sort_column = 2; // Kind, descending: the sort mark has to be in the picture
        page->table_wide.sort_descending = true;
        page->table_wide.anchor = 3;
        page->table_wide.active = 4;
        ui::table_select(&page->table_wide, 3);
        ui::table_select(&page->table_wide, 4);
        page->table_narrow.selection.length = 0;
        page->table_narrow.widths.length = 0;
    }
    if (page->kind == page_kind_t::grid)
    {
        // Each backend runs the same page struct, so the sheet is put back to a known state: the
        // column widths an app persists and reloads, the one row it made taller for the wrapped
        // note, the frozen leading column, and two selected ranges with the caret in the second -
        // so the picture carries both a washed range and the active cell's own outline.
        ui::clear_grid(&page->grid_sheet);
        page->grid_sheet = {};
        page->grid_sheet.allocator = page->allocator; // and the axes' own, since the staging resizes before the first grid_view propagates it
        page->grid_sheet.rows.allocator = page->allocator;
        page->grid_sheet.columns.allocator = page->allocator;
        page->grid_sheet.rows.count = GRID_PAGE_ROWS;
        page->grid_sheet.columns.count = GRID_PAGE_COLUMNS;
        page->grid_sheet.frozen_leading_columns = 1;
        static const float32_t WIDTHS[8] = {66.0f, 70.0f, 90.0f, 66.0f, 52.0f, 92.0f, 68.0f, 60.0f};
        for (uint32_t column = 0; column < PYCO_COUNT_OF(WIDTHS); column++)
        {
            ui::grid_axis_set_size(&page->grid_sheet.columns, column, WIDTHS[column]);
        }
        ui::grid_axis_set_size(&page->grid_sheet.rows, GRID_PAGE_WRAP_ROW, 48.0f);
        ui::grid_select(&page->grid_sheet, {2, 5, 1, 3});
        ui::grid_add_range(&page->grid_sheet, {6, 8, 6, 8});
        ui::grid_set_active(&page->grid_sheet, 6, 6);
    }
    if (page->kind == page_kind_t::grid_panes)
    {
        // The same: a split on both axes, and nothing else - the wheel below is what puts the
        // four quadrants in four different places, since a band's offset is the grid's own state
        // under the grid's own element ids and there is no door onto it but the gesture.
        ui::clear_grid(&page->grid_split);
        page->grid_split = {};
        page->grid_split.allocator = page->allocator;
        page->grid_split.rows.allocator = page->allocator;
        page->grid_split.columns.allocator = page->allocator;
        page->grid_split.rows.count = GRID_PANES_ROWS;
        page->grid_split.columns.count = GRID_PANES_COLUMNS;
        page->grid_split.columns.default_size = GRID_PANES_COLUMN_WIDTH;
        page->grid_split.frozen_leading_columns = 1;
        page->grid_split.split_row = GRID_PANES_SPLIT_ROW;
        ui::grid_set_active(&page->grid_split, 0, 0);
    }
    if (page->kind == page_kind_t::grid_editing)
    {
        // Each backend runs the same page struct, so both grids are put back to a known state -
        // and the **session is staged open**, since a headless run has no keyboard to type with.
        // `grid_begin_edit` is the door a Rename command would use, which is the same staging
        // every other page does for a layer it cannot open by hand.
        ui::clear_grid(&page->grid_plain);
        ui::clear_grid(&page->grid_formula);
        page->grid_plain = {};
        page->grid_formula = {};
        page->grid_plain.allocator = page->allocator;
        page->grid_formula.allocator = page->allocator;
        ui::grid_set_active(&page->grid_plain, 3, 1);
        ui::grid_select(&page->grid_plain, {2, 5, 1, 3}); // a block washed behind the editor
        // `in_place`, so the editor opens on the cell's own text with the caret at the end - the
        // value here is longer than its column, which is what puts the spill in the picture.
        ui::grid_begin_edit(&page->grid_plain, 3, 1, ui::grid_edit_start_t::in_place);
        ui::grid_set_active(&page->grid_formula, 2, 2);
        ui::grid_select(&page->grid_formula, {2, 3, 2, 3});
        snprintf(page->grid_formula_text, sizeof(page->grid_formula_text), "%s", "= sum(a1, b2) * 1.5");
        ui::grid_begin_edit(&page->grid_formula, 2, 2, ui::grid_edit_start_t::in_place);
    }
    if (page->kind == page_kind_t::nodes)
    {
        _make_nodes_page_tree(page);
    }
    if (page->kind == page_kind_t::properties)
    {
        // Each backend runs the same page struct, so the grids are put back to a known state
        // rather than carrying the previous run's collapse into the next picture.
        page->properties_main.collapsed.length = 0;
        page->properties_hovered.collapsed.length = 0;
        ui::collapse_property_group(&page->properties_main, "Material", true); // a shut group, so both chevrons are in the picture
        ui::collapse_property_group(&page->properties_hovered, "Material", true);
        snprintf(page->property_name, sizeof(page->property_name), "Terrain chunk");
        snprintf(page->property_notes, sizeof(page->property_notes), "Three lines tall,\nwhich is what makes\nthe row taller.");
        // What a divider drag would have left: the label column is the caller's, and both columns
        // follow it - which is the second thing this grid says that the first cannot.
        page->properties_hovered.label_width = 92.0f;
        page->property_mass = 2.4f;
        page->property_layer = 3;
        page->property_visible = true;
    }
    if (page->kind == page_kind_t::dock)
    {
        // Each backend runs the same page struct, so both trees are put back to a known shape
        // rather than carrying the previous run's layout into the next picture.
        ui::clear_dock(&page->dock_wide);
        ui::clear_dock(&page->dock_narrow);
        ui::dock_layout_node_t split[] = {
            {.depth = 0, .axis = ui::split_axis_t::columns, .ratio = 0.34f},
            {.depth = 1, .panel_count = 1, .selected = 1},
            {.depth = 1, .axis = ui::split_axis_t::rows, .ratio = 0.62f},
            {.depth = 2, .panel_count = 2, .selected = 2}, // two tabs, so the staged drag has a boundary to drop between
            {.depth = 2, .panel_count = 1, .selected = 3},
        };
        uint64_t placed[] = {1, 2, 4, 3};
        ui::set_dock_layout(&page->dock_wide, split, PYCO_COUNT_OF(split), placed, PYCO_COUNT_OF(placed));
        // The narrow one is one bar of five, with the *fourth* selected: what keeps it on the bar
        // is its priority, since a collapsing row folds the last declared first among equals.
        ui::dock_layout_node_t one[] = {{.depth = 0, .panel_count = 5, .selected = 4}};
        uint64_t all[] = {1, 2, 3, 4, 5};
        ui::set_dock_layout(&page->dock_narrow, one, PYCO_COUNT_OF(one), all, PYCO_COUNT_OF(all));
    }
    if (page->kind == page_kind_t::dock_detail)
    {
        // one bar of three, the second in front: each backend's run from the same known shape
        ui::clear_dock(&page->dock_detail);
        ui::dock_layout_node_t one[] = {{.depth = 0, .panel_count = 3, .selected = 2}};
        uint64_t all[] = {1, 2, 3};
        ui::set_dock_layout(&page->dock_detail, one, PYCO_COUNT_OF(one), all, PYCO_COUNT_OF(all));
    }
    if (page->kind == page_kind_t::panes)
    {
        page->sidebar = 150.0f;
        page->log_height = 70.0f;
        page->thirds = 1.0f / 3.0f;
    }
    if (page->kind == page_kind_t::dates)
    {
        ui::_set_time(context, 1.0);
        page->due = date_time(2026, 9, 18, 9, 30);
        page->span_start = date(2026, 9, 7);
        page->span_end = date(2026, 9, 21);
        page->month_page = date(2026, 9, 18);
    }
    if (page->kind == page_kind_t::drop_fields || page->kind == page_kind_t::drop_fields_drag || page->kind == page_kind_t::drop_fields_text)
    {
        // Put back at every run's first frame: a staged press picks a row and a second backend
        // started from the first one's pick would be a different picture. The clock stands still,
        // at the instant a field's caret was placed - the half of its blink it shows in, which is
        // what makes its absence on the text page mean something.
        ui::_set_time(context, 1.0);
        page->reference_albedo = 1;
        page->reference_normal = 0;
        page->reference_sound = 3;
        page->reference_missing = DROP_FIELDS_GONE;
        page->reference_mixed = 1;
        page->reference_locked = 2;
        page->reference_picked = 12;
        snprintf(page->drop_path, sizeof(page->drop_path), "renders/frame.png");
        snprintf(page->drop_name, sizeof(page->drop_name), "Brick wall");
        page->drop_gain = 1.5;
        page->drag_from = {};
        page->drop_at = {};
        page->staged_pointer = {};
    }
    if (page->kind == page_kind_t::tiles || page->kind == page_kind_t::tiles_marquee || page->kind == page_kind_t::tiles_drag)
    {
        // Put back at every run's first frame: a staged marquee selects, and a second backend
        // started from the first one's selection would be a different picture. The clock stands
        // still at the instant the rename's caret was placed - the half of its blink it shows in.
        ui::_set_time(context, 1.0);
        ui::clear_tile_view(&page->tiles);
        page->tiles.allocator = page->allocator;
        if (page->kind != page_kind_t::tiles_marquee)
        {
            ui::tile_view_select(&page->tiles, 2, false);
            ui::tile_view_select(&page->tiles, 8, true);
            ui::tile_view_select(&page->tiles, 3, true); // the last selected is where the cursor is
        }
        page->drag_from = {};
        page->drop_at = {};
        page->staged_pointer = {};
    }
    if (page->kind == page_kind_t::diagram || page->kind == page_kind_t::diagram_marquee || page->kind == page_kind_t::diagram_move || page->kind == page_kind_t::diagram_detail ||
        page->kind == page_kind_t::diagram_guides)
    {
        // Put back at every run's first frame: a staged marquee selects and a staged drag moves,
        // and a second backend started from the first one's graph would be another picture. The
        // clock stands still, as on every page with a caret in it.
        ui::_set_time(context, 1.0);
        _diagram_page_build(page);
        page->drag_from = {};
        page->drop_at = {};
        page->staged_pointer = {};
    }
    if (page->kind == page_kind_t::diagram_separated || page->kind == page_kind_t::diagram_joined)
    {
        // put back at every run's first frame: a staged move moves, and a second backend started from
        // the first one's graph would be another picture
        ui::_set_time(context, 1.0);
        _diagram_separated_build(page);
        page->drag_from = {};
        page->drop_at = {};
        page->staged_pointer = {};
    }
    if (page->kind == page_kind_t::diagram_substance || page->kind == page_kind_t::diagram_blueprint || page->kind == page_kind_t::diagram_schematic)
    {
        ui::_set_time(context, 1.0); // as the diagram pages: put back at every run's first frame, the clock standing
        _diagram_looks_build(page);
        page->drag_from = {};
        page->drop_at = {};
        page->staged_pointer = {};
    }
    if (page->kind == page_kind_t::diagram_flowchart)
    {
        ui::_set_time(context, 1.0); // as the diagram pages: put back at every run's first frame, the clock standing
        _diagram_flowchart_build(page);
        page->drag_from = {};
        page->drop_at = {};
        page->staged_pointer = {};
    }
    if (page->kind == page_kind_t::diagram_light)
    {
        ui::_set_time(context, 1.0);
        _diagram_wires_build(page);
        page->diagram_lines.zoom = 0.75f;
        page->drag_from = {};
        page->drop_at = {};
        page->staged_pointer = {};
    }
    if (page->kind == page_kind_t::diagram_routed)
    {
        ui::_set_time(context, 1.0); // as the diagram pages: put back at every run's first frame, the clock standing
        _diagram_routed_build(page);
        page->drag_from = {};
        page->drop_at = {};
        page->staged_pointer = {};
    }
    if (page->kind == page_kind_t::diagram_flow)
    {
        ui::_set_time(context, 1.0); // as the diagram pages: put back at every run's first frame, the clock standing
        _diagram_flow_build(page);
        page->drag_from = {};
        page->drop_at = {};
        page->staged_pointer = {};
        page->resting = false; // its flows moving again: run B stops them once it has named them
    }
    if (page->kind == page_kind_t::diagram_runs)
    {
        ui::_set_time(context, 1.0); // as the diagram pages: put back at every run's first frame, the clock standing
        _diagram_runs_build(page);
        page->drag_from = {};
        page->drop_at = {};
        page->staged_pointer = {};
    }
    if (page->kind == page_kind_t::diagram_wires || page->kind == page_kind_t::diagram_gathered || page->kind == page_kind_t::diagram_connect)
    {
        ui::_set_time(context, 1.0); // as the diagram pages: put back at every run's first frame, the clock standing
        _diagram_wires_build(page);
        page->drag_from = {};
        page->drop_at = {};
        page->staged_pointer = {};
    }
    if (page->kind == page_kind_t::clocks)
    {
        // The clock pinned, as on every page that draws by it, and everything the staging moves
        // put back: a second backend started from the first one's state would be another picture.
        ui::_set_time(context, 1.0);
        snprintf(page->clocks_text, sizeof(page->clocks_text), "Held, with its caret");
        page->hover_at = {};
        page->staged_pointer = {};
        page->resting = false;
        page->pulse_still = false;
    }
    if (page->kind == page_kind_t::pickers)
    {
        ui::_set_time(context, 1.0);
        page->picked = color_rgb8(0x4c, 0x8b, 0xf5, 0xd0);
        page->picked_before = color_rgb8(0xe5, 0x39, 0x35);
        page->field_color = color_rgb8(0x43, 0xa0, 0x47, 0x99);
        snprintf(page->combo_text, sizeof(page->combo_text), "br"); // what the list is filtered by
    }
    if (page->kind == page_kind_t::text_areas)
    {
        ui::_set_time(context, 1.0);
        snprintf(page->area_text, sizeof(page->area_text),
                 "A value taller than the rows it was given.\nThe core scrolls it, so the thumb is the core's.\nA line long enough that it has to be broken somewhere.\nThe fourth.\nThe fifth.");
        snprintf(page->area_focused, sizeof(page->area_focused), "The selection runs\nacross the lines,\nbreaks included.");
        snprintf(page->area_growing, sizeof(page->area_growing), "Grown to the two rows its content wraps into.");
        snprintf(page->code_snippet, sizeof(page->code_snippet), "float3 tint = base * gain;\nreturn saturate(tint);");
    }
    for (uint32_t frame_index = 0; frame_index <= frames; frame_index++)
    {
        // **The double**: the page declared once more past its last frame -
        // an index no staging below names - where its context said it needs no frame. (The game
        // page was left out of it by name until its pulse asked: a bar under its
        // threshold asks for every frame it is drawn in, so the page is not at rest and is not
        // asked here, and the runs after the picture are where it is.)
        if (frame_index == frames && !_double_begin(context, 1.0 / 60.0))
        {
            break;
        }
        if (page->kind == page_kind_t::motion || page->kind == page_kind_t::ramp)
        {
            // Before `begin`, which is where the frame's delta is measured. A fixed start and an
            // exact sixtieth a frame, seven frames of them. **A leg takes nothing of the frame it
            // begins in**, so what the page pictures is counted from the frame
            // after: a ramp begun in frame 1 has had five sixtieths of travel by the last frame,
            // frames 2 to 6 - 0.083 s, a little past half of the 0.09 s a control's state ramp
            // takes - and the layer, opened in frame 1 and running from that frame's `end`, the
            // same five, just under half of the 0.18 s its entrance takes. Both are mid-flight,
            // which is the whole point of the page. The run was six frames while a leg took the
            // delta of the frame it began in; with seven every panel is at the phase it was
            // written to picture, and the golden is the one recorded then.
            ui::_set_time(context, 1.0 + (float64_t)frame_index / 60.0);
        }
        ui::builder_t frame = ui::begin(context);
        bool wrapped = page->wrap.zoom != 0.0f;
        if (wrapped)
        {
            bool before_last = page->wrap.from != 0.0f && frame_index + 1 < frames;
            ui::begin_box(frame, {.width = ui::fixed(page->size.x),
                                  .height = ui::fixed(page->size.y),
                                  .position = page->wrap.moved ? ui::position_t::absolute : ui::position_t::flow,
                                  .offset = page->wrap.moved ? page->wrap.offset : vector2_t{},
                                  .zoom = before_last ? page->wrap.from : page->wrap.zoom});
        }
        _declare_any(context, frame, page, frame_index);
        if (wrapped)
        {
            ui::end_box(frame);
        }
        if (page->kind == page_kind_t::dock)
        {
            // A tab drag, which no forced state can stand in for. The points come from the
            // rectangles the page recorded last frame, so the staging follows the layout rather
            // than a pair of numbers that drift the moment a token changes; the events are queued
            // after the declaration and resolved at the next begin, like every other staged one.
            if (frame_index == 3 && page->drag_from.x > 0.0f)
            {
                _queue_pointer(context, page->drag_from.x, page->drag_from.y, false, &page->staged_pointer);
                _queue_pointer(context, page->drag_from.x, page->drag_from.y, true, &page->staged_pointer);
            }
            else if (frame_index >= 4 && page->drop_at.x > 0.0f)
            {
                _queue_pointer(context, page->drop_at.x, page->drop_at.y, false, &page->staged_pointer);
            }
        }
        if ((page->kind == page_kind_t::drag || page->kind == page_kind_t::drag_tree) && page->drag_from.x > 0.0f && page->drop_at.x > 0.0f)
        {
            // The press on a frame of its own, the travel past the threshold on the next, and the
            // pointer held there for every frame after: a payload drag in flight when the picture
            // is taken. The chip's drag carries the platform's copy key, since a copy is what puts
            // a badge on the image; the tree's is the bare move a row's drag is.
            uint32_t keys = page->kind == page_kind_t::drag ? DRAG_PAGE_COPY_KEYS : 0;
            if (frame_index == 1)
            {
                _queue_pointer(context, page->drag_from.x, page->drag_from.y, false, &page->staged_pointer, keys);
                _queue_pointer(context, page->drag_from.x, page->drag_from.y, true, &page->staged_pointer, keys);
            }
            else if (frame_index >= 2)
            {
                _queue_pointer(context, page->drop_at.x, page->drop_at.y, false, &page->staged_pointer, keys);
            }
        }
        if (page->kind == page_kind_t::drop_fields && page->drag_from.x > 0.0f)
        {
            // The picker, staged: a press and a release on the field's leading slot, which is its
            // door; it opens at the end of the frame that sees them and is declared from the one
            // after, where its search takes the keyboard - and then "ti" is typed into it.
            if (frame_index == 1)
            {
                _queue_pointer(context, page->drag_from.x, page->drag_from.y, false, &page->staged_pointer);
                _queue_pointer(context, page->drag_from.x, page->drag_from.y, true, &page->staged_pointer);
            }
            else if (frame_index == 2)
            {
                _queue_release(context, page->drag_from.x, page->drag_from.y); // on a frame of its own
            }
            else if (frame_index == 4)
            {
                application::event_t typed = {};
                typed.type = application::event_type_t::text_input;
                typed.text = "ti";
                ui::_queue_event(context, typed);
            }
        }
        if (page->kind == page_kind_t::game_carry && page->drag_from.x > 0.0f)
        {
            // Carried by the keyboard, with real key events: Enter on the star's slot, which the
            // cursor was put on the frame before, picks it up - a pick-up is answered at the end
            // of the frame that asks - and then Tab, one a frame, until the cursor has carried it
            // onto the slot that takes it. "Until it is there" and not a count of four: the tab
            // order between the two is the page's layout, and a count would be a second copy of it.
            application::event_t key = {};
            key.type = application::event_type_t::key_down;
            if (frame_index == 2)
            {
                key.key = application::key_t::enter;
                key.chord_key = key.key; // a US layout's
                ui::_queue_event(context, key);
            }
            else if (frame_index >= 4 && !page->game.carry_arrived)
            {
                key.key = application::key_t::tab;
                key.chord_key = key.key; // a US layout's
                ui::_queue_event(context, key);
            }
        }
        if (page->kind == page_kind_t::diagram_wires && page->drop_at.x > 0.0f && frame_index >= 3)
        {
            _queue_pointer(context, page->drop_at.x, page->drop_at.y, false, &page->staged_pointer); // at rest on the dashed wire: hovered
        }
        if ((page->kind == page_kind_t::diagram_marquee || page->kind == page_kind_t::diagram_move || page->kind == page_kind_t::diagram_guides || page->kind == page_kind_t::diagram_connect ||
             page->kind == page_kind_t::diagram_separated ||
             page->kind == page_kind_t::diagram_joined) &&
            page->drag_from.x > 0.0f && page->drop_at.x > 0.0f)
        {
            // The diagram's own staging, two frames later than the drags': the view declares its
            // nodes from its second frame, so a press is aimed only from the third - the press on
            // a frame of its own, the travel on the next, the pointer held after.
            if (frame_index == 3)
            {
                _queue_pointer(context, page->drag_from.x, page->drag_from.y, false, &page->staged_pointer);
                _queue_pointer(context, page->drag_from.x, page->drag_from.y, true, &page->staged_pointer);
            }
            else if (frame_index >= 4)
            {
                _queue_pointer(context, page->drop_at.x, page->drop_at.y, false, &page->staged_pointer);
            }
        }
        if ((page->kind == page_kind_t::game_drag || page->kind == page_kind_t::drop_fields_drag || page->kind == page_kind_t::drop_fields_text || page->kind == page_kind_t::tiles_marquee || page->kind == page_kind_t::tiles_drag) &&
            page->drag_from.x > 0.0f && page->drop_at.x > 0.0f)
        {
            // A payload drag in flight when the picture is taken, staged as the drag page's is:
            // the press on a frame of its own, the travel on the next, the pointer held after.
            if (frame_index == 1)
            {
                _queue_pointer(context, page->drag_from.x, page->drag_from.y, false, &page->staged_pointer);
                _queue_pointer(context, page->drag_from.x, page->drag_from.y, true, &page->staged_pointer);
            }
            else if (frame_index >= 2)
            {
                _queue_pointer(context, page->drop_at.x, page->drop_at.y, false, &page->staged_pointer);
            }
        }
        if (page->kind == page_kind_t::grid_panes && frame_index == 1)
        {
            // A real wheel over the **bottom-right** pane, which is the one carrying both tracks:
            // the last band that scrolls on an axis is the one that grows into whatever the fixed
            // bands leave. One event moves that pane on both axes, and the band link is what
            // moves the pane beside it with it - the top-right follows in columns, the pinned
            // column stays pinned in both, and the top rows keep their own place. The wheel is
            // the only door onto a band's offset and that is right: the panes are the grid's own
            // elements under the grid's own ids, and the gesture is what the picture is of.
            //
            // Positive x is rightwards and **negative y is downwards**, because the OS reports a
            // notch rolled away from the person as positive y and the two axes therefore carry
            // opposite conventions - which is exactly why the core turns each delta into travel
            // before it does anything with it.
            application::event_t wheel = {};
            wheel.type = application::event_type_t::mouse_wheel;
            wheel.x = 420.0f;
            wheel.y = 350.0f;
            wheel.delta_x = 6.0f;  // three whole columns at 96 points each
            wheel.delta_y = -5.0f; // ten whole rows at the theme's control height
            ui::_queue_event(context, wheel);
        }
        if (page->kind == page_kind_t::editor_layers)
        {
            // A real pointer resting on a real word, and the clock moved past the dwell - which is
            // the only honest way to picture a hover, since the delay is what the component is for.
            if (frame_index == 2)
            {
                _queue_pointer(context, page->hover_at.x, page->hover_at.y, false, &page->staged_pointer);
            }
            else if (frame_index >= 3)
            {
                ui::_set_time(context, 2.0); // past ui::HOVER_DELAY, and pinned there for every frame after
                _queue_pointer(context, page->hover_at.x, page->hover_at.y, false, &page->staged_pointer);
            }
        }
        if (page->kind == page_kind_t::gradients)
        {
            // A real click on the first editor's middle stop, the press and the release on frames of
            // their own: the selection, its two diamonds and the stop row's values are what a click
            // leaves, and a click is the only door onto an editor's selection. Frame 2 and not 1,
            // since the mark's place is read off the frame before, which frame 1's declaration has
            // not solved yet.
            if (frame_index == 2 && page->drag_from.x > 0.0f)
            {
                _queue_pointer(context, page->drag_from.x, page->drag_from.y, false, &page->staged_pointer);
                _queue_pointer(context, page->drag_from.x, page->drag_from.y, true, &page->staged_pointer);
            }
            else if (frame_index == 3 && page->drag_from.x > 0.0f)
            {
                _queue_release(context, page->drag_from.x, page->drag_from.y);
            }
        }
        if (page->kind == page_kind_t::levels)
        {
            // A real press on the black handle and a real travel, so what the picture shows is a
            // handle a gesture put there and the three fields agreeing with it - which is the one
            // thing about "two doors on one number" that only a picture checks.
            // Frame 3 and not frame 1: the press point is read off the handle's solved rectangle,
            // and `element_result` answers with **last** frame's solve - so frame 0 declares,
            // frame 1 solves, frame 2's declaration is the first that can read a rectangle back,
            // and the press is staged from frame 3. The guards are the dock page's: a point that
            // has not been read yet stages nothing rather than a press at (0, 0), which would land
            // on nothing at all and quietly lose the picture its subject.
            if (frame_index == 3 && page->drag_from.x > 0.0f)
            {
                _queue_pointer(context, page->drag_from.x, page->drag_from.y, false, &page->staged_pointer);
                _queue_pointer(context, page->drag_from.x, page->drag_from.y, true, &page->staged_pointer);
            }
            else if (frame_index >= 4 && page->drop_at.x > 0.0f)
            {
                _queue_pointer(context, page->drop_at.x, page->drop_at.y, false, &page->staged_pointer);
            }
        }
        if (page->kind == page_kind_t::canvas)
        {
            // A guide dragged out of the top ruler by a real pointer: the press on the ruler, the
            // travel into the view on a frame of its own, and the release on another - the frame of
            // a release has no pointer in it, so where the guide lands is decided by the travel.
            if (frame_index == 2 && page->drag_from.x > 0.0f)
            {
                _queue_pointer(context, page->drag_from.x, page->drag_from.y, false, &page->staged_pointer);
                _queue_pointer(context, page->drag_from.x, page->drag_from.y, true, &page->staged_pointer);
            }
            else if (frame_index == 3 && page->drop_at.x > 0.0f)
            {
                _queue_pointer(context, page->drop_at.x, page->drop_at.y, false, &page->staged_pointer);
            }
            else if (frame_index == 4 && page->drop_at.x > 0.0f)
            {
                _queue_release(context, page->drop_at.x, page->drop_at.y);
            }
        }
        if (page->kind == page_kind_t::waveform && frame_index >= 1 && page->hover_at.x > 0.0f)
        {
            // A real pointer resting over the zoomed view's lanes: its hairline in the ruler, on the
            // device column the pointer is in, is drawn only while one is there.
            _queue_pointer(context, page->hover_at.x, page->hover_at.y, false, &page->staged_pointer);
        }
        if (page->kind == page_kind_t::clocks)
        {
            // A real pointer put on the anchor once, after the frame that solved it, and left
            // there: the dwell begins in the frame that resolves it, and the clock is then moved
            // past the delay and pinned - to a time a whole blink and a tenth after the caret was
            // placed, the half of the blink it shows in. Nothing is queued again: the pointer is
            // where it was put, which is what run A carries on from.
            if (frame_index == 1 && page->hover_at.x > 0.0f)
            {
                _queue_pointer(context, page->hover_at.x, page->hover_at.y, false, &page->staged_pointer);
            }
            else if (frame_index >= 2)
            {
                ui::_set_time(context, 1.0 + 1.06 + 0.1); // BLINK_PERIOD (components/internal.h) and a tenth: past the tooltip's 0.4, with the caret showing
            }
        }
        if (page->kind == page_kind_t::curves)
        {
            // Two things a headless run has no hand for: the read-out, which draws only while the
            // pointer is in the plot, and the field's layer, staged open from where a press on its
            // thumbnail would have opened it.
            if (frame_index >= 1)
            {
                _queue_pointer(context, page->hover_at.x, page->hover_at.y, false, &page->staged_pointer);
            }
        }
        if (page->kind == page_kind_t::inspector)
        {
            if (frame_index == 0)
            {
                ui::show_inspector(context, true);
                application::event_t chord = {};
                chord.type = application::event_type_t::key_down;
                chord.key = application::key_t::f12;
                chord.chord_key = chord.key;                   // a US layout's
                chord.modifiers = application::MODIFIER_SHIFT; // the shortcut's pick variant
                ui::_queue_event(context, chord);
            }
            else if (frame_index == 1)
            {
                _queue_pointer(context, page->hover_at.x, page->hover_at.y, false); // over the target
                _queue_pointer(context, page->hover_at.x, page->hover_at.y, true);
            }
        }
        // Only the two pages that have a scroll container of their own stage an offset in it. Said
        // as the list of who does rather than the list of who does not: written the other way
        // round every page added since has had to remember to exclude itself, and a page that
        // forgot would write scroll state for id 0.
        if (frame_index == 0 && (page->kind == page_kind_t::render || page->kind == page_kind_t::text))
        {
            ui::_scroll_state_t *scroll = (ui::_scroll_state_t *)ui::write_state(frame, page->scroll_id, ui::_scroll_kind(context));
            if (scroll) // asked: nothing is refused here, and a lost write shows as a page off its golden
            {
                scroll->x = page->kind == page_kind_t::text ? 0.0 : 40.0;
                scroll->y = page->kind == page_kind_t::text ? 30.0 : 70.0;
            }
        }
        if (frame_index == 1 && (page->kind == page_kind_t::components || page->kind == page_kind_t::fields || page->kind == page_kind_t::text_areas))
        {
            application::event_t select_all = {}; // the whole value selected, so the selection is in the picture
            select_all.type = application::event_type_t::key_down;
            select_all.key = application::key_t::a;
            select_all.chord_key = select_all.key; // a US layout's
#if defined(__APPLE__)
            select_all.modifiers = application::MODIFIER_SUPER;
#else
            select_all.modifiers = application::MODIFIER_CONTROL;
#endif
            ui::_queue_event(context, select_all);
        }
        ui::end(frame);
        if (frame_index == frames)
        {
            _double_end(context);
        }
    }
}

// ---- the two runs after the picture ----------------------------------------
// The double asks the invariant of one frame, at the clock the golden was drawn at. The runs ask
// it of a page **carried on**: after its picture is taken, with the context it was drawn with,
// the page declared as its last frame declared it and its staging done - nothing queued again,
// the pointer where the staging left it, the field that had the keyboard keeping it. Motion on,
// as an app has it. On the software backend alone: what asks and when is the core's and the
// components', and the two backends emit one buffer.
//
// **Run A, the invariant under a moving clock**: three seconds, the clock a sixtieth a frame. A
// frame the context asked for is drawn; every frame it did not is a double, compared byte for byte
// with the frame before it - which is the last frame drawn, or a double that was it again. The
// inspector's band is left out of the comparison and counted: it draws its own frame's number and
// its phases' timings, and asks one frame and no more. **A pulse is stopped
// for it**: a bar under its threshold asks for every frame it is drawn in, so on a page that draws
// one every frame is asked for and the invariant would be asked of nothing else there - the
// caret, the tooltip's dwell and the sprites beside it on the clocks page. Run B names the pulse.
//
// **Run B, the reverse**: the pointer taken out of the window, the keyboard dropped and a drag
// cancelled, and the page carried on the frames it asks for alone, each at its time, until it
// asks for none - within two seconds of driven clock, or it fails with its asker, the asker's line
// and its terms. What animates on a page by design is named by the asker's line, the page's own
// record of where it declared it, and then stopped, and the page carried again from there: so a
// pulse is never a reason anything else on its page may go on asking.
struct runs_t
{
    uint32_t pages;     // pages both runs were asked of
    uint32_t drawn;     // run A: frames the context asked for, and drew
    uint32_t doubled;   // run A: frames it had not, each the frame before again
    uint32_t inspector; // run A: of those, compared with the inspector's band left out
    uint32_t repacked;  // run A: passed over for an atlas repack between the two
    uint32_t rested;    // run B: pages at rest within two seconds
    uint32_t stopped;   // run B: ... once what animates on them by design was stopped
    float64_t slowest;  // run B: the longest any page took to come to rest, driven seconds
};
static runs_t g_runs;
constexpr uint32_t RUN_A_FRAMES = 180;  // three seconds a sixtieth at a time
constexpr float64_t RUN_B_LIMIT = 2.0;  // driven seconds a page has to come to rest in
constexpr uint32_t INSPECTOR_BAND = 3u; // a primitive's band index: the inspector's, which `_emit` gives its roots

// The frame just ended against the frame before it, the inspector's band left out: the tables a
// renderer reads, as plain bytes but for the image slots, which hold a handle and an address.
static bool _runs_same(const ui::_context_t *state, char *found, size_t size, bool *inspector)
{
    const ui::_frame_t *now = &state->frames[state->frame & 1];
    const ui::_frame_t *was = &state->frames[(state->frame + 1) & 1];
    uint32_t before = 0;
    uint32_t after = 0;
    for (;;)
    {
        while (before < was->primitive_count && ui::_primitive_band(was->primitives[before]) == INSPECTOR_BAND)
        {
            before++;
            *inspector = true;
        }
        while (after < now->primitive_count && ui::_primitive_band(now->primitives[after]) == INSPECTOR_BAND)
        {
            after++;
            *inspector = true;
        }
        if (before == was->primitive_count || after == now->primitive_count)
        {
            break;
        }
        if (memcmp(&was->primitives[before], &now->primitives[after], sizeof(ui::_primitive_t)) != 0)
        {
            snprintf(found, size, "primitive %u of %u is not the one before's", after, now->primitive_count);
            return false;
        }
        before++;
        after++;
    }
    if (before != was->primitive_count || after != now->primitive_count)
    {
        snprintf(found, size, "%u primitive(s) in the frame before and %u in this one, the inspector's left out", was->primitive_count, now->primitive_count);
        return false;
    }
    bool same = _double_table("clip(s)", was->clips, was->clip_count, now->clips, now->clip_count) && _double_table("transform(s)", was->transforms, was->transform_count, now->transforms, now->transform_count) &&
                _double_table("gradient record(s)", was->gradients, was->gradient_count, now->gradients, now->gradient_count);
    if (!same)
    {
        snprintf(found, size, "%s", g_double.found);
        g_double.found[0] = 0;
        return false;
    }
    if (was->image_count != now->image_count)
    {
        snprintf(found, size, "%u image slot(s) in the frame before and %u in this one", was->image_count, now->image_count);
        return false;
    }
    for (uint32_t index = 0; index < now->image_count; index++)
    {
        if (was->images[index].surface != now->images[index].surface)
        {
            snprintf(found, size, "image slot %u of %u is not the one before's", index, now->image_count);
            return false;
        }
    }
    return true;
}

static void _run_unasked(runner_t *runner, const char *name, ui::context_t context, page_t *page)
{
    ui::_context_t *state = ui::_context(context);
    uint32_t index = _page_frames(page);
    ui::set_motion_scale(context, 1.0f);
    page->pulse_still = true;
    for (uint32_t step = 0; step < RUN_A_FRAMES; step++)
    {
        const ui::_frame_request_t *asked = ui::_frame_asked(context);
        float64_t now = state->time + 1.0 / 60.0;
        bool wanted = asked->asked && asked->by <= now;
        uint32_t repacks = text::_repack_count(ui::text_context(context));
        ui::_set_time(context, now);
        ui::builder_t frame = ui::begin(context);
        _declare_any(context, frame, page, index);
        ui::end(frame);
        if (wanted)
        {
            g_runs.drawn++;
            continue;
        }
        if (text::_repack_count(ui::text_context(context)) != repacks)
        {
            g_runs.repacked++;
            continue;
        }
        g_runs.doubled++;
        char found[512] = {};
        bool inspector = false;
        if (!_runs_same(state, found, sizeof(found), &inspector))
        {
            char message[1024];
            snprintf(message, sizeof(message), "%s, in a frame the context had said it did not need (%.4f s into the run)", found, (float64_t)(step + 1) / 60.0);
            char case_name[256];
            snprintf(case_name, sizeof(case_name), "%s (run A)", name);
            _fail(runner, case_name, message);
            break;
        }
        g_runs.inspector += inspector ? 1 : 0;
    }
    page->pulse_still = false; // back for run B, which names it
}

// Whether what a page asks for is what animates on it by design: its asker's line is one the page
// recorded where it declared one. A build that records no lines (NDEBUG) names it by the page.
static bool _by_design(const page_t *page, const ui::_frame_request_t *asked)
{
    if (!page->animates)
    {
        return false;
    }
    const ui::source_t named[3] = {page->pulse_source, page->loop_source, page->flow_source};
    for (uint32_t index = 0; index < 3; index++)
    {
        if (!named[index].file && !asked->source.file)
        {
            return true;
        }
        if (named[index].file && asked->source.file && named[index].line == asked->source.line && strcmp(named[index].file, asked->source.file) == 0)
        {
            return true;
        }
    }
    return false;
}

static void _run_rest(runner_t *runner, const char *name, ui::context_t context, page_t *page)
{
    ui::_context_t *state = ui::_context(context);
    uint32_t index = _page_frames(page);
    application::event_t left = {};
    left.type = application::event_type_t::window_mouse_left;
    ui::_queue_event(context, left);
    float64_t start = state->time;
    bool first = true;
    page->resting = false;
    for (;;)
    {
        // The first frame comes for the event and the two requests; after it, only the frames
        // the context asks for, each at its time and never sooner than a frame after the last.
        if (!first)
        {
            const ui::_frame_request_t *asked = ui::_frame_asked(context);
            if (!asked->asked)
            {
                break;
            }
            float64_t at = maximum(asked->by, state->time + 1.0 / 60.0);
            if (at - start > RUN_B_LIMIT)
            {
                if (!page->resting && _by_design(page, asked))
                {
                    page->resting = true; // named, and stopped: the page is carried again from here
                    g_runs.stopped++;
                    start = state->time;
                    at = state->time + 1.0 / 60.0;
                }
                else
                {
                    char message[1024];
                    snprintf(message, sizeof(message), "not at rest within %.1f s of driven clock: asked for by \"%s\" from %s:%u, terms 0x%x", RUN_B_LIMIT, asked->asker ? asked->asker : "-",
                             asked->source.file ? asked->source.file : "-", asked->source.line, asked->terms);
                    char case_name[256];
                    snprintf(case_name, sizeof(case_name), "%s (run B)", name);
                    _fail(runner, case_name, message);
                    page->resting = false;
                    return;
                }
            }
            ui::_set_time(context, at);
        }
        else
        {
            ui::_set_time(context, state->time + 1.0 / 60.0);
        }
        ui::builder_t frame = ui::begin(context);
        if (first)
        {
            ui::focus(frame, 0, ui::focus_reason_t::pointer); // the keyboard dropped
            ui::drag_cancel(frame);                           // a drag in flight put down
        }
        _declare_any(context, frame, page, index);
        ui::end(frame);
        first = false;
    }
    g_runs.rested++;
    g_runs.slowest = maximum(g_runs.slowest, state->time - start);
    page->resting = false;
}

// ---- comparing --------------------------------------------------------------------------

static bool _compare(runner_t *runner, const char *name, const char *backend, const image_t &actual, uint32_t tolerance, float32_t differing_fraction)
{
    if (runner->tolerance_set)
    {
        tolerance = runner->tolerance; // --tolerance: every page held to it, none of its pixels allowed past
        differing_fraction = 0.0f;
    }
    char golden_path[filesystem::MAXIMUM_PATH];
    snprintf(golden_path, sizeof(golden_path), "%s/%s.%s.png", runner->golden_directory, name, backend);
    char case_name[256];
    snprintf(case_name, sizeof(case_name), "%s (%s)", name, backend);
    if (runner->update)
    {
        if (!image_save_png(actual, golden_path))
        {
            _fail(runner, case_name, error());
            return false;
        }
        printf("updated %s\n", golden_path);
        runner->passed++;
        return true;
    }
    image_t golden = {};
    if (!image_load(&golden, allocator_default(), golden_path))
    {
        // A page with no golden yet is written where a failing case's picture goes, so the first
        // recording can be looked at before it is made - the rule for every golden, and for the
        // first one most of all, since nothing yet says what it should look like.
        char actual_path[filesystem::MAXIMUM_PATH];
        snprintf(actual_path, sizeof(actual_path), "%s/%s.%s.actual.png", runner->golden_directory, name, backend);
        image_save_png(actual, actual_path);
        char message[1024];
        snprintf(message, sizeof(message), "no golden file - the picture is in %s: look at it, then record it with --update --page %s", actual_path, name);
        _fail(runner, case_name, message);
        return false;
    }
    bool ok = golden.width == actual.width && golden.height == actual.height;
    uint32_t differing = 0;
    uint32_t worst = 0; // the largest difference of a channel anywhere, within the tolerance or not
    image_t diff = {};
    if (ok)
    {
        diff.width = actual.width;
        diff.height = actual.height;
        diff.allocator = allocator_default();
        diff.pixels = (uint8_t *)allocate_zeroed(diff.allocator, (size_t)diff.width * diff.height * 4);
        for (size_t pixel_index = 0; pixel_index < (size_t)actual.width * actual.height; pixel_index++)
        {
            uint32_t largest = 0;
            for (uint32_t channel = 0; channel < 4; channel++)
            {
                int32_t delta = (int32_t)actual.pixels[pixel_index * 4 + channel] - (int32_t)golden.pixels[pixel_index * 4 + channel];
                largest = maximum(largest, (uint32_t)(delta < 0 ? -delta : delta));
            }
            bool differs = largest > tolerance;
            differing += differs ? 1 : 0;
            worst = maximum(worst, largest);
            diff.pixels[pixel_index * 4 + 0] = differs ? 255 : (uint8_t)(golden.pixels[pixel_index * 4 + 0] / 4);
            diff.pixels[pixel_index * 4 + 1] = differs ? 0 : (uint8_t)(golden.pixels[pixel_index * 4 + 1] / 4);
            diff.pixels[pixel_index * 4 + 2] = differs ? 0 : (uint8_t)(golden.pixels[pixel_index * 4 + 2] / 4);
            diff.pixels[pixel_index * 4 + 3] = 255;
        }
        float32_t allowed = differing_fraction * (float32_t)(actual.width * actual.height);
        ok = (float32_t)differing <= allowed;
    }
    if (!ok)
    {
        char actual_path[filesystem::MAXIMUM_PATH];
        char diff_path[filesystem::MAXIMUM_PATH];
        snprintf(actual_path, sizeof(actual_path), "%s/%s.%s.actual.png", runner->golden_directory, name, backend);
        snprintf(diff_path, sizeof(diff_path), "%s/%s.%s.diff.png", runner->golden_directory, name, backend);
        image_save_png(actual, actual_path);
        if (diff.pixels)
        {
            image_save_png(diff, diff_path);
        }
        char message[1024];
        if (golden.width != actual.width || golden.height != actual.height)
        {
            snprintf(message, sizeof(message), "size %u x %u differs from the golden %u x %u (actual written to %s)", actual.width, actual.height, golden.width, golden.height, actual_path);
        }
        else
        {
            snprintf(message, sizeof(message), "%u pixel(s) differ by more than %u, the largest by %u (actual written to %s, diff to %s)", differing, tolerance, worst, actual_path, diff_path);
        }
        _fail(runner, case_name, message);
    }
    else
    {
        runner->passed++;
    }
    image_free(&diff);
    image_free(&golden);
    return ok;
}

// `image_size` on this run's backend, which is the half a core case cannot ask: the size of what
// **this** backend draws a paint from - its surface on software, its texture on the gpu - the
// region where the paint names one, the two swapped under a quarter turn; and nothing for a paint
// whose half for this backend is not there, however much its other half holds.
static bool _check_image_size(runner_t *runner, const char *name, const char *backend, ui::context_t context, const page_t *page)
{
    vector2_t size = {9.0f, 9.0f};
    bool ok = ui::image_size(context, page->picture, &size) && size.x == 32.0f && size.y == 32.0f;
    ok = ui::image_size(context, page->atlas, &size) && size.x == 64.0f && size.y == 24.0f && ok;
    ui::paint_t region = page->atlas;
    region.source = {8.0f, 4.0f, 20.0f, 10.0f};
    ok = ui::image_size(context, region, &size) && size.x == 20.0f && size.y == 10.0f && ok;
    ui::paint_t turned = page->atlas;
    turned.rotation = rotation_t::quarter;
    ok = ui::image_size(context, turned, &size) && size.x == 24.0f && size.y == 64.0f && ok;
    // its own half alone is enough, and the other half alone is nothing alive here
    bool gpu = ui::backend(context) == ui::backend_t::gpu;
    ui::paint_t own = page->atlas;
    ui::paint_t other = page->atlas;
#if !defined(PYCO_NO_GRAPHICS)
    if (gpu)
    {
        own.surface = nullptr;
        other.texture = {};
    }
    else
    {
        own.texture = {};
        other.surface = nullptr;
    }
#else
    PYCO_UNUSED(gpu); // without the graphics module a paint has one half, and the software backend is the only one
    other.surface = nullptr;
#endif
    ok = ui::image_size(context, own, &size) && size.x == 64.0f && size.y == 24.0f && ok;
    size = {9.0f, 9.0f};
    ok = !ui::image_size(context, other, &size) && size.x == 0.0f && size.y == 0.0f && ok;
    ok = !ui::image_size(context, ui::solid(page->theme.accent), &size) && ok;
    char case_name[256];
    snprintf(case_name, sizeof(case_name), "%s (%s)", name, backend);
    if (!ok)
    {
        _fail(runner, case_name, "image_size does not say what this backend draws the paints from");
    }
    return ok;
}

// ---- a subtree at its own scale --------------------------------------------
// Two runs of the pages beside their pictures, on the software backend.
//
// **A zoom of 1 is the code with no zoom in it**: every page declared inside an anonymous box at an
// explicit zoom of 1 emits the buffer its golden run emitted - every band, every record, clip,
// transform, gradient record and image slot - byte for byte. But the inspector's band: it lists the
// tree, and the wrapped tree has the box in it - so on the one page that draws it, its records, and
// the tables' entries after the last any other band names, are left out and counted.
//
// **The property**: a page inside an anonymous zoom box at zoom z, in a context
// at scale s, draws what the same page draws as the root of a context at s * z - the one expression
// an element's scale is - moved to where the box stands: its band 0, pixel for pixel, with the box
// at the window's origin and absolute at a fractional offset, moved by the box's snapped origin.
// At the origin to the bit. Moved, the elements' rectangles to the bit less the box's origin, and the
// pixels within one level a channel (ZOOM_MOVED_TOLERANCE) - but inside the box of a glyph record of
// band 0, either frame's, where they may differ by any amount. A place the box's records hold is
// worked out in window pixels, from the box's whole-pixel origin, and a float32 place at another
// magnitude rounds at another step: an edge's coverage moves by a hair and now and then a pixel by a
// level. And `text::glyph_quads` walks a line's pen from the element's absolute x with `pen.x +=
// advance`, each add rounded at the window's magnitude, so a pen past a power of two at another
// glyph than the reference's rounds its adds at another step from there on, and a glyph near a
// phase's edge takes the next phase: the text page's code block, "int main()" at scale 1 and zoom 2
// moved, has its pen past 512 at `t` where the reference's is at `m`, and `a` at 533.999939 local -
// phase 2, a pixel left - against the reference's 534.0, phase 0 (a probe printed each glyph's pen,
// origin, sum and phase in both runs). An element's rectangle is snapped, whatever its pen, so it
// stays to the bit - a layer's elements are the window's and not the property's, and an element
// inside a transform root is in that root's own units, which the box's origin does not move.
// Band 0 alone, since a layer is the window's. At scales 1 and 2 and zooms 0.5, 1.5 and 2, once a
// page kind. A page staging a pointer stages it in the window's points (`_window_point`), as an
// event is at any zoom. A page left out is in the list below with what fails on it, page
// by page: what the property's own construction cannot hold. A paint says its rule and the emission
// applies it at the scale it draws at, so the checkerboard and the sprite fills are on it.

// **A page leaves a form, not the property**: the form at the window's origin and
// the moved one are two checks, and a page that fails one for a reason of its own is named out of
// that one alone and held to the other.
constexpr uint32_t ZOOM_AT_ORIGIN = 1u << 0;
constexpr uint32_t ZOOM_MOVED = 1u << 1;

struct zoom_left_out_t
{
    page_kind_t kind;
    uint32_t forms; // ZOOM_AT_ORIGIN, ZOOM_MOVED or both
    const char *reason;
};
static const zoom_left_out_t ZOOM_LEFT_OUT[] = {
    {page_kind_t::grid_panes, ZOOM_AT_ORIGIN | ZOOM_MOVED, "stages a wheel over a pane, whose distance is the window's: in a zoom of 2 the content moves half as many of its own points as the reference's"},
    {page_kind_t::clocks, ZOOM_MOVED, "stages a pointer at rest on an anchor that, in the zoom's smaller room, stands at the page's foot: moved, the window is the larger and the pointer inside it, so a tooltip comes in the one and not the reference"},
    {page_kind_t::tiles_marquee, ZOOM_AT_ORIGIN | ZOOM_MOVED, "stages a marquee's corners, and at scale 1 and zoom 1.5 the reference's window points times 1.5 are not to the bit the pixels they came from: a corner a rounding apart lies a pixel apart on a half"},
    {page_kind_t::waveform, ZOOM_MOVED, "moved at scale 2 and zoom 2, two pixels of a sample line's edge are three levels off: its quads are placed in window pixels from the box's origin, and the rasteriser's sub-scanlines read a hair at that magnitude as a level or three"},
};

constexpr uint32_t ZOOM_MOVED_TOLERANCE = 1; // per channel, 0..255, outside every glyph record's box: see above

// The forms a page is left out of, 0 for none.
static uint32_t _zoom_left_out(page_kind_t kind)
{
    for (uint32_t index = 0; index < PYCO_COUNT_OF(ZOOM_LEFT_OUT); index++)
    {
        if (ZOOM_LEFT_OUT[index].kind == kind)
        {
            return ZOOM_LEFT_OUT[index].forms;
        }
    }
    return 0;
}

struct zoom_runs_t
{
    uint32_t pages;            // page kinds the property was asked of
    uint32_t left_out;         // page kinds left out of both forms, each by the list
    uint32_t left_origin;      // ... left out of the form at the origin alone
    uint32_t left_moved;       // ... left out of the moved form alone
    uint32_t pictures;         // pictures compared with their reference's
    uint32_t differing;        // ... of which differed
    uint32_t rounded;          // ... and moved ones the same within ZOOM_MOVED_TOLERANCE and not to the bit
    uint32_t phased;           // ... and moved ones with pixels past it inside glyph records' boxes
    uint32_t phased_pixels;    // ... how many such pixels, in all
    uint32_t elements;         // element rectangles compared with the reference's, to the bit
    uint32_t inspector;        // zoom 1 runs whose inspector band was left out
    uint32_t moving;           // pictures of a zoom that moved in the last frame against the zoom held there
    uint32_t moving_differing; // ... of which differed by more than a pixel
    uint32_t moving_elements;  // ... and the element rectangles compared, within a pixel
    uint32_t moving_records;   // ... and band 0's records, within a pixel and of one color
    float64_t moving_seconds;
    uint32_t ones;           // page runs at an explicit zoom of 1 compared with their golden run's buffer
    uint32_t ones_differing; // ... of which differed
    float64_t property_seconds;
    float64_t one_seconds;
};
static zoom_runs_t g_zoom;

// A context as every page's software run makes one: the game sheet registered, motion off.
// **A golden never draws this machine's fonts**: every page's ui context is given a text context of its own -
// as private as the one the ui would make - with the system's cascade off, and what that context asked of the cascade
// is summed as it goes, which the run requires to be nothing.
static uint64_t g_system_asks = 0;

static ui::context_t _golden_ui(ui::description_t description)
{
    description.text = pyco::text::create({.allocator = description.allocator, .no_system_fallback = true});
    ui::context_t context = ui::create(description);
    if (!ui::is_valid(context))
    {
        pyco::text::destroy(description.text);
    }
    return context;
}

static void _golden_ui_destroy(ui::context_t context)
{
    pyco::text::context_t text = ui::text_context(context);
    ui::destroy(context);
    g_system_asks += pyco::text::_system_fallback_asks(text);
    pyco::text::destroy(text);
}

static ui::context_t _software_context(const page_t *page, vector2_t size, float32_t scale, allocator_t *allocator)
{
    ui::context_t context = _golden_ui({.allocator = allocator, .backend = ui::backend_t::software, .size = size, .scale = scale});
    if (ui::is_valid(context) && page->assets && page->assets->sheet_ready)
    {
        ui::register_sheet(context, "game", &page->assets->sheet, &page->assets->sheet_image);
    }
    // Motion off, for every page: a golden image must never read the clock, and an animation is
    // a clock by another name. A scale of 0 is not a fast animation - it is the code that exists
    // without motion at all - so every page is drawn exactly as it was before any of this landed,
    // and a page that wants a phase pictured pins `time` and asks for a scale of its own.
    ui::set_motion_scale(context, 0.0f);
    return context;
}

// What a frame emitted, kept past the frame: the tables the zoom of 1 is compared by.
struct frame_copy_t
{
    ui::_primitive_t *primitives;
    uint32_t primitive_count;
    ui::_clip_t *clips;
    uint32_t clip_count;
    ui::_transform_t *transforms;
    uint32_t transform_count;
    ui::_gradient_entry_t *gradients;
    uint32_t gradient_count;
    ui::_image_slot_t *images;
    uint32_t image_count;
};

template <typename T>
static T *_copy_table(const T *source, uint32_t count, allocator_t *allocator)
{
    if (!count)
    {
        return nullptr;
    }
    T *copy = allocate_array<T>(allocator, count);
    memcpy(copy, source, sizeof(T) * count);
    return copy;
}

static frame_copy_t _copy_frame(ui::context_t context, allocator_t *allocator)
{
    frame_copy_t copy = {};
    const ui::_frame_t *frame = ui::_last_ended(ui::_context(context));
    if (!frame)
    {
        return copy;
    }
    copy.primitives = _copy_table(frame->primitives, frame->primitive_count, allocator);
    copy.primitive_count = frame->primitive_count;
    copy.clips = _copy_table(frame->clips, frame->clip_count, allocator);
    copy.clip_count = frame->clip_count;
    copy.transforms = _copy_table(frame->transforms, frame->transform_count, allocator);
    copy.transform_count = frame->transform_count;
    copy.gradients = _copy_table(frame->gradients, frame->gradient_count, allocator);
    copy.gradient_count = frame->gradient_count;
    copy.images = _copy_table(frame->images, frame->image_count, allocator);
    copy.image_count = frame->image_count;
    return copy;
}

static void _free_frame(frame_copy_t *copy, allocator_t *allocator)
{
    free(allocator, copy->primitives, sizeof(ui::_primitive_t) * copy->primitive_count);
    free(allocator, copy->clips, sizeof(ui::_clip_t) * copy->clip_count);
    free(allocator, copy->transforms, sizeof(ui::_transform_t) * copy->transform_count);
    free(allocator, copy->gradients, sizeof(ui::_gradient_entry_t) * copy->gradient_count);
    free(allocator, copy->images, sizeof(ui::_image_slot_t) * copy->image_count);
    *copy = {};
}

template <typename T>
static bool _same_table(const char *table, const T *first, uint32_t first_count, const T *second, uint32_t second_count, char *found, size_t size)
{
    if (first_count != second_count)
    {
        snprintf(found, size, "%u %s at a zoom of 1 and %u in the golden run", first_count, table, second_count);
        return false;
    }
    for (uint32_t index = 0; index < first_count; index++)
    {
        if (memcmp(&first[index], &second[index], sizeof(T)) != 0)
        {
            snprintf(found, size, "%s %u of %u is not the golden run's", table, index, first_count);
            return false;
        }
    }
    return true;
}

// Two frames' buffers, byte for byte - the inspector's band left out, where either has one: it is
// drawn last, so the other bands' records name a prefix of each table, and the tables are compared
// as far as those records name them.
static bool _same_frames(const frame_copy_t &got, const frame_copy_t &want, char *found, size_t size, bool *inspector)
{
    uint32_t got_index = 0, want_index = 0, compared = 0;
    uint32_t clips = 1, transforms = 1, gradients = 1;
    *inspector = false;
    for (;;)
    {
        while (got_index < got.primitive_count && (1u << ui::_primitive_band(got.primitives[got_index])) == ui::BAND_INSPECTOR)
        {
            got_index++;
            *inspector = true;
        }
        while (want_index < want.primitive_count && (1u << ui::_primitive_band(want.primitives[want_index])) == ui::BAND_INSPECTOR)
        {
            want_index++;
            *inspector = true;
        }
        if (got_index >= got.primitive_count || want_index >= want.primitive_count)
        {
            break;
        }
        const ui::_primitive_t &record = want.primitives[want_index];
        if (memcmp(&got.primitives[got_index], &record, sizeof(record)) != 0)
        {
            snprintf(found, size, "primitive %u of %u is not the golden run's", want_index, want.primitive_count);
            return false;
        }
        clips = maximum(clips, record.header[1] + 1);
        transforms = maximum(transforms, record.header[2] + 1);
        if (ui::_primitive_flags(record) & ui::PRIMITIVE_GRADIENT)
        {
            gradients = maximum(gradients, record.colors[1] + 1 + want.gradients[record.colors[1]].data[3]); // a run's header, then its stops
        }
        got_index++;
        want_index++;
        compared++;
    }
    if (got_index != got.primitive_count || want_index != want.primitive_count)
    {
        snprintf(found, size, "%u primitive(s) of the golden run's are this run's, and one has more", compared);
        return false;
    }
    if (!*inspector)
    {
        return _same_table("clip(s)", got.clips, got.clip_count, want.clips, want.clip_count, found, size) && _same_table("transform(s)", got.transforms, got.transform_count, want.transforms, want.transform_count, found, size) &&
               _same_table("gradient record(s)", got.gradients, got.gradient_count, want.gradients, want.gradient_count, found, size);
    }
    bool long_enough = got.clip_count >= clips && want.clip_count >= clips && got.transform_count >= transforms && want.transform_count >= transforms && got.gradient_count >= gradients && want.gradient_count >= gradients;
    if (!long_enough)
    {
        snprintf(found, size, "a table is shorter than the records name");
        return false;
    }
    return _same_table("clip(s)", got.clips, clips, want.clips, clips, found, size) && _same_table("transform(s)", got.transforms, transforms, want.transforms, transforms, found, size) &&
           _same_table("gradient record(s)", got.gradients, gradients, want.gradients, gradients, found, size);
}

// The page again, inside a box at an explicit zoom of 1, against the buffer its golden run left.
static void _run_zoom_one(runner_t *runner, const page_entry_t &entry, page_t *page, allocator_t *allocator, const frame_copy_t &golden)
{
    float64_t started = now();
    ui::context_t context = _software_context(page, page->size, entry.scale, allocator);
    page->wrap.zoom = 1.0f;
    _run_page(context, page);
    page->wrap = {};
    if (g_double.found[0])
    {
        char double_name[256];
        snprintf(double_name, sizeof(double_name), "%s (software, zoom 1, the double)", entry.name);
        _fail(runner, double_name, g_double.found);
    }
    frame_copy_t got = _copy_frame(context, allocator);
    char found[512] = {};
    bool inspector = false;
    bool same = _same_frames(got, golden, found, sizeof(found), &inspector);
    g_zoom.inspector += inspector ? 1 : 0;
    if (same && got.image_count != golden.image_count)
    {
        snprintf(found, sizeof(found), "%u image slot(s) at a zoom of 1 and %u in the golden run", got.image_count, golden.image_count);
        same = false;
    }
    for (uint32_t index = 0; same && index < got.image_count; index++)
    {
#if !defined(PYCO_NO_GRAPHICS)
        bool one_texture = got.images[index].texture.handle.value == golden.images[index].texture.handle.value;
#else
        bool one_texture = true;
#endif
        if (!one_texture || got.images[index].surface != golden.images[index].surface || got.images[index].width != golden.images[index].width || got.images[index].height != golden.images[index].height)
        {
            snprintf(found, sizeof(found), "image slot %u of %u is not the golden run's", index, got.image_count);
            same = false;
        }
    }
    char case_name[256];
    snprintf(case_name, sizeof(case_name), "%s (software, zoom 1)", entry.name);
    uint32_t diagnostic_count = 0;
    ui::diagnostics(context, &diagnostic_count);
    if (diagnostic_count)
    {
        _fail(runner, case_name, "the page has frame diagnostics");
    }
    if (!same)
    {
        _fail(runner, case_name, found);
        g_zoom.ones_differing++;
    }
    g_zoom.ones++;
    _free_frame(&got, allocator);
    _golden_ui_destroy(context);
    g_zoom.one_seconds += now() - started;
}

#if !defined(PYCO_NO_GRAPHICS)
// The property's gpu half: one device for every picture of it, made at its first, with the
// textures a page draws from made on it - what `_run_gpu` makes for each page, made once.
struct zoom_device_t
{
    bool tried;
    application::window_t window;
    graphics::context_t gpu;
    graphics::texture_t picture, atlas, texels, canvas, sheet;
};
static zoom_device_t g_zoom_device;

static bool _zoom_device(const assets_t *assets, allocator_t *allocator)
{
    zoom_device_t *device = &g_zoom_device;
    if (!device->tried)
    {
        device->tried = true;
        device->window = application::make_window({.title = "pyco-ui-tests zoom", .width = 64, .height = 64, .no_high_dpi = true, .hidden = true});
        device->gpu = graphics::create({.debug = true, .allocator = allocator});
        if (!application::is_valid(device->window) || !graphics::is_valid(device->gpu) || !graphics::claim(device->gpu, device->window))
        {
            return false;
        }
        graphics::context_t gpu = device->gpu;
        device->picture = graphics::make_texture(gpu, {.width = assets->picture.width, .height = assets->picture.height, .data = assets->picture.pixels, .data_size = assets->picture.width * assets->picture.height * 4, .label = "picture"});
        device->atlas = graphics::make_texture(gpu, {.width = assets->atlas.width, .height = assets->atlas.height, .data = assets->atlas.pixels, .data_size = assets->atlas.width * assets->atlas.height * 4, .label = "atlas"});
        device->texels = graphics::make_texture(gpu, {.width = assets->texels.width, .height = assets->texels.height, .data = assets->texels.pixels, .data_size = assets->texels.width * assets->texels.height * 4, .label = "texels"});
        device->canvas = graphics::make_texture(gpu, {.width = assets->canvas.width, .height = assets->canvas.height, .data = assets->canvas.pixels, .data_size = assets->canvas.width * assets->canvas.height * 4, .label = "canvas"});
        if (assets->sheet_ready)
        {
            device->sheet = graphics::make_texture(gpu, {.width = assets->sheet_image.width, .height = assets->sheet_image.height, .data = assets->sheet_image.pixels, .data_size = assets->sheet_image.width * assets->sheet_image.height * 4, .label = "game sheet"});
        }
    }
    return graphics::is_valid(device->gpu);
}

static void _zoom_device_free()
{
    zoom_device_t *device = &g_zoom_device;
    if (graphics::is_valid(device->gpu))
    {
        graphics::texture_t *textures[] = {&device->picture, &device->atlas, &device->texels, &device->canvas, &device->sheet};
        for (uint32_t index = 0; index < PYCO_COUNT_OF(textures); index++)
        {
            if (graphics::is_valid(device->gpu, *textures[index]))
            {
                graphics::destroy(device->gpu, *textures[index]);
            }
        }
        graphics::destroy(device->gpu);
    }
    if (application::is_valid(device->window))
    {
        application::destroy(device->window);
    }
    *device = {};
}
#endif

// What a page's run solved, kept past its context: the elements its declaration made - the frame's
// root and, wrapped, the zoom box left out - with their rectangles, and the boxes of band 0's glyph
// records, all in the frame's pixels. An element's rectangle is in window space, which the box's
// origin moves; in a transform root's own units, which nothing moves; or a layer's, which is the
// window's and is not the property's.
enum class zoom_space_t : uint32_t
{
    window = 0,
    transformed,
    layer,
};

struct zoom_element_t
{
    rectangle_t rectangle; // {} for a hidden element
    zoom_space_t space;
};

struct zoom_record_t // a band 0 record, as its geometry and its color: what a zoom that moves is held to
{
    uint32_t kind;
    uint32_t color;
    uint32_t clip;         // its clip's index in the frame's table
    rectangle_t rectangle; // pixels; a quad's bounding box
};

struct zoom_solved_t
{
    zoom_element_t *elements;
    uint32_t element_count;
    rectangle_t *glyphs;
    uint32_t glyph_count;
    zoom_record_t *records;
    uint32_t record_count;
};

static void _zoom_solved_free(zoom_solved_t *solved, allocator_t *allocator)
{
    free(allocator, solved->elements, sizeof(zoom_element_t) * solved->element_count);
    free(allocator, solved->glyphs, sizeof(rectangle_t) * solved->glyph_count);
    free(allocator, solved->records, sizeof(zoom_record_t) * solved->record_count);
    *solved = {};
}

// One run of the page in a context of its own, its band 0 drawn - by the software backend, or by the
// gpu into an offscreen target and read back - and what it solved. Wrapped, the zoom box's rectangle
// is the second element of the frame, after its root.
static bool _zoom_picture(runner_t *runner, const char *case_name, page_t *page, assets_t *assets, bool gpu_backend, vector2_t window, float32_t scale, image_t *picture, rectangle_t *box, zoom_solved_t *solved, allocator_t *allocator)
{
    ui::context_t context = {};
#if !defined(PYCO_NO_GRAPHICS)
    graphics::texture_t target = {};
    graphics::context_t gpu = g_zoom_device.gpu;
    if (gpu_backend)
    {
        target = graphics::make_texture(gpu, {.width = (uint32_t)(window.x * scale + 0.5f), .height = (uint32_t)(window.y * scale + 0.5f), .format = graphics::texture_format_t::rgba8, .usage = graphics::TEXTURE_USAGE_COLOR_TARGET | graphics::TEXTURE_USAGE_SAMPLED, .label = "zoom"});
        context = _golden_ui({.allocator = allocator, .graphics = gpu, .backend = ui::backend_t::gpu, .size = window, .scale = scale});
        if (graphics::is_valid(gpu, g_zoom_device.sheet))
        {
            ui::register_sheet(context, "game", &assets->sheet, g_zoom_device.sheet);
        }
        ui::set_motion_scale(context, 0.0f); // as every page's run: see _software_context
    }
    else
#endif
    {
        PYCO_UNUSED(assets); // without the graphics module the software backend is the only one
        context = _software_context(page, window, scale, allocator);
    }
    if (!ui::is_valid(context))
    {
        _fail(runner, case_name, error());
        return false;
    }
    _run_page(context, page);
    if (g_double.found[0])
    {
        char double_name[300];
        snprintf(double_name, sizeof(double_name), "%s, the double", case_name);
        _fail(runner, double_name, g_double.found);
    }
    uint32_t count = 0;
    const ui::_element_t *elements = ui::_frame_elements(context, &count);
    bool wrapped = page->wrap.zoom != 0.0f;
    *box = wrapped && count > 2 ? elements[2].rectangle : rectangle_t{};
    uint32_t first = wrapped ? 3 : 2;
    *solved = {};
    solved->element_count = count > first ? count - first : 0;
    solved->elements = solved->element_count ? allocate_array<zoom_element_t>(allocator, solved->element_count) : nullptr;
    for (uint32_t index = 0; index < solved->element_count; index++)
    {
        const ui::_element_t &element = elements[first + index];
        zoom_space_t space = element.root != 1 ? zoom_space_t::layer : zoom_space_t::window;
        for (uint32_t above = element.parent; space == zoom_space_t::window && above; above = elements[above].parent)
        {
            space = (elements[above].flags & ui::ELEMENT_TRANSFORM_ROOT) ? zoom_space_t::transformed : space;
        }
        solved->elements[index] = {element.hidden ? rectangle_t{} : element.rectangle, space};
    }
    uint32_t primitive_count = 0;
    const ui::_primitive_t *primitives = ui::_frame_primitives(context, &primitive_count);
    const ui::_frame_t *ended = ui::_last_ended(ui::_context(context));
    for (uint32_t pass = 0; pass < 2; pass++)
    {
        uint32_t found = 0;
        uint32_t kept = 0;
        for (uint32_t index = 0; index < primitive_count; index++)
        {
            const ui::_primitive_t &record = primitives[index];
            if (ui::_primitive_band(record) != 0)
            {
                continue;
            }
            rectangle_t area = {record.rectangle[0], record.rectangle[1], record.rectangle[2], record.rectangle[3]};
            if (pass == 1)
            {
                solved->records[kept] = {ui::_primitive_kind(record), record.colors[0], record.header[1], area};
            }
            kept++;
            if (ui::_primitive_kind(record) == (uint32_t)ui::_primitive_kind_t::glyph)
            {
                if (pass == 1)
                {
                    // A record is in its transform's space: a glyph the ruler turns a quarter is
                    // drawn where its box goes through that transform, so the box the moved form
                    // allows a pixel in is the turned box's bounds in window pixels.
                    uint32_t transform = record.header[2];
                    if (transform && ended && transform < ended->transform_count)
                    {
                        shapes::transform_t affine = ui::_affine_of(ended->transforms[transform]);
                        float32_t corners[4][2] = {{area.x, area.y}, {area.x + area.width, area.y}, {area.x, area.y + area.height}, {area.x + area.width, area.y + area.height}};
                        float32_t least_x = 0.0f, least_y = 0.0f, most_x = 0.0f, most_y = 0.0f;
                        for (uint32_t corner = 0; corner < 4; corner++)
                        {
                            float32_t x = affine.a * corners[corner][0] + affine.c * corners[corner][1] + affine.e;
                            float32_t y = affine.b * corners[corner][0] + affine.d * corners[corner][1] + affine.f;
                            least_x = corner ? minimum(least_x, x) : x;
                            least_y = corner ? minimum(least_y, y) : y;
                            most_x = corner ? maximum(most_x, x) : x;
                            most_y = corner ? maximum(most_y, y) : y;
                        }
                        area = {least_x, least_y, most_x - least_x, most_y - least_y};
                    }
                    solved->glyphs[found] = area;
                }
                found++;
            }
        }
        if (pass == 0)
        {
            solved->glyph_count = found;
            solved->glyphs = found ? allocate_array<rectangle_t>(allocator, found) : nullptr;
            solved->record_count = kept;
            solved->records = kept ? allocate_array<zoom_record_t>(allocator, kept) : nullptr;
        }
    }
    uint32_t diagnostic_count = 0;
    ui::diagnostics(context, &diagnostic_count);
    bool ok = true;
#if !defined(PYCO_NO_GRAPHICS)
    if (gpu_backend)
    {
        graphics::commands_t commands = graphics::begin_commands(gpu);
        ui::upload(context, commands);
        graphics::pass_description_t pass = {};
        pass.color_targets[0].texture = target;
        pass.color_targets[0].clear = page->theme.background;
        pass.label = "zoom";
        graphics::begin_pass(commands, pass);
        ui::draw(context, commands, {.bands = ui::BAND_FRAME});
        graphics::end_pass(commands);
        graphics::submit(commands);
        ok = graphics::read_texture(gpu, target, allocator, picture);
    }
    else
#endif
    {
        ok = ui::_rasterize_bands(context, ui::BAND_FRAME, page->theme.background, picture, allocator);
    }
    if (!ok)
    {
        _fail(runner, case_name, error());
    }
    else if (diagnostic_count)
    {
        _fail(runner, case_name, "the page has frame diagnostics");
        ok = false;
    }
    _golden_ui_destroy(context);
#if !defined(PYCO_NO_GRAPHICS)
    if (gpu_backend)
    {
        graphics::destroy(gpu, target);
    }
#endif
    return ok;
}

static void _run_zoom_property(runner_t *runner, const page_entry_t &entry, page_t *page, assets_t *assets, allocator_t *allocator)
{
    uint32_t left_out = _zoom_left_out(entry.kind);
    if (left_out == (ZOOM_AT_ORIGIN | ZOOM_MOVED))
    {
        g_zoom.left_out++;
        return;
    }
    g_zoom.left_origin += left_out == ZOOM_AT_ORIGIN ? 1 : 0;
    g_zoom.left_moved += left_out == ZOOM_MOVED ? 1 : 0;
    float64_t started = now();
    g_zoom.pages++;
    vector2_t size = page->size;
    static const float32_t scales[] = {1.0f, 2.0f};
    static const float32_t zooms[] = {0.5f, 1.5f, 2.0f};
    uint32_t backends = 1;
#if !defined(PYCO_NO_GRAPHICS)
    if (runner->gpu && _zoom_device(assets, allocator))
    {
        backends = 2;
        // the page's pictures on the device's textures for its gpu half, and back to none after
        assets->picture_texture = g_zoom_device.picture;
        assets->atlas_texture = g_zoom_device.atlas;
        assets->texels_texture = g_zoom_device.texels;
    }
#endif
    for (uint32_t backend = 0; backend < backends; backend++)
    {
        bool gpu_backend = backend == 1;
        const char *backend_name = gpu_backend ? "gpu" : "software";
        // The gpu is held to its goldens' tolerance in both placements, and the glyph boxes' allowance
        // with it when moved: the records are the software's, and the rounding is theirs.
#if !defined(PYCO_NO_GRAPHICS)
        page->picture = _image_paint(assets, false);
        page->atlas = _image_paint(assets, true);
        page->texels = _texels_paint(assets);
        page->canvas_texture = gpu_backend ? g_zoom_device.canvas : graphics::texture_t{};
        uint32_t origin_tolerance = gpu_backend ? GPU_TOLERANCE : 0;
        float32_t origin_fraction = gpu_backend ? GPU_DIFFERING_FRACTION : 0.0f;
        uint32_t moved_tolerance = gpu_backend ? GPU_TOLERANCE : ZOOM_MOVED_TOLERANCE;
        float32_t moved_fraction = gpu_backend ? GPU_DIFFERING_FRACTION : 0.0f;
#else
        uint32_t origin_tolerance = 0;
        float32_t origin_fraction = 0.0f;
        uint32_t moved_tolerance = ZOOM_MOVED_TOLERANCE;
        float32_t moved_fraction = 0.0f;
#endif
        for (uint32_t scale_index = 0; scale_index < PYCO_COUNT_OF(scales); scale_index++)
        {
            for (uint32_t zoom_index = 0; zoom_index < PYCO_COUNT_OF(zooms); zoom_index++)
            {
                float32_t scale = scales[scale_index];
                float32_t zoom = zooms[zoom_index];
                float32_t product = scale * zoom; // the one expression an element's scale is: the context's times the zoom
                char case_name[256];
                snprintf(case_name, sizeof(case_name), "%s (%s, the zoom's reference at %g)", entry.name, backend_name, (float64_t)product);
                page->size = {size.x / zoom, size.y / zoom}; // the page's own points, as a root and as a zoom box
                page->wrap = {};
                image_t reference = {};
                rectangle_t unused = {};
                zoom_solved_t reference_solved = {};
                if (!_zoom_picture(runner, case_name, page, assets, gpu_backend, page->size, product, &reference, &unused, &reference_solved, allocator))
                {
                    _zoom_solved_free(&reference_solved, allocator);
                    continue;
                }
                for (uint32_t placement = 0; placement < 2; placement++)
                {
                    bool moved = placement == 1;
                    if (left_out & (moved ? ZOOM_MOVED : ZOOM_AT_ORIGIN))
                    {
                        continue; // this form is the page's to leave, by its line of the list
                    }
                    snprintf(case_name, sizeof(case_name), "%s (%s, scale %g, zoom %g, %s)", entry.name, backend_name, (float64_t)scale, (float64_t)zoom, moved ? "moved" : "at the origin");
                    page->wrap.zoom = zoom;
                    page->wrap.offset = moved ? vector2_t{13.3f, 7.7f} : vector2_t{};
                    page->wrap.moved = moved;
                    vector2_t window = moved ? vector2_t{size.x + 14.0f * zoom + 4.0f, size.y + 8.0f * zoom + 4.0f} : size;
                    image_t picture = {};
                    rectangle_t box = {};
                    zoom_solved_t solved = {};
                    if (!_zoom_picture(runner, case_name, page, assets, gpu_backend, window, scale, &picture, &box, &solved, allocator))
                    {
                        _zoom_solved_free(&solved, allocator);
                        continue;
                    }
                    uint32_t left = (uint32_t)box.x;
                    uint32_t top = (uint32_t)box.y;
                    uint32_t tolerance = moved ? moved_tolerance : origin_tolerance;
                    float32_t fraction = moved ? moved_fraction : origin_fraction;
                    uint32_t differing = 0;
                    uint32_t off = 0;    // pixels other than the reference's at all, within the tolerance or not
                    uint32_t glyphs = 0; // pixels past it inside a glyph record's box
                    uint32_t first_x = 0, first_y = 0;
                    bool whole = box.x == floorf(box.x) && box.y == floorf(box.y) && box.x >= 0.0f && box.y >= 0.0f;
                    // the elements, to the bit less the box's origin
                    char element_found[256] = {};
                    bool elements_same = solved.element_count == reference_solved.element_count;
                    if (!elements_same)
                    {
                        snprintf(element_found, sizeof(element_found), "%u element(s) in the box and %u in the reference", solved.element_count, reference_solved.element_count);
                    }
                    for (uint32_t index = 0; whole && elements_same && index < solved.element_count; index++)
                    {
                        if (solved.elements[index].space == zoom_space_t::layer || reference_solved.elements[index].space == zoom_space_t::layer)
                        {
                            continue; // the window's: not the property's
                        }
                        rectangle_t got = solved.elements[index].rectangle;
                        rectangle_t want = reference_solved.elements[index].rectangle;
                        bool hidden = got.width == 0.0f && got.height == 0.0f && got.x == 0.0f && got.y == 0.0f;
                        bool shifted = !hidden && solved.elements[index].space == zoom_space_t::window;
                        rectangle_t moved_back = shifted ? rectangle_t{got.x - box.x, got.y - box.y, got.width, got.height} : got;
                        if (moved_back.x != want.x || moved_back.y != want.y || moved_back.width != want.width || moved_back.height != want.height)
                        {
                            snprintf(element_found, sizeof(element_found), "element %u of the page at %g, %g, %g x %g against the reference's %g, %g, %g x %g", index, (float64_t)moved_back.x, (float64_t)moved_back.y, (float64_t)moved_back.width,
                                     (float64_t)moved_back.height, (float64_t)want.x, (float64_t)want.y, (float64_t)want.width, (float64_t)want.height);
                            elements_same = false;
                        }
                        g_zoom.elements++;
                    }
                    // where a pixel may differ by any amount, moved: inside a glyph record's box of
                    // either frame, in the reference's pixels
                    uint8_t *in_glyph = moved ? allocate_array<uint8_t>(allocator, (size_t)reference.width * reference.height) : nullptr;
                    if (in_glyph)
                    {
                        memset(in_glyph, 0, (size_t)reference.width * reference.height);
                        for (uint32_t frame_index = 0; frame_index < 2; frame_index++)
                        {
                            const zoom_solved_t &source = frame_index == 0 ? reference_solved : solved;
                            float32_t shift_x = frame_index == 0 ? 0.0f : box.x;
                            float32_t shift_y = frame_index == 0 ? 0.0f : box.y;
                            for (uint32_t glyph = 0; glyph < source.glyph_count; glyph++)
                            {
                                rectangle_t area = source.glyphs[glyph];
                                int32_t x0 = maximum((int32_t)floorf(area.x - shift_x), 0), y0 = maximum((int32_t)floorf(area.y - shift_y), 0);
                                int32_t x1 = minimum((int32_t)ceilf(area.x - shift_x + area.width), (int32_t)reference.width), y1 = minimum((int32_t)ceilf(area.y - shift_y + area.height), (int32_t)reference.height);
                                for (int32_t y = y0; y < y1; y++)
                                {
                                    for (int32_t x = x0; x < x1; x++)
                                    {
                                        in_glyph[(size_t)y * reference.width + (size_t)x] = 1;
                                    }
                                }
                            }
                        }
                    }
                    for (uint32_t y = 0; whole && y < reference.height; y++)
                    {
                        for (uint32_t x = 0; x < reference.width; x++)
                        {
                            const uint8_t *want = reference.pixels + ((size_t)y * reference.width + x) * 4;
                            bool inside = x + left < picture.width && y + top < picture.height;
                            const uint8_t *got = inside ? picture.pixels + ((size_t)(y + top) * picture.width + x + left) * 4 : nullptr;
                            uint32_t largest = got ? 0 : 255;
                            for (uint32_t channel = 0; got && channel < 4; channel++)
                            {
                                int32_t delta = (int32_t)got[channel] - (int32_t)want[channel];
                                largest = maximum(largest, (uint32_t)(delta < 0 ? -delta : delta));
                            }
                            off += largest > 0 ? 1 : 0;
                            if (largest > tolerance && in_glyph && in_glyph[(size_t)y * reference.width + x])
                            {
                                glyphs++;
                            }
                            else if (largest > tolerance)
                            {
                                if (!differing)
                                {
                                    first_x = x;
                                    first_y = y;
                                }
                                differing++;
                            }
                        }
                    }
                    if (in_glyph)
                    {
                        free(allocator, in_glyph, (size_t)reference.width * reference.height);
                    }
                    g_zoom.pictures++;
                    bool allowed = (float32_t)differing <= fraction * (float32_t)(reference.width * reference.height);
                    if (!gpu_backend && moved && whole)
                    {
                        g_zoom.rounded += !differing && !glyphs && off ? 1 : 0;
                        g_zoom.phased += glyphs ? 1 : 0;
                        g_zoom.phased_pixels += glyphs;
                    }
                    if (!whole || !allowed || !elements_same)
                    {
                        char base[filesystem::MAXIMUM_PATH];
                        snprintf(base, sizeof(base), "%s/%s.zoom_%s_%g_%g%s", runner->golden_directory, entry.name, backend_name, (float64_t)scale, (float64_t)zoom, moved ? "_moved" : "");
                        char path[filesystem::MAXIMUM_PATH];
                        snprintf(path, sizeof(path), "%s.actual.png", base);
                        image_save_png(picture, path);
                        snprintf(path, sizeof(path), "%s_reference.actual.png", base); // `.actual.png`, as a failing golden's picture is, which the tree ignores
                        image_save_png(reference, path);
                        char message[1024];
                        if (!whole)
                        {
                            snprintf(message, sizeof(message), "the zoom box stands at %g, %g, which is no whole pixel", (float64_t)box.x, (float64_t)box.y);
                        }
                        else if (!elements_same)
                        {
                            snprintf(message, sizeof(message), "%s (the box at %u, %u)", element_found, left, top);
                        }
                        else
                        {
                            snprintf(message, sizeof(message), "%u pixel(s) of %u differ from the reference's by more than %u, the first at %u, %u (the box at %u, %u; both pictures written as %s.actual.png and _reference.actual.png)", differing, reference.width * reference.height, tolerance, first_x,
                                     first_y, left, top, base);
                        }
                        _fail(runner, case_name, message);
                        g_zoom.differing++;
                    }
                    else
                    {
                        runner->passed++;
                    }
                    image_free(&picture);
                    _zoom_solved_free(&solved, allocator);
                }
                image_free(&reference);
                _zoom_solved_free(&reference_solved, allocator);
            }
        }
    }
#if !defined(PYCO_NO_GRAPHICS)
    assets->picture_texture = {};
    assets->atlas_texture = {};
    assets->texels_texture = {};
    page->canvas_texture = {};
#endif
    page->picture = _image_paint(assets, false);
    page->atlas = _image_paint(assets, true);
    page->texels = _texels_paint(assets);
    page->size = size;
    page->wrap = {};
    g_zoom.property_seconds += now() - started;
}

// **A zoom that moves draws each frame as that zoom held still**, within a pixel:
// the page wrapped at 1.5 for every frame but its last and at 2 in that one,
// against the page held at 2 - band 0 on software, at scales 1 and 2. What it finds is a component
// that turns last frame's pixels into points by this frame's scale, which is another number in the
// frame the zoom moved: its layout or its drawing a frame off by three quarters. Not to the bit,
// since a node's points are not the zoom's to keep exactly - an edge snapped at 1.5 is a pixel's
// fraction off at 2 - so every element's edges and every band 0 record's are asked to be within a
// pixel of the held zoom's, the records of one color. Geometry and not pixels: an anti-aliased
// edge a fraction of a pixel along changes its pixels by anything, and the wires of a surface
// crossing at another fraction more so; the pictures are written where it fails, to look at.
// A page whose staged pointer stands on the window while the zoom moves under it is left out by its
// own line (ZOOM_MOVING_LEFT_OUT): what it draws at the pointer is another point of the node.
struct zoom_moving_left_out_t
{
    page_kind_t kind;
    const char *reason;
};
static const zoom_moving_left_out_t ZOOM_MOVING_LEFT_OUT[] = {
    {page_kind_t::inspector, "the inspector lists the tree it is over: its own band, and nothing of band 0 it does not also list"},
    {page_kind_t::levels, "stages a handle's drag, whose travel is the window's: with the zoom moving under it the handle follows the pointer to another point of its track"},
    {page_kind_t::curves, "stages a pointer in the plot, and its read-out says the point under it - another point of the plot once the zoom has moved"},
    {page_kind_t::drag, "stages a payload drag, and the core's image stands at the pointer: still on the window, at another place than the held zoom's staging put it"},
    {page_kind_t::drop_fields_drag, "stages a payload drag, and the core's image stands at the pointer: still on the window, at another place than the held zoom's staging put it"},
    {page_kind_t::clocks, "stages a pointer at rest on a tooltip's anchor, which at 1.5 is under the pointer and at 2 has grown away from it"},
    {page_kind_t::dock, "stages a tab's drag, and the core's image stands at the pointer: still on the window, at another place than the held zoom's staging put it"},
    {page_kind_t::drag_tree, "stages a row's drag, and the core's image stands at the pointer: still on the window, at another place than the held zoom's staging put it"},
    {page_kind_t::drop_fields_text, "stages a text drag, and the core's image stands at the pointer: still on the window, at another place than the held zoom's staging put it"},
    {page_kind_t::tiles_drag, "stages a drag of three tiles to a folder: its image at the pointer, and what the view shows of it, follow a pointer still on the window"},
    {page_kind_t::game_drag, "stages a slot's drag with the button held, and the hand stands at the pointer: still on the window, at another place than the held zoom's staging put it"},
    {page_kind_t::canvas, "a canvas's view is its own state, its zoom device pixels per image pixel and its origin points, fitted in its first frame and kept across a change of scale: fitted at 1.5, the picture stands where a view fitted at 2 does not"},
    {page_kind_t::diagram, "the overview gathers the nodes into cells by the sizes the view wrote back, which a change of scale moves by up to a pixel an edge: written at 1.5, a node's footprint stands a cell the other side of one it fills at 2"},
    {page_kind_t::diagram_routed, "a routed wire ends at its port's record, written back at the scale it was solved at: a zoom that moves under it puts the end within the write-back's error - a device pixel at each of the two scales - of the held zoom's, past the property's pixel"},
    {page_kind_t::diagram_runs, "a routed wire and a run end at their ports' records, written back at the scale they were solved at: a zoom that moves under them puts the ends within the write-back's error - a device pixel at each of the two scales - of the held zoom's, past the property's pixel"},
    {page_kind_t::diagram_flow, "a routed wire ends at its port's record, written back at the scale it was solved at: a zoom that moves under it puts the end within the write-back's error - a device pixel at each of the two scales - of the held zoom's, past the property's pixel"},
};

// A pixel, and the float32 noise a width carries beside it: an edge snapped a whole pixel the
// other way, with its width worked out at another magnitude, is a pixel and a ten-thousandth off.
constexpr float32_t ZOOM_MOVING_PIXEL = 1.01f;

static const char *_zoom_moving_left_out(page_kind_t kind)
{
    for (uint32_t index = 0; index < PYCO_COUNT_OF(ZOOM_MOVING_LEFT_OUT); index++)
    {
        if (ZOOM_MOVING_LEFT_OUT[index].kind == kind)
        {
            return ZOOM_MOVING_LEFT_OUT[index].reason;
        }
    }
    return nullptr;
}

static bool _zoom_near_pixel(rectangle_t a, rectangle_t b)
{
    return fabsf(a.x - b.x) <= ZOOM_MOVING_PIXEL && fabsf(a.y - b.y) <= ZOOM_MOVING_PIXEL && fabsf(a.x + a.width - (b.x + b.width)) <= ZOOM_MOVING_PIXEL &&
           fabsf(a.y + a.height - (b.y + b.height)) <= ZOOM_MOVING_PIXEL;
}

// The box round every quad of one clip, in the order the clips first appear; how many.
static uint32_t _zoom_quad_boxes(const zoom_solved_t &solved, uint32_t *clips, rectangle_t *boxes, uint32_t capacity)
{
    uint32_t count = 0;
    for (uint32_t index = 0; index < solved.record_count; index++)
    {
        const zoom_record_t &record = solved.records[index];
        if (record.kind != (uint32_t)ui::_primitive_kind_t::quad)
        {
            continue;
        }
        uint32_t slot = 0;
        while (slot < count && clips[slot] != record.clip)
        {
            slot++;
        }
        if (slot == count)
        {
            if (count == capacity)
            {
                continue;
            }
            clips[count] = record.clip;
            boxes[count++] = record.rectangle;
            continue;
        }
        rectangle_t &box = boxes[slot];
        float32_t right = maximum(box.x + box.width, record.rectangle.x + record.rectangle.width);
        float32_t bottom = maximum(box.y + box.height, record.rectangle.y + record.rectangle.height);
        box.x = minimum(box.x, record.rectangle.x);
        box.y = minimum(box.y, record.rectangle.y);
        box.width = right - box.x;
        box.height = bottom - box.y;
    }
    return count;
}

static void _zoom_moving_records(const zoom_solved_t &moving, const zoom_solved_t &held, char *found, size_t size)
{
    // every record but a quad, one to one
    uint32_t got_index = 0, want_index = 0;
    while (!found[0])
    {
        while (got_index < moving.record_count && moving.records[got_index].kind == (uint32_t)ui::_primitive_kind_t::quad)
        {
            got_index++;
        }
        while (want_index < held.record_count && held.records[want_index].kind == (uint32_t)ui::_primitive_kind_t::quad)
        {
            want_index++;
        }
        bool got_end = got_index == moving.record_count;
        bool want_end = want_index == held.record_count;
        if (got_end || want_end)
        {
            if (got_end != want_end)
            {
                snprintf(found, size, "the records of band 0 that are no quad run out at %u in one run and go on in the other", got_end ? got_index : want_index);
            }
            break;
        }
        const zoom_record_t &got = moving.records[got_index++];
        const zoom_record_t &want = held.records[want_index++];
        if (got.kind != want.kind || got.color != want.color || !_zoom_near_pixel(got.rectangle, want.rectangle))
        {
            snprintf(found, size, "record %u (kind %u, color %08x) at %g, %g, %g x %g against the held zoom's (kind %u, color %08x) at %g, %g, %g x %g", got_index - 1, got.kind, got.color, (float64_t)got.rectangle.x,
                     (float64_t)got.rectangle.y, (float64_t)got.rectangle.width, (float64_t)got.rectangle.height, want.kind, want.color, (float64_t)want.rectangle.x, (float64_t)want.rectangle.y,
                     (float64_t)want.rectangle.width, (float64_t)want.rectangle.height);
        }
        g_zoom.moving_records++;
    }
    // the quads, as the box round each clip's
    constexpr uint32_t CLIPS = 256;
    uint32_t got_clips[CLIPS], want_clips[CLIPS];
    rectangle_t got_boxes[CLIPS], want_boxes[CLIPS];
    uint32_t got_count = _zoom_quad_boxes(moving, got_clips, got_boxes, CLIPS);
    uint32_t want_count = _zoom_quad_boxes(held, want_clips, want_boxes, CLIPS);
    if (!found[0] && got_count != want_count)
    {
        snprintf(found, size, "quads under %u clip(s) against the held zoom's %u", got_count, want_count);
    }
    for (uint32_t index = 0; !found[0] && index < got_count; index++)
    {
        if (got_clips[index] != want_clips[index] || !_zoom_near_pixel(got_boxes[index], want_boxes[index]))
        {
            snprintf(found, size, "the quads under clip %u round %g, %g, %g x %g against the held zoom's under clip %u round %g, %g, %g x %g", got_clips[index], (float64_t)got_boxes[index].x, (float64_t)got_boxes[index].y,
                     (float64_t)got_boxes[index].width, (float64_t)got_boxes[index].height, want_clips[index], (float64_t)want_boxes[index].x, (float64_t)want_boxes[index].y, (float64_t)want_boxes[index].width,
                     (float64_t)want_boxes[index].height);
        }
        g_zoom.moving_records++;
    }
}

static void _run_zoom_moving(runner_t *runner, const page_entry_t &entry, page_t *page, assets_t *assets, allocator_t *allocator)
{
    if (_zoom_left_out(entry.kind) == (ZOOM_AT_ORIGIN | ZOOM_MOVED) || _zoom_moving_left_out(entry.kind))
    {
        return;
    }
    float64_t started = now();
    vector2_t size = page->size;
    static const float32_t scales[] = {1.0f, 2.0f};
    constexpr float32_t FROM = 1.5f;
    constexpr float32_t TO = 2.0f;
    for (uint32_t scale_index = 0; scale_index < PYCO_COUNT_OF(scales); scale_index++)
    {
        float32_t scale = scales[scale_index];
        char case_name[256];
        snprintf(case_name, sizeof(case_name), "%s (software, scale %g, the zoom held at %g)", entry.name, (float64_t)scale, (float64_t)TO);
        // the page in its own room, in a window as large as the zoom makes it: a page squeezed
        // into half its room draws little of what it is about - a chart under its least plot
        // draws nothing - and what is not drawn is not held to anything
        vector2_t window = {size.x * TO, size.y * TO};
        page->size = size;
        page->wrap = {};
        page->wrap.zoom = TO;
        image_t held = {};
        rectangle_t held_box = {};
        zoom_solved_t held_solved = {};
        if (!_zoom_picture(runner, case_name, page, assets, false, window, scale, &held, &held_box, &held_solved, allocator))
        {
            _zoom_solved_free(&held_solved, allocator);
            continue;
        }
        snprintf(case_name, sizeof(case_name), "%s (software, scale %g, the zoom from %g to %g in the last frame)", entry.name, (float64_t)scale, (float64_t)FROM, (float64_t)TO);
        page->wrap.from = FROM;
        image_t moving = {};
        rectangle_t moving_box = {};
        zoom_solved_t moving_solved = {};
        if (!_zoom_picture(runner, case_name, page, assets, false, window, scale, &moving, &moving_box, &moving_solved, allocator))
        {
            image_free(&held);
            _zoom_solved_free(&held_solved, allocator);
            _zoom_solved_free(&moving_solved, allocator);
            continue;
        }
        char found[512] = {};
        if (moving_solved.element_count != held_solved.element_count)
        {
            snprintf(found, sizeof(found), "%u element(s) against the held zoom's %u", moving_solved.element_count, held_solved.element_count);
        }
        for (uint32_t index = 0; !found[0] && index < moving_solved.element_count; index++)
        {
            rectangle_t got = moving_solved.elements[index].rectangle;
            rectangle_t want = held_solved.elements[index].rectangle;
            bool near = fabsf(got.x - want.x) <= ZOOM_MOVING_PIXEL && fabsf(got.y - want.y) <= ZOOM_MOVING_PIXEL && fabsf(got.x + got.width - (want.x + want.width)) <= ZOOM_MOVING_PIXEL &&
                        fabsf(got.y + got.height - (want.y + want.height)) <= ZOOM_MOVING_PIXEL;
            if (!near)
            {
                snprintf(found, sizeof(found), "element %u at %g, %g, %g x %g against the held zoom's %g, %g, %g x %g", index, (float64_t)got.x, (float64_t)got.y, (float64_t)got.width, (float64_t)got.height, (float64_t)want.x,
                         (float64_t)want.y, (float64_t)want.width, (float64_t)want.height);
            }
            g_zoom.moving_elements++;
        }
        // band 0's records, each where the held zoom's is within a pixel and of its color - its
        // geometry, which is what a component working at the wrong scale gets wrong, and not its
        // pixels, which an anti-aliased edge a fraction of a pixel along changes by anything. A
        // stroke's quads are held as the box round all of a clip's: how a line is cut into pieces
        // is the tessellator's answer to where its corners fall, and a corner a fraction of a pixel
        // along may be cut otherwise - eight pieces more or fewer across a surface's wires.
        if (!found[0])
        {
            _zoom_moving_records(moving_solved, held_solved, found, sizeof(found));
        }
        g_zoom.moving++;
        if (found[0])
        {
            char base[filesystem::MAXIMUM_PATH];
            snprintf(base, sizeof(base), "%s/%s.zoom_moving_%g", runner->golden_directory, entry.name, (float64_t)scale);
            char path[filesystem::MAXIMUM_PATH];
            snprintf(path, sizeof(path), "%s.actual.png", base);
            image_save_png(moving, path);
            snprintf(path, sizeof(path), "%s_held.actual.png", base);
            image_save_png(held, path);
            char message[1024];
            snprintf(message, sizeof(message), "%s (both pictures written as %s.actual.png and _held.actual.png)", found, base);
            _fail(runner, case_name, message);
            g_zoom.moving_differing++;
        }
        else
        {
            runner->passed++;
        }
        image_free(&moving);
        image_free(&held);
        _zoom_solved_free(&moving_solved, allocator);
        _zoom_solved_free(&held_solved, allocator);
    }
    page->size = size;
    page->wrap = {};
    g_zoom.moving_seconds += now() - started;
}

// ---- the backends ---------------------------------------------------------------------------

static bool _run_software(runner_t *runner, const page_entry_t &entry, page_t *page, allocator_t *allocator)
{
    const char *name = entry.name;
    // The one thing a page may ask of its context beyond the tree: the scale it is drawn at. What
    // `game_scale_page` pictures - a nine-slice's corners on the pixel grid - is a property of the
    // context and cannot be said from inside the frame at all.
    vector2_t size = _page_size(entry);
    ui::context_t context = _software_context(page, size, entry.scale, allocator);
    if (!ui::is_valid(context))
    {
        _fail(runner, name, error());
        return false;
    }
    _run_page(context, page);
    if (g_double.found[0])
    {
        char double_name[256];
        snprintf(double_name, sizeof(double_name), "%s (software, the double)", name);
        _fail(runner, double_name, g_double.found);
    }
    frame_copy_t golden_frame = _copy_frame(context, allocator); // what the page at a zoom of 1 is held to
    bool sized = entry.kind != page_kind_t::tiles || _check_image_size(runner, name, "software", context, page);
    char path[filesystem::MAXIMUM_PATH];
    snprintf(path, sizeof(path), "%s/%s.software.actual.png", runner->golden_directory, name);
    ui::screenshot(context, path);
    bool ok = ui::present(context, page->theme.background);
    uint32_t diagnostic_count = 0;
    ui::diagnostics(context, &diagnostic_count);
    if (diagnostic_count)
    {
        _fail(runner, name, "the page has frame diagnostics");
        ok = false;
    }
    // the picture is taken: the page carried on, for the two runs
    g_runs.pages++;
    _run_unasked(runner, name, context, page);
    _run_rest(runner, name, context, page);
    _golden_ui_destroy(context);
    _run_zoom_one(runner, entry, page, allocator, golden_frame);
    _free_frame(&golden_frame, allocator);
    image_t actual = {};
    if (!ok || !image_load(&actual, allocator_default(), path))
    {
        _fail(runner, name, error());
        return false;
    }
    filesystem::remove(path);
    // read back before it is compared, and in an --update run too: a golden must never be the
    // thing that quietly records a pinhole
    bool whole = (entry.kind != page_kind_t::ribbons || _check_ribbons(runner, name, "software", actual, page->theme.background)) && sized;
    whole = (entry.kind != page_kind_t::strokes || _check_strokes(runner, name, "software", actual, entry.scale, page->theme.background)) && whole;
    whole = (entry.kind != page_kind_t::gradient_render || _check_gradients(runner, name, "software", actual, page, GRADIENT_SOFTWARE_TOLERANCE)) && whole;
    whole = (entry.kind != page_kind_t::sampling || _check_sampling(runner, name, "software", actual, entry.scale, page->theme.background, SAMPLING_SOFTWARE_TOLERANCE)) && whole;
    whole = (entry.kind != page_kind_t::canvas || _check_canvas(runner, name, "software", actual, entry.scale, page, SAMPLING_SOFTWARE_TOLERANCE)) && whole;
    ok = _compare(runner, name, "software", actual, SOFTWARE_TOLERANCE, 0.0f) && whole;
    image_free(&actual);
    return ok;
}

#if !defined(PYCO_NO_GRAPHICS)
// what `upload` asked of the gpu for the page's frame, summed into the run and said per page under --page.
static void _note_weighing(runner_t *runner, const char *name, ui::context_t context)
{
    ui::frame_statistics_t statistics = ui::statistics(context);
    const ui::_context_t *state = ui::_context(context);
    uint64_t uploaded = state ? state->gpu.uploaded_bytes : 0;
    runner->weighed_pages++;
    runner->records += statistics.primitives;
    runner->culled += statistics.culled;
    runner->shaded_pixels += statistics.shaded_pixels;
    runner->clipped_pixels += statistics.clipped_pixels;
    runner->uploaded_bytes += uploaded;
    if (runner->page)
    {
        printf("the weighing of %s: %u record(s), %u culled, %llu pixel(s) shaded, %llu of them walking a clip chain, %llu byte(s) uploaded\n", name, statistics.primitives, statistics.culled, (unsigned long long)statistics.shaded_pixels,
               (unsigned long long)statistics.clipped_pixels, (unsigned long long)uploaded);
    }
}

// --draw-time: the page's uploaded frame drawn `repeats` times into a target of its own, the wait from the
// submit to the read back timed; the least of three tries at 1 and at `repeats`. The read's own cost is in both and
// cancels; what is left is the gpu's time for repeats - 1 draws. Never the compared picture: it is drawn over itself.
static float64_t _draw_wait(graphics::context_t gpu, ui::context_t context, graphics::texture_t target, uint32_t repeats)
{
    float64_t least = 0.0;
    for (uint32_t attempt = 0; attempt < 3; attempt++)
    {
        graphics::commands_t commands = graphics::begin_commands(gpu);
        graphics::pass_description_t pass = {};
        pass.color_targets[0].texture = target;
        pass.color_targets[0].clear = color_t{0.0f, 0.0f, 0.0f, 1.0f};
        pass.label = "draw time";
        graphics::begin_pass(commands, pass);
        for (uint32_t repeat = 0; repeat < repeats; repeat++)
        {
            ui::draw(context, commands, {});
        }
        graphics::end_pass(commands);
        float64_t started = now();
        graphics::submit(commands);
        image_t picture = {};
        bool read = graphics::read_texture(gpu, target, allocator_default(), &picture);
        float64_t waited = now() - started;
        image_free(&picture);
        if (!read)
        {
            return -1.0;
        }
        least = attempt == 0 ? waited : minimum(least, waited);
    }
    return least;
}

static void _time_draw(runner_t *runner, const char *name, graphics::context_t gpu, ui::context_t context, uint32_t width, uint32_t height)
{
    graphics::texture_t target = graphics::make_texture(gpu, {.width = width, .height = height, .format = graphics::texture_format_t::rgba8, .usage = graphics::TEXTURE_USAGE_COLOR_TARGET | graphics::TEXTURE_USAGE_SAMPLED, .label = "draw time"});
    if (!graphics::is_valid(gpu, target))
    {
        _fail(runner, name, error());
        return;
    }
    _draw_wait(gpu, context, target, 1); // warm: the pipeline's shape for this target, the first read
    float64_t once = _draw_wait(gpu, context, target, 1);
    float64_t many = _draw_wait(gpu, context, target, runner->draw_repeats);
    graphics::destroy(gpu, target);
    if (once < 0.0 || many < 0.0)
    {
        _fail(runner, name, "--draw-time: a read back failed");
        return;
    }
    float64_t each = maximum(many - once, 0.0) / (float64_t)(runner->draw_repeats - 1);
    runner->draw_seconds += each;
    runner->timed_pages++;
    // every page's, always: a page that got slower is found by its own line, not by the sum
    printf("the draw time of %s: %.1f us a draw (%u draws in %.3f ms, one in %.3f ms)\n", name, each * 1000000.0, runner->draw_repeats, many * 1000.0, once * 1000.0);
}

// the draws that are not pixel-exact - under a viewport of half the target, through a `transform` that is the
// default projection written out, into a pass of 4 samples resolved - each its own golden, so a step that changes
// what a pixel-exact draw does is seen to leave these as they were (they are drawn as before it, by rule).
enum class draw_shape_t : uint32_t
{
    viewport = 0,
    transform,
    multisample,
};

static bool _check_draw_shape(runner_t *runner, const char *name, graphics::context_t gpu, ui::context_t context, uint32_t width, uint32_t height, color_t clear, draw_shape_t shape)
{
    static const char *const SUFFIXES[3] = {"viewport", "transform", "multisample"};
    char shape_name[256];
    snprintf(shape_name, sizeof(shape_name), "%s.%s", name, SUFFIXES[(uint32_t)shape]);
    graphics::texture_t target = graphics::make_texture(gpu, {.width = width, .height = height, .format = graphics::texture_format_t::rgba8, .usage = graphics::TEXTURE_USAGE_COLOR_TARGET | graphics::TEXTURE_USAGE_SAMPLED, .label = "draw shape"});
    graphics::texture_t samples = {};
    if (shape == draw_shape_t::multisample)
    {
        samples = graphics::make_texture(gpu, {.width = width, .height = height, .format = graphics::texture_format_t::rgba8, .usage = graphics::TEXTURE_USAGE_COLOR_TARGET, .sample_count = 4, .label = "draw shape samples"});
    }
    graphics::commands_t commands = graphics::begin_commands(gpu);
    graphics::pass_description_t pass = {};
    pass.color_targets[0].texture = shape == draw_shape_t::multisample ? samples : target;
    pass.color_targets[0].resolve = shape == draw_shape_t::multisample ? target : graphics::texture_t{};
    pass.color_targets[0].clear = clear;
    pass.label = "draw shape";
    graphics::begin_pass(commands, pass);
    ui::draw_options_t options = {};
    if (shape == draw_shape_t::viewport)
    {
        graphics::viewport(commands, 0.0f, 0.0f, (float32_t)(width / 2), (float32_t)(height / 2));
    }
    else if (shape == draw_shape_t::transform)
    {
        // the default projection, written out: the same picture through the other door
        options.transform = matrix4_identity();
        matrix4_set(options.transform, 0, 0, 2.0f / (float32_t)width);
        matrix4_set(options.transform, 1, 1, -2.0f / (float32_t)height);
        matrix4_set(options.transform, 0, 3, -1.0f);
        matrix4_set(options.transform, 1, 3, 1.0f);
    }
    ui::draw(context, commands, options);
    graphics::end_pass(commands);
    graphics::submit(commands);
    image_t picture = {};
    bool ok = graphics::read_texture(gpu, target, allocator_default(), &picture);
    if (ok)
    {
        ok = _compare(runner, shape_name, "gpu", picture, GPU_TOLERANCE, GPU_DIFFERING_FRACTION);
    }
    else
    {
        _fail(runner, shape_name, error());
    }
    image_free(&picture);
    graphics::destroy(gpu, target);
    if (graphics::is_valid(gpu, samples))
    {
        graphics::destroy(gpu, samples);
    }
    return ok;
}

// **the judge of the verdicts**: every record the gpu's weighing called contained or dropped, checked at
// every pixel centre against the twin of ui.psl's clip arithmetic (`_gpu_rounded_box`, the factor saturate(0.5 - d)).
// A contained record: every clip of its chain exactly 1.0f at every centre of its pixel-exact cover. A dropped one: some
// clip of its chain exactly 0.0f at every centre of its wide cover inside the frame. One failing centre fails the page.
static float32_t _judge_factor(const ui::_frame_t *frame, const ui::_clip_t &clip, vector2_t centre)
{
    vector2_t point = centre;
    if (clip.transform)
    {
        const float32_t *inverse = frame->transforms[clip.transform].inverse;
        point = {inverse[0] * centre.x + inverse[2] * centre.y + inverse[4], inverse[1] * centre.x + inverse[3] * centre.y + inverse[5]};
    }
    return clamp(0.5f - ui::_gpu_rounded_box(point, clip.rectangle, clip.radii), 0.0f, 1.0f);
}

// Whether a pixel centre is inside a convex quad (its edges included, as a fragment on one may be made).
static bool _quad_holds(const vector2_t corners[4], vector2_t point)
{
    float32_t sign = 0.0f;
    for (uint32_t corner = 0; corner < 4; corner++)
    {
        vector2_t a = corners[corner];
        vector2_t b = corners[(corner + 1) % 4];
        float32_t side = (b.x - a.x) * (point.y - a.y) - (b.y - a.y) * (point.x - a.x);
        if (side != 0.0f)
        {
            if (sign != 0.0f && side * sign < 0.0f)
            {
                return false;
            }
            sign = side;
        }
    }
    return true;
}

static void _judge_verdicts(runner_t *runner, const char *name, ui::context_t context)
{
    const ui::_context_t *state = ui::_context(context);
    const ui::_frame_t *frame = state ? ui::_last_ended(state) : nullptr;
    if (!frame || state->gpu.uploaded_frame != frame->number || state->gpu.verdicts.length != frame->primitive_count)
    {
        _fail(runner, name, "the verdicts: the frame shown is not the one weighed");
        return;
    }
    for (uint32_t index = 0; index < frame->primitive_count; index++)
    {
        uint8_t verdict = state->gpu.verdicts.data[index];
        bool contained = (verdict & ui::GPU_VERDICT_CONTAINED) != 0;
        bool dropped = (verdict & ui::GPU_VERDICT_DROPPED) != 0;
        if (!contained && !dropped)
        {
            continue;
        }
        const ui::_primitive_t &primitive = frame->primitives[index];
        vector2_t cover[4];
        ui::_gpu_cover(frame, primitive, contained, (verdict & ui::GPU_VERDICT_TIGHT) != 0, cover);
        float32_t left = maximum(minimum(minimum(cover[0].x, cover[1].x), minimum(cover[2].x, cover[3].x)), 0.0f);
        float32_t top = maximum(minimum(minimum(cover[0].y, cover[1].y), minimum(cover[2].y, cover[3].y)), 0.0f);
        float32_t right = minimum(maximum(maximum(cover[0].x, cover[1].x), maximum(cover[2].x, cover[3].x)), (float32_t)frame->width);
        float32_t bottom = minimum(maximum(maximum(cover[0].y, cover[1].y), maximum(cover[2].y, cover[3].y)), (float32_t)frame->height);
        uint32_t chain[ui::MAXIMUM_CLIP_CHAIN] = {};
        uint32_t depth = 0;
        for (uint32_t clip_index = primitive.header[1]; clip_index && depth < ui::MAXIMUM_CLIP_CHAIN; clip_index = frame->clips[clip_index].parent)
        {
            chain[depth++] = clip_index;
        }
        bool all_zero[ui::MAXIMUM_CLIP_CHAIN];
        for (uint32_t link = 0; link < ui::MAXIMUM_CLIP_CHAIN; link++)
        {
            all_zero[link] = true;
        }
        char message[256] = {};
        for (float32_t y = floorf(top) + 0.5f; y < bottom && !message[0]; y += 1.0f)
        {
            for (float32_t x = floorf(left) + 0.5f; x < right && !message[0]; x += 1.0f)
            {
                vector2_t centre = {x, y};
                if (!_quad_holds(cover, centre))
                {
                    continue;
                }
                runner->judged_centres++;
                for (uint32_t link = 0; link < depth; link++)
                {
                    float32_t factor = _judge_factor(frame, frame->clips[chain[link]], centre);
                    if (contained && factor != 1.0f)
                    {
                        snprintf(message, sizeof(message), "record %u, contained: clip %u's factor at (%g, %g) is %.9g", index, chain[link], (float64_t)x, (float64_t)y, (float64_t)factor);
                        break;
                    }
                    all_zero[link] = all_zero[link] && factor == 0.0f;
                }
            }
        }
        if (dropped && !message[0])
        {
            bool zeroed = false;
            for (uint32_t link = 0; link < depth; link++)
            {
                zeroed = zeroed || all_zero[link];
            }
            if (!zeroed)
            {
                snprintf(message, sizeof(message), "record %u, dropped: no clip of its chain is 0 at every centre of its cover", index);
            }
        }
        if (message[0])
        {
            char case_name[256];
            snprintf(case_name, sizeof(case_name), "%s (the verdicts)", name);
            _fail(runner, case_name, message);
            runner->judged_failures++;
            return;
        }
        runner->judged_contained += contained ? 1 : 0;
        runner->judged_dropped += dropped ? 1 : 0;
    }
}

// the frame drawn with `primitive_limit` at a quarter, a half and three quarters of its records, each its own
// golden - so dropping records at upload is seen to leave "the first N records of the frame" what it was.
static bool _check_draw_limits(runner_t *runner, const char *name, graphics::context_t gpu, ui::context_t context, uint32_t width, uint32_t height, color_t clear)
{
    uint32_t records = ui::statistics(context).primitives;
    bool ok = true;
    for (uint32_t step = 1; step <= 3; step++)
    {
        char limit_name[256];
        snprintf(limit_name, sizeof(limit_name), "%s.limit_%u", name, step);
        graphics::texture_t target = graphics::make_texture(gpu, {.width = width, .height = height, .format = graphics::texture_format_t::rgba8, .usage = graphics::TEXTURE_USAGE_COLOR_TARGET | graphics::TEXTURE_USAGE_SAMPLED, .label = "draw limit"});
        graphics::commands_t commands = graphics::begin_commands(gpu);
        graphics::pass_description_t pass = {};
        pass.color_targets[0].texture = target;
        pass.color_targets[0].clear = clear;
        pass.label = "draw limit";
        graphics::begin_pass(commands, pass);
        ui::draw(context, commands, {.primitive_limit = maximum(records * step / 4, 1u)});
        graphics::end_pass(commands);
        graphics::submit(commands);
        image_t picture = {};
        if (graphics::read_texture(gpu, target, allocator_default(), &picture))
        {
            ok = _compare(runner, limit_name, "gpu", picture, GPU_TOLERANCE, GPU_DIFFERING_FRACTION) && ok;
        }
        else
        {
            _fail(runner, limit_name, error());
            ok = false;
        }
        image_free(&picture);
        graphics::destroy(gpu, target);
    }
    return ok;
}

static bool _run_gpu(runner_t *runner, const page_entry_t &entry, page_t *page, assets_t *assets, allocator_t *allocator)
{
    const char *name = entry.name;
    application::window_t window = application::make_window({.title = "pyco-ui-tests", .width = 64, .height = 64, .no_high_dpi = true, .hidden = true});
    graphics::context_t gpu = graphics::create({.debug = true, .allocator = allocator});
    if (!application::is_valid(window) || !graphics::is_valid(gpu) || !graphics::claim(gpu, window))
    {
        _fail(runner, name, error());
        return false;
    }
    assets->picture_texture = graphics::make_texture(gpu, {.width = assets->picture.width, .height = assets->picture.height, .data = assets->picture.pixels, .data_size = assets->picture.width * assets->picture.height * 4, .label = "picture"});
    assets->atlas_texture = graphics::make_texture(gpu, {.width = assets->atlas.width, .height = assets->atlas.height, .data = assets->atlas.pixels, .data_size = assets->atlas.width * assets->atlas.height * 4, .label = "atlas"});
    assets->texels_texture = graphics::make_texture(gpu, {.width = assets->texels.width, .height = assets->texels.height, .data = assets->texels.pixels, .data_size = assets->texels.width * assets->texels.height * 4, .label = "texels"});
    assets->canvas_texture = graphics::make_texture(gpu, {.width = assets->canvas.width, .height = assets->canvas.height, .data = assets->canvas.pixels, .data_size = assets->canvas.width * assets->canvas.height * 4, .label = "canvas"});
    page->picture = _image_paint(assets, false);
    page->atlas = _image_paint(assets, true);
    page->texels = _texels_paint(assets);
    page->canvas_texture = assets->canvas_texture;
    // The page is `PAGE_WIDTH` x `PAGE_HEIGHT` **points**, so the target it is drawn into is that
    // many device pixels: a page at scale 2 is a golden twice the size, which is the whole of what
    // `game_scale_page` is a picture of.
    vector2_t size = _page_size(entry);
    graphics::texture_t target = graphics::make_texture(gpu, {.width = (uint32_t)(size.x * entry.scale + 0.5f), .height = (uint32_t)(size.y * entry.scale + 0.5f), .format = graphics::texture_format_t::rgba8, .usage = graphics::TEXTURE_USAGE_COLOR_TARGET | graphics::TEXTURE_USAGE_SAMPLED, .label = "page"});
    ui::context_t context = _golden_ui({.allocator = allocator, .graphics = gpu, .backend = ui::backend_t::gpu, .size = size, .scale = entry.scale});
    if (assets->sheet_ready)
    {
        assets->sheet_texture = graphics::make_texture(gpu, {.width = assets->sheet_image.width, .height = assets->sheet_image.height, .data = assets->sheet_image.pixels, .data_size = assets->sheet_image.width * assets->sheet_image.height * 4, .label = "game sheet"});
        ui::register_sheet(context, "game", &assets->sheet, assets->sheet_texture);
    }
    // Motion off, for every page: a golden image must never read the clock, and an animation is
    // a clock by another name. A scale of 0 is not a fast animation - it is the code that exists
    // without motion at all - so every page is drawn exactly as it was before any of this landed,
    // and a page that wants a phase pictured pins `time` and asks for a scale of its own.
    ui::set_motion_scale(context, 0.0f);

    bool ok = ui::is_valid(context) && graphics::is_valid(gpu, target);
    if (ok)
    {
        _run_page(context, page);
        if (g_double.found[0])
        {
            char double_name[256];
            snprintf(double_name, sizeof(double_name), "%s (gpu, the double)", name);
            _fail(runner, double_name, g_double.found);
        }
        ok = entry.kind != page_kind_t::tiles || _check_image_size(runner, name, "gpu", context, page);
        graphics::commands_t commands = graphics::begin_commands(gpu);
        ui::upload(context, commands);
        graphics::pass_description_t pass = {};
        pass.color_targets[0].texture = target;
        pass.color_targets[0].clear = page->theme.background;
        pass.label = "page";
        graphics::begin_pass(commands, pass);
        ui::draw(context, commands, {});
        graphics::end_pass(commands);
        graphics::submit(commands);
        _note_weighing(runner, name, context);
        _judge_verdicts(runner, name, context);
        uint32_t diagnostic_count = 0;
        ui::diagnostics(context, &diagnostic_count);
        if (diagnostic_count)
        {
            _fail(runner, name, "the page has frame diagnostics");
            ok = false;
        }
    }
    else
    {
        _fail(runner, name, error());
    }
    image_t actual = {};
    if (ok && !graphics::read_texture(gpu, target, allocator_default(), &actual))
    {
        _fail(runner, name, error());
        ok = false;
    }
    if (ok)
    {
        bool whole = entry.kind != page_kind_t::ribbons || _check_ribbons(runner, name, "gpu", actual, page->theme.background);
        whole = (entry.kind != page_kind_t::strokes || _check_strokes(runner, name, "gpu", actual, entry.scale, page->theme.background)) && whole;
        whole = (entry.kind != page_kind_t::gradient_render || _check_gradients(runner, name, "gpu", actual, page, GRADIENT_GPU_TOLERANCE)) && whole;
        whole = (entry.kind != page_kind_t::sampling || _check_sampling(runner, name, "gpu", actual, entry.scale, page->theme.background, SAMPLING_GPU_TOLERANCE)) && whole;
        whole = (entry.kind != page_kind_t::canvas || _check_canvas(runner, name, "gpu", actual, entry.scale, page, SAMPLING_GPU_TOLERANCE)) && whole;
        ok = _compare(runner, name, "gpu", actual, GPU_TOLERANCE, GPU_DIFFERING_FRACTION) && whole;
        if (entry.kind == page_kind_t::render || entry.kind == page_kind_t::clip_verdict)
        {
            for (uint32_t shape = 0; shape < 3; shape++)
            {
                ok = _check_draw_shape(runner, name, gpu, context, actual.width, actual.height, page->theme.background, (draw_shape_t)shape) && ok;
            }
            ok = _check_draw_limits(runner, name, gpu, context, actual.width, actual.height, page->theme.background) && ok;
        }
        if (runner->draw_repeats > 1)
        {
            _time_draw(runner, name, gpu, context, actual.width, actual.height);
        }
    }
    image_free(&actual);
    if (ui::is_valid(context))
    {
        _golden_ui_destroy(context);
    }
    graphics::destroy(gpu, target);
    graphics::destroy(gpu, assets->picture_texture);
    graphics::destroy(gpu, assets->atlas_texture);
    graphics::destroy(gpu, assets->texels_texture);
    graphics::destroy(gpu, assets->canvas_texture);
    if (graphics::is_valid(gpu, assets->sheet_texture))
    {
        graphics::destroy(gpu, assets->sheet_texture);
    }
    assets->picture_texture = {};
    assets->atlas_texture = {};
    assets->texels_texture = {};
    assets->canvas_texture = {};
    page->canvas_texture = {};
    assets->sheet_texture = {};
    graphics::destroy(gpu);
    application::destroy(window);
    return ok;
}
#endif

#if !defined(PYCO_NO_GRAPHICS)
// ---- a frame whose rooms on the GPU side were refused ------------------------------
// A check, not a golden: a gpu context over a refusing allocator, a frame of text and boxes, and every allocation of
// the context's that `upload` and `draw` ask - the atlas pages' mirrors, the record chunks - refused in turn. A
// refusal ends that frame undrawn and said, with no hang (a push waiting on a length a refusal left was a loop for
// ever); the frame after, nothing refused, reads back byte for byte as a reference context's same frame, and the
// allocator holds nothing once the context is gone.
static const vector2_t REFUSAL_PAGE_SIZE = {800.0f, 200.0f};

// A context whose text has small atlas pages, so its frames open more of them than the eight the mirror list holds
// from its first room (render_gpu.cpp's create, at list_reserve's least): the mirrors' own room is then asked inside
// `upload`. The text context is the case's allocator's - the atlas's
// refusals are text_atlas_refusals' - and is destroyed with the ui context.
static ui::context_t _refusal_context(allocator_t *allocator, allocator_t *text_allocator, graphics::context_t gpu)
{
    pyco::text::context_t text = pyco::text::create({.allocator = text_allocator, .no_system_fallback = true, .atlas_page_size = 64, .atlas_page_maximum = 32});
    ui::context_t context = ui::create({.allocator = allocator, .graphics = gpu, .text = text, .backend = ui::backend_t::gpu, .size = REFUSAL_PAGE_SIZE, .scale = 1.0f});
    if (!ui::is_valid(context))
    {
        pyco::text::destroy(text);
        return context;
    }
    ui::set_motion_scale(context, 0.0f);
    return context;
}

static void _refusal_destroy(ui::context_t context)
{
    pyco::text::context_t text = ui::text_context(context);
    ui::destroy(context);
    pyco::text::destroy(text);
}

static void _count_errors(void *user_data, log_level_t level, const char *message)
{
    PYCO_UNUSED(message);
    if (level == log_level_t::error)
    {
        (*(uint32_t *)user_data)++;
    }
}

// The atlas is rasterised to a budget a frame, so a frame's glyphs arrive over several: these frames, drawn by
// nobody, bring every page in before the first upload, which is the one asked.
static const uint32_t REFUSAL_WARM_FRAMES = 6;

static void _refusal_frame(ui::context_t context)
{
    ui::builder_t frame = ui::begin(context);
    ui::theme_t theme = ui::theme_tokens(ui::theme_preset_t::default_theme);
    ui::begin_box(frame, {.id = "box", .width = ui::grow(), .height = ui::grow(), .padding = ui::edges(8.0f), .gap = ui::points(6.0f), .style = {.fill = ui::solid(theme.background_raised), .corner_radius = ui::corners(6.0f)}});
    ui::text(frame, "ABCDEFGHIJKLMNOPQRSTUVWXYZ", {.style = {.text = ui::solid(theme.text), .font_size = ui::points(28.0f)}});
    ui::text(frame, "abcdefghijklmnopqrstuvwxyz 0123456789", {.style = {.text = ui::solid(theme.text_muted), .font_size = ui::points(28.0f)}});
    ui::text(frame, "ABCDEFGHIJKLMNOPQRSTUVWXYZ", {.style = {.text = ui::solid(theme.text), .font_size = ui::points(36.0f)}}); // a size is an entry of its own: past eight pages of 64
    ui::end_box(frame);
    ui::end(frame);
}

static void _refusal_warm(ui::context_t context)
{
    for (uint32_t frame = 0; frame < REFUSAL_WARM_FRAMES; frame++)
    {
        _refusal_frame(context); // a frame never drawn gives its atlas hold back at the next begin
    }
}

// The context's last frame uploaded and drawn into `target`, then read back. False when the read itself failed.
static bool _refusal_draw(graphics::context_t gpu, ui::context_t context, graphics::texture_t target, image_t *picture)
{
    graphics::commands_t commands = graphics::begin_commands(gpu);
    ui::upload(context, commands);
    graphics::pass_description_t pass = {};
    pass.color_targets[0].texture = target;
    pass.color_targets[0].clear = color_t{0.0f, 0.0f, 0.0f, 1.0f};
    pass.label = "refusal";
    graphics::begin_pass(commands, pass);
    ui::draw(context, commands, {});
    graphics::end_pass(commands);
    graphics::submit(commands);
    return graphics::read_texture(gpu, target, allocator_default(), picture);
}

static bool _same_picture(const image_t &first, const image_t &second)
{
    return first.width == second.width && first.height == second.height && first.pixels && second.pixels && memcmp(first.pixels, second.pixels, (size_t)first.width * first.height * 4) == 0;
}

// ---- the upload writes what the frame holds ----------------------------------
// A check, not a page: a frame of N records uploads N * 128 bytes of records and the three tables' own sizes, not their
// buffers' capacities - graphics' own count of the frame's bytes says so; a frame that grows past a buffer's capacity,
// then one that shrinks, draw the pictures a fresh context draws of them; and two frames drawn back to back, the
// second uploaded while the first may still be in flight, each draw their own.
static const vector2_t UPLOAD_EXACT_SIZE = {200.0f, 100.0f};

static void _upload_exact_frame(ui::context_t context, uint32_t boxes, uint32_t palette)
{
    ui::builder_t frame = ui::begin(context);
    ui::element_t element = ui::box(frame, {.id = "upload", .width = ui::fixed(UPLOAD_EXACT_SIZE.x), .height = ui::fixed(UPLOAD_EXACT_SIZE.y), .style = {.fill = ui::solid({0.0f, 0.0f, 0.0f, 1.0f})}});
    ui::render_buffer_t buffer = ui::element_render(frame, element);
    for (uint32_t box = 0; box < boxes; box++)
    {
        float32_t hue = (float32_t)((box * 37u + palette * 101u) % 360u);
        color_t color = color_from_hsv(hue, 0.7f, 0.9f); // degrees
        ui::add_rect(buffer, {10.0f * (float32_t)(box % 20u), 6.0f * (float32_t)(box / 20u % 16u), 9.0f, 5.0f}, {.fill = ui::solid(color)});
    }
    ui::end(frame);
}

static ui::context_t _upload_exact_context(allocator_t *allocator, graphics::context_t gpu)
{
    ui::context_t context = ui::create({.allocator = allocator, .graphics = gpu, .backend = ui::backend_t::gpu, .size = UPLOAD_EXACT_SIZE, .scale = 1.0f});
    if (ui::is_valid(context))
    {
        ui::set_motion_scale(context, 0.0f);
    }
    return context;
}

// The context's last frame uploaded and drawn into `target` on the given commands.
static void _upload_exact_draw(ui::context_t context, graphics::commands_t commands, graphics::texture_t target)
{
    ui::upload(context, commands);
    graphics::pass_description_t pass = {};
    pass.color_targets[0].texture = target;
    pass.color_targets[0].clear = color_t{0.2f, 0.2f, 0.2f, 1.0f};
    pass.label = "upload exact";
    graphics::begin_pass(commands, pass);
    ui::draw(context, commands, {});
    graphics::end_pass(commands);
}

// A fresh context's picture of the frame of `boxes` in `palette`: what a context whose buffers never held another draws.
static bool _upload_exact_reference(allocator_t *allocator, graphics::context_t gpu, graphics::texture_t target, uint32_t boxes, uint32_t palette, image_t *picture)
{
    ui::context_t fresh = _upload_exact_context(allocator, gpu);
    if (!ui::is_valid(fresh))
    {
        return false;
    }
    _upload_exact_frame(fresh, boxes, palette);
    graphics::commands_t commands = graphics::begin_commands(gpu);
    _upload_exact_draw(fresh, commands, target);
    graphics::submit(commands);
    bool read = graphics::read_texture(gpu, target, allocator_default(), picture);
    ui::destroy(fresh);
    return read;
}

static void _run_gpu_upload_exact(runner_t *runner, allocator_t *allocator)
{
    const char *name = "gpu_upload_exact";
    graphics::context_t gpu = graphics::create({.debug = true, .allocator = allocator});
    ui::context_t context = graphics::is_valid(gpu) ? _upload_exact_context(allocator, gpu) : ui::context_t{};
    graphics::texture_description_t description = {.width = (uint32_t)UPLOAD_EXACT_SIZE.x, .height = (uint32_t)UPLOAD_EXACT_SIZE.y, .format = graphics::texture_format_t::rgba8, .usage = graphics::TEXTURE_USAGE_COLOR_TARGET | graphics::TEXTURE_USAGE_SAMPLED, .label = "upload exact"};
    graphics::texture_t targets[3] = {};
    for (uint32_t target_index = 0; target_index < 3 && graphics::is_valid(gpu); target_index++)
    {
        targets[target_index] = graphics::make_texture(gpu, description);
    }
    if (!ui::is_valid(context) || !graphics::is_valid(gpu, targets[0]) || !graphics::is_valid(gpu, targets[1]) || !graphics::is_valid(gpu, targets[2]))
    {
        _fail(runner, name, error());
        return;
    }
    const ui::_context_t *state = ui::_context(context);
    char message[512] = {};
    // the frames in turn: 7 records (a buffer of the least capacity, 256), 300 (past it: made again at 512), 7 again
    const uint32_t BOXES[4] = {7, 7, 300, 7};
    for (uint32_t step = 0; step < 4 && !message[0]; step++)
    {
        _upload_exact_frame(context, BOXES[step], step);
        graphics::end_frame(graphics::begin_frame(gpu)); // what was submitted before - a reference's draw - is the frame before's
        graphics::commands_t frame = graphics::begin_frame(gpu);
        _upload_exact_draw(context, frame, targets[0]);
        graphics::end_frame(frame);
        graphics::statistics_t statistics = graphics::statistics(gpu);
        const ui::_frame_t *shown = ui::_last_ended(state);
        uint64_t expected = (uint64_t)state->gpu.staged.length * sizeof(ui::_primitive_t) + (uint64_t)shown->clip_count * sizeof(ui::_clip_t) + (uint64_t)shown->transform_count * sizeof(ui::_transform_t) +
                            (uint64_t)shown->gradient_count * sizeof(ui::_gradient_entry_t);
        // the first frame also carries the context's own first uploads (its white and checkerboard textures)
        if (step > 0 && (statistics.bytes_uploaded != expected || state->gpu.uploaded_bytes != expected))
        {
            snprintf(message, sizeof(message), "frame %u of %u record(s): graphics counted %llu byte(s), the ui %llu, the frame holds %llu", step, BOXES[step], (unsigned long long)statistics.bytes_uploaded,
                     (unsigned long long)state->gpu.uploaded_bytes, (unsigned long long)expected);
            break;
        }
        image_t picture = {};
        image_t reference = {};
        bool read = graphics::read_texture(gpu, targets[0], allocator_default(), &picture) && _upload_exact_reference(allocator, gpu, targets[1], BOXES[step], step, &reference);
        if (!read || !_same_picture(picture, reference))
        {
            snprintf(message, sizeof(message), "frame %u of %u record(s): %s", step, BOXES[step], read ? "the picture is not a fresh context's" : error());
        }
        image_free(&picture);
        image_free(&reference);
    }
    // two frames back to back: the first submitted and not waited for, the second uploaded over it
    if (!message[0])
    {
        _upload_exact_frame(context, 300, 7);
        graphics::commands_t first = graphics::begin_commands(gpu);
        _upload_exact_draw(context, first, targets[0]);
        graphics::submit(first);
        _upload_exact_frame(context, 9, 8);
        graphics::commands_t second = graphics::begin_commands(gpu);
        _upload_exact_draw(context, second, targets[2]);
        graphics::submit(second);
        image_t pictures[2] = {};
        image_t references[2] = {};
        bool read = graphics::read_texture(gpu, targets[0], allocator_default(), &pictures[0]) && graphics::read_texture(gpu, targets[2], allocator_default(), &pictures[1]) &&
                    _upload_exact_reference(allocator, gpu, targets[1], 300, 7, &references[0]) && _upload_exact_reference(allocator, gpu, targets[1], 9, 8, &references[1]);
        if (!read || !_same_picture(pictures[0], references[0]) || !_same_picture(pictures[1], references[1]))
        {
            snprintf(message, sizeof(message), "two frames back to back: %s", read ? "a picture is not a fresh context's" : error());
        }
        for (uint32_t picture_index = 0; picture_index < 2; picture_index++)
        {
            image_free(&pictures[picture_index]);
            image_free(&references[picture_index]);
        }
    }
    printf("the upload writes what the frame holds: %s\n", message[0] ? message : "frames of 7, 300 and 7 records, each its own bytes and a fresh context's picture; two back to back each its own");
    if (message[0])
    {
        _fail(runner, name, message);
    }
    else
    {
        runner->passed++;
    }
    ui::destroy(context);
    for (uint32_t target_index = 0; target_index < 3; target_index++)
    {
        graphics::destroy(gpu, targets[target_index]);
    }
    graphics::destroy(gpu);
}

static void _run_gpu_refusals(runner_t *runner, allocator_t *allocator)
{
    const char *name = "gpu_mirror_refusals";
    application::window_t window = application::make_window({.title = "pyco-ui-tests refusals", .width = 64, .height = 64, .no_high_dpi = true, .hidden = true});
    graphics::context_t gpu = graphics::create({.debug = true, .allocator = allocator});
    if (!application::is_valid(window) || !graphics::is_valid(gpu) || !graphics::claim(gpu, window))
    {
        _fail(runner, name, error());
        return;
    }
    graphics::texture_t target = graphics::make_texture(gpu, {.width = (uint32_t)REFUSAL_PAGE_SIZE.x, .height = (uint32_t)REFUSAL_PAGE_SIZE.y, .format = graphics::texture_format_t::rgba8, .usage = graphics::TEXTURE_USAGE_COLOR_TARGET | graphics::TEXTURE_USAGE_SAMPLED, .label = "refusal"});
    uint32_t errors = 0;
    log_add_sink({_count_errors, &errors});

    // the reference: the frame drawn twice, the second kept - the frame a refused one is followed by
    image_t expected = {};
    ui::context_t reference = _refusal_context(allocator, allocator, gpu);
    _refusal_warm(reference);
    uint32_t pages = pyco::text::atlas_page_count(ui::text_context(reference)); // what the first upload mirrors
    image_t first = {};
    bool drawn = _refusal_draw(gpu, reference, target, &first);
    image_free(&first);
    _refusal_frame(reference);
    drawn = drawn && _refusal_draw(gpu, reference, target, &expected);
    _refusal_destroy(reference);

    uint32_t refusals = 0;
    bool held = false;
    bool each_said = true;
    bool each_redrawn = true;
    bool each_freed = true;
    for (uint64_t call = 1; drawn && call <= 64 && !held; call++)
    {
        refusing_allocator_t state = {.backing = allocator};
        allocator_t refusing = refusing_allocator(&state);
        ui::context_t context = _refusal_context(&refusing, allocator, gpu);
        _refusal_warm(context);
        uint32_t errors_before = errors;
        state.refuse_call = state.calls + call;
        image_t picture = {};
        bool read = _refusal_draw(gpu, context, target, &picture);
        bool refused = state.refused > 0;
        state.refuse_call = 0;
        if (!refused)
        {
            held = read && _same_picture(picture, expected);
        }
        else
        {
            refusals++;
            each_said = each_said && errors > errors_before;
            image_free(&picture);
            _refusal_frame(context);
            read = _refusal_draw(gpu, context, target, &picture);
            each_redrawn = each_redrawn && read && _same_picture(picture, expected);
        }
        image_free(&picture);
        _refusal_destroy(context);
        each_freed = each_freed && state.blocks == 0;
    }
    log_remove_sink(&errors);
    image_free(&expected);
    printf("the gpu side over refused rooms, %u atlas page(s): %u allocation(s) refused in turn, each frame undrawn and said, the next drawn as the reference's\n", pages, refusals);
    if (!drawn || pages <= 8)
    {
        _fail(runner, name, drawn ? "the frame opened too few atlas pages to ask the mirrors' room" : "the reference frame was not drawn");
    }
    else if (!held || refusals == 0 || !each_said || !each_redrawn || !each_freed)
    {
        char message[256];
        snprintf(message, sizeof(message), "held %d, %u refusal(s), said %d, redrawn %d, freed %d", held, refusals, each_said, each_redrawn, each_freed);
        _fail(runner, name, message);
    }
    else
    {
        runner->passed++;
    }
    graphics::destroy(gpu, target);
    graphics::destroy(gpu);
    application::destroy(window);
}

// ---- a frame abandoned in end's call, drawn on the gpu -----------------
// A check, not a golden: each call of frame two's window, begin to end - its declaration's rooms and its end's, the
// emission's among them - refused in turn, on a gpu context of its own. A frame abandoned there uploads nothing of its
// own: what is drawn is frame one's picture, byte for byte, and the frame after, nothing refused, is frame two's.
static void _abandoned_gpu_frame(ui::context_t context, const char *words)
{
    ui::builder_t frame = ui::begin(context);
    ui::theme_t theme = ui::theme_tokens(ui::theme_preset_t::default_theme);
    ui::begin_box(frame, {.id = "box", .width = ui::grow(), .height = ui::grow(), .padding = ui::edges(8.0f), .gap = ui::points(6.0f), .style = {.fill = ui::solid(theme.background_raised), .corner_radius = ui::corners(6.0f)}});
    ui::text(frame, words, {.style = {.text = ui::solid(theme.text), .font_size = ui::points(28.0f)}});
    ui::box(frame, {.id = "bar", .width = ui::fixed(120.0f), .height = ui::fixed(10.0f), .style = {.fill = ui::gradient(theme.accent, theme.text)}});
    ui::end_box(frame);
    ui::end(frame);
}

static void _abandoned_gpu_said(void *user_data, log_level_t level, const char *message)
{
    if (level == log_level_t::error && strstr(message, "the frame is abandoned"))
    {
        (*(uint32_t *)user_data)++;
    }
}

// A swept context on a text context warmed by another: the atlas holds both texts' glyphs before the swept context
// draws, and the swept context's two frames are each the first in its slot, on blocks of one allocation, so every room
// of frame two reaches the backing - a slot that built a frame before would hand frame two its kept blocks.
static ui::context_t _abandoned_gpu_context(allocator_t *allocator, allocator_t *refusing, graphics::context_t gpu, pyco::text::context_t *text)
{
    *text = pyco::text::create({.allocator = allocator, .no_system_fallback = true, .atlas_page_size = 64, .atlas_page_maximum = 32});
    ui::context_t warm = ui::create({.allocator = allocator, .graphics = gpu, .text = *text, .backend = ui::backend_t::gpu, .size = REFUSAL_PAGE_SIZE, .scale = 1.0f});
    ui::set_motion_scale(warm, 0.0f);
    for (uint32_t frame = 0; frame < REFUSAL_WARM_FRAMES; frame++)
    {
        _abandoned_gpu_frame(warm, "first ABCDEF");
        _abandoned_gpu_frame(warm, "second GHIJKL");
    }
    ui::destroy(warm);
    ui::context_t context = ui::create({.allocator = refusing, .graphics = gpu, .text = *text, .backend = ui::backend_t::gpu, .size = REFUSAL_PAGE_SIZE, .scale = 1.0f});
    ui::set_motion_scale(context, 0.0f);
    ui::_context_t *state = ui::_context(context);
    for (uint32_t slot = 0; slot < 2; slot++)
    {
        state->frames[slot].arena.block_size = 1;
    }
    return context;
}

static void _run_gpu_abandoned(runner_t *runner, allocator_t *allocator)
{
    const char *name = "gpu_abandoned_emission";
    application::window_t window = application::make_window({.title = "pyco-ui-tests abandoned", .width = 64, .height = 64, .no_high_dpi = true, .hidden = true});
    graphics::context_t gpu = graphics::create({.debug = true, .allocator = allocator});
    if (!application::is_valid(window) || !graphics::is_valid(gpu) || !graphics::claim(gpu, window))
    {
        _fail(runner, name, error());
        return;
    }
    graphics::texture_t target = graphics::make_texture(gpu, {.width = (uint32_t)REFUSAL_PAGE_SIZE.x, .height = (uint32_t)REFUSAL_PAGE_SIZE.y, .format = graphics::texture_format_t::rgba8, .usage = graphics::TEXTURE_USAGE_COLOR_TARGET | graphics::TEXTURE_USAGE_SAMPLED, .label = "abandoned"});
    uint32_t said = 0;
    log_add_sink({_abandoned_gpu_said, &said});

    // the reference: frame one's picture and frame two's, and the calls of frame two's window
    image_t first = {};
    image_t second = {};
    uint64_t window_calls = 0;
    bool drawn = false;
    {
        refusing_allocator_t state = {.backing = allocator};
        allocator_t refusing = refusing_allocator(&state);
        pyco::text::context_t text = {};
        ui::context_t context = _abandoned_gpu_context(allocator, &refusing, gpu, &text);
        _abandoned_gpu_frame(context, "first ABCDEF");
        drawn = _refusal_draw(gpu, context, target, &first);
        uint64_t before = state.calls;
        _abandoned_gpu_frame(context, "second GHIJKL");
        window_calls = state.calls - before;
        drawn = drawn && _refusal_draw(gpu, context, target, &second);
        ui::destroy(context);
        pyco::text::destroy(text);
    }

    uint32_t abandoned = 0;
    bool kept_drawn = true;
    bool next_drawn = true;
    bool freed = true;
    for (uint64_t call = 1; drawn && call <= window_calls; call++)
    {
        refusing_allocator_t state = {.backing = allocator};
        allocator_t refusing = refusing_allocator(&state);
        pyco::text::context_t text = {};
        ui::context_t context = _abandoned_gpu_context(allocator, &refusing, gpu, &text);
        _abandoned_gpu_frame(context, "first ABCDEF");
        image_t picture = {};
        bool read = _refusal_draw(gpu, context, target, &picture);
        image_free(&picture);
        uint32_t said_before = said;
        state.refuse_call = state.calls + call;
        _abandoned_gpu_frame(context, "second GHIJKL");
        state.refuse_call = 0;
        if (said > said_before)
        {
            abandoned++;
            read = read && _refusal_draw(gpu, context, target, &picture);
            kept_drawn = kept_drawn && read && _same_picture(picture, first); // frame one's: nothing of the abandoned frame's
            image_free(&picture);
            _abandoned_gpu_frame(context, "second GHIJKL");
            read = _refusal_draw(gpu, context, target, &picture);
            next_drawn = next_drawn && read && _same_picture(picture, second);
            image_free(&picture);
        }
        ui::destroy(context);
        pyco::text::destroy(text);
        freed = freed && state.blocks == 0;
    }
    log_remove_sink(&said);
    image_free(&first);
    image_free(&second);
    printf("a frame abandoned in its window, drawn on the gpu: %llu call(s), %u abandoned, each drawn as the frame before %d, the next drawn as its own %d\n", (unsigned long long)window_calls, abandoned, kept_drawn, next_drawn);
    if (!drawn || abandoned == 0 || !kept_drawn || !next_drawn || !freed)
    {
        char message[256];
        snprintf(message, sizeof(message), "drawn %d, %u abandoned, kept %d, next %d, freed %d", drawn, abandoned, kept_drawn, next_drawn, freed);
        _fail(runner, name, message);
    }
    else
    {
        runner->passed++;
    }
    graphics::destroy(gpu, target);
    graphics::destroy(gpu);
    application::destroy(window);
}
#endif

int main(int argument_count, char **arguments)
{
    runner_t runner = {};
    runner.software = true;
    runner.gpu = true;
    for (int argument_index = 1; argument_index < argument_count; argument_index++)
    {
        if (strcmp(arguments[argument_index], "--update") == 0)
        {
            runner.update = true;
        }
        else if (strcmp(arguments[argument_index], "--software") == 0)
        {
            runner.gpu = false;
        }
        else if (strcmp(arguments[argument_index], "--gpu") == 0)
        {
            runner.software = false;
        }
        else if (strcmp(arguments[argument_index], "--zoom") == 0)
        {
            runner.zoom = true;
        }
        else if (strcmp(arguments[argument_index], "--page") == 0 && argument_index + 1 < argument_count)
        {
            runner.page = arguments[++argument_index];
        }
        else if (strcmp(arguments[argument_index], "--golden") == 0 && argument_index + 1 < argument_count)
        {
            runner.golden = arguments[++argument_index];
        }
        else if (strcmp(arguments[argument_index], "--tolerance") == 0 && argument_index + 1 < argument_count)
        {
            runner.tolerance_set = true;
            runner.tolerance = (uint32_t)strtoul(arguments[++argument_index], nullptr, 10);
        }
        else if (strcmp(arguments[argument_index], "--draw-time") == 0 && argument_index + 1 < argument_count)
        {
            runner.draw_repeats = (uint32_t)strtoul(arguments[++argument_index], nullptr, 10);
        }
    }
#if defined(PYCO_NO_GRAPHICS)
    runner.gpu = false;
#endif
    if (runner.golden)
    {
        snprintf(runner.golden_directory, sizeof(runner.golden_directory), "%s", runner.golden);
    }
    else
    {
        snprintf(runner.golden_directory, sizeof(runner.golden_directory), "%s/golden/%s", PYCO_UI_TESTS_DIR, PYCO_UI_TESTS_PLATFORM);
    }
    if (runner.update)
    {
        filesystem::make_directory(runner.golden_directory);
    }
    application::init();

    tracking_allocator_t tracking = {};
    tracking_init(&tracking, {});
    allocator_t allocator = tracking_allocator(&tracking);
    tracking_set_scope(&tracking, "ui-tests");

    assets_t assets = {};
    _make_assets(&assets, &allocator);
    _load_sheet(&assets, &allocator);
    _load_color_fonts(&assets, &allocator);
    page_t page = {};
    page.assets = &assets;
    page.allocator = &allocator;
    page.tree_main.allocator = &allocator; // the runner is leak-checked: the trees allocate through it
    page.tree_filtered.allocator = &allocator;
    page.tree_rename.allocator = &allocator;
    page.drag_tree.allocator = &allocator;
    page.table_wide.allocator = &allocator;
    page.nodes_outline.tree.allocator = &allocator;
    page.nodes_properties.allocator = &allocator;
    page.table_narrow.allocator = &allocator;
    page.theme = ui::theme_tokens(ui::theme_preset_t::default_theme);
    page.game.volume = 60.0f;
    page.game.sound_on = true;
    page.game.tab = 1;
    page.picture = _image_paint(&assets, false);
    page.atlas = _image_paint(&assets, true);
    page.texels = _texels_paint(&assets);
    // the curves the page draws. Each is a different set of tangent modes,
    // because the modes are what tells one kind of curve from another - a tone curve is every
    // point `automatic`, an easing is two `free` handles, and a step is `constant`.
    page.curve_tone.allocator = &allocator; // the runner is leak-checked: every curve allocates through it
    page.curve_easing_shape.allocator = &allocator;
    page.curve_step.allocator = &allocator;
    page.curve_field_value.allocator = &allocator;
    page.curve_red.allocator = &allocator;
    page.curve_green.allocator = &allocator;
    page.curve_blue.allocator = &allocator;
    ui::curve_add(&page.curve_tone, {.position = {0.0f, 0.0f}, .in_mode = ui::curve_tangent_t::automatic, .out_mode = ui::curve_tangent_t::automatic});
    ui::curve_add(&page.curve_tone, {.position = {0.38f, 0.22f}, .in_mode = ui::curve_tangent_t::automatic, .out_mode = ui::curve_tangent_t::automatic});
    ui::curve_add(&page.curve_tone, {.position = {1.0f, 1.0f}, .in_mode = ui::curve_tangent_t::automatic, .out_mode = ui::curve_tangent_t::automatic});
    ui::curve_set_easing(&page.curve_easing_shape, ui::easing_kind_t::out_back);
    // A back ease overshoots its endpoint, so the y domain is widened to hold it - which is what
    // an easing editor does, and what puts a non-unit domain in the picture as well. The domain is
    // the editor's extent and never a clamp on what the curve evaluates to, so this changes the
    // view and nothing else.
    page.curve_easing_shape.minimum_y = -0.2f;
    page.curve_easing_shape.maximum_y = 1.2f;
    ui::curve_add(&page.curve_step, {.position = {0.0f, 0.2f}, .out_mode = ui::curve_tangent_t::constant});
    ui::curve_add(&page.curve_step, {.position = {0.35f, 0.65f}, .out_mode = ui::curve_tangent_t::constant});
    ui::curve_add(&page.curve_step, {.position = {0.7f, 0.35f}, .out_mode = ui::curve_tangent_t::constant});
    ui::curve_add(&page.curve_step, {.position = {1.0f, 0.9f}});
    ui::curve_set_easing(&page.curve_field_value, ui::easing_kind_t::out_cubic);
    _make_gradient_runs(&page);
    ui::curve_add(&page.curve_red, {.position = {0.0f, 0.0f}, .in_mode = ui::curve_tangent_t::automatic, .out_mode = ui::curve_tangent_t::automatic});
    ui::curve_add(&page.curve_red, {.position = {0.45f, 0.62f}, .in_mode = ui::curve_tangent_t::automatic, .out_mode = ui::curve_tangent_t::automatic});
    ui::curve_add(&page.curve_red, {.position = {1.0f, 1.0f}, .in_mode = ui::curve_tangent_t::automatic, .out_mode = ui::curve_tangent_t::automatic});
    ui::curve_add(&page.curve_green, {.position = {0.0f, 0.0f}, .in_mode = ui::curve_tangent_t::automatic, .out_mode = ui::curve_tangent_t::automatic});
    ui::curve_add(&page.curve_green, {.position = {0.5f, 0.5f}, .in_mode = ui::curve_tangent_t::automatic, .out_mode = ui::curve_tangent_t::automatic});
    ui::curve_add(&page.curve_green, {.position = {1.0f, 1.0f}, .in_mode = ui::curve_tangent_t::automatic, .out_mode = ui::curve_tangent_t::automatic});
    ui::curve_add(&page.curve_blue, {.position = {0.0f, 0.0f}, .in_mode = ui::curve_tangent_t::automatic, .out_mode = ui::curve_tangent_t::automatic});
    ui::curve_add(&page.curve_blue, {.position = {0.55f, 0.36f}, .in_mode = ui::curve_tangent_t::automatic, .out_mode = ui::curve_tangent_t::automatic});
    ui::curve_add(&page.curve_blue, {.position = {1.0f, 1.0f}, .in_mode = ui::curve_tangent_t::automatic, .out_mode = ui::curve_tangent_t::automatic});
    // The image is **generated from a fixed seed** and never loaded: a golden
    // that read a file would depend on that file, and what this needs is a shape - a gradient with
    // noise over it, clipped at both ends so the clipping marks have something to light for.
    {
        image_t source = {};
        source.width = 128;
        source.height = 96;
        source.allocator = &allocator;
        source.pixels = allocate_array<uint8_t>(&allocator, (size_t)source.width * source.height * 4);
        random_t noise = {};
        random_seed(&noise, 024006);
        for (uint32_t row = 0; row < source.height; row++)
        {
            for (uint32_t column = 0; column < source.width; column++)
            {
                // A hump, not a flat ramp: a ramp spread over 256 bins is 48 pixels a bin, and
                // beside a clipped end of several hundred the whole of it is a flat line. What
                // this has to picture is a distribution, so it has one - and the ends are clipped
                // *deliberately but lightly*, about one pixel in eighty, which is enough for the
                // clipping marks to light and not enough to flatten everything else.
                uint32_t index = row * source.width + column;
                float32_t ramp = (float32_t)column / (float32_t)(source.width - 1);
                float32_t shade = clamp(0.30f + 0.34f * ramp + random_range(&noise, -0.10f, 0.10f), 0.0f, 1.0f);
                uint8_t *pixel = source.pixels + (size_t)index * 4;
                pixel[0] = (uint8_t)(clamp(shade * 1.12f, 0.0f, 1.0f) * 255.0f);
                pixel[1] = (uint8_t)(shade * 255.0f);
                pixel[2] = (uint8_t)(clamp(shade * 0.82f + 0.06f, 0.0f, 1.0f) * 255.0f);
                pixel[3] = 255;
                // The clipped samples are **pure** black and pure white, all three channels: a
                // pixel clipped in one channel alone leaves the luminance short of either end, and
                // the "logarithmic, clipped" strip is a luminance strip whose marks would then light
                // for nothing - which is what its label claimed while they did not.
                if ((index % 83) == 0 || (index % 79) == 0)
                {
                    uint8_t tone = (index % 83) == 0 ? 0 : 255;
                    pixel[0] = tone;
                    pixel[1] = tone;
                    pixel[2] = tone;
                }
            }
        }
        ui::histogram_init(&page.histogram, &allocator, 256, ui::HISTOGRAM_IMAGE_CHANNELS);
        ui::histogram_add_image(&page.histogram, source);
        image_free(&source);
    }
    // the waveform page's sound, **generated from a fixed seed** like the image
    // above: two seconds of stereo - a chirp under a swelling and fading envelope on the left, and a
    // tone struck at the start and decaying on the right with a little noise over it, so a column of
    // the envelope has an RMS body inside its extremes rather than the two being one line.
    {
        page.waveform_frames = WAVEFORM_PAGE_RATE * 2;
        page.waveform_sound = allocate_array<float32_t>(&allocator, (size_t)page.waveform_frames * 2);
        random_t noise = {};
        random_seed(&noise, 024005);
        for (uint32_t frame = 0; frame < page.waveform_frames; frame++)
        {
            float64_t time = (float64_t)frame / (float64_t)WAVEFORM_PAGE_RATE;
            float64_t swell = sin(3.14159265358979323846 * time / 2.0);
            float64_t chirp = sin(2.0 * 3.14159265358979323846 * (40.0 + 230.0 * time) * time) * 0.85 * swell * swell;
            float64_t tone = sin(2.0 * 3.14159265358979323846 * 110.0 * time) * 0.9 * exp(-1.6 * time) + (float64_t)random_range(&noise, -0.04f, 0.04f);
            page.waveform_sound[(size_t)frame * 2] = (float32_t)chirp;
            page.waveform_sound[(size_t)frame * 2 + 1] = (float32_t)tone;
        }
    }
    page.curve_photoshop.allocator = &allocator;
    ui::curve_add(&page.curve_photoshop, {.position = {0.0f, 0.0f}, .in_mode = ui::curve_tangent_t::automatic, .out_mode = ui::curve_tangent_t::automatic});
    ui::curve_add(&page.curve_photoshop, {.position = {0.52f, 0.36f}, .in_mode = ui::curve_tangent_t::automatic, .out_mode = ui::curve_tangent_t::automatic});
    ui::curve_add(&page.curve_photoshop, {.position = {1.0f, 1.0f}, .in_mode = ui::curve_tangent_t::automatic, .out_mode = ui::curve_tangent_t::automatic});

    uint32_t selected = 0;
    page_kind_t zoomed[PAGE_COUNT] = {}; // the page kinds the zoom's property has been asked of: once a kind, whatever scales its pictures are at
    uint32_t zoomed_count = 0;
    for (uint32_t page_index = 0; page_index < PAGE_COUNT; page_index++)
    {
        const page_entry_t &entry = PAGES[page_index];
        if (!_page_selected(runner, entry))
        {
            continue;
        }
        selected++;
        page.kind = entry.kind;
        page.size = _page_size(entry);
        if (runner.software)
        {
            _run_software(&runner, entry, &page, &allocator);
            bool asked = false;
            for (uint32_t kind_index = 0; kind_index < zoomed_count; kind_index++)
            {
                asked = asked || zoomed[kind_index] == entry.kind;
            }
            if (!asked && runner.zoom)
            {
                zoomed[zoomed_count++] = entry.kind;
                _run_zoom_property(&runner, entry, &page, &assets, &allocator);
                _run_zoom_moving(&runner, entry, &page, &assets, &allocator);
            }
        }
#if !defined(PYCO_NO_GRAPHICS)
        if (runner.gpu)
        {
            _run_gpu(&runner, entry, &page, &assets, &allocator);
        }
#endif
        test_peak_memory_case("pyco-ui-tests", entry.name); // the pages behind the run's peak, named
    }
#if !defined(PYCO_NO_GRAPHICS)
    if (runner.gpu && (!runner.page || strcmp(runner.page, "gpu_mirror_refusals") == 0)) // a check, not a page: --page asks it alone
    {
        selected++;
        _run_gpu_refusals(&runner, &allocator);
    }
    if (runner.gpu && (!runner.page || strcmp(runner.page, "gpu_abandoned_emission") == 0)) // the same: a check, not a page
    {
        selected++;
        _run_gpu_abandoned(&runner, &allocator);
    }
    if (runner.gpu && (!runner.page || strcmp(runner.page, "gpu_upload_exact") == 0)) // the same: a check, not a page
    {
        selected++;
        _run_gpu_upload_exact(&runner, &allocator);
    }
#endif
    if (runner.page && selected == 0)
    {
        char message[256];
        snprintf(message, sizeof(message), "no page is named '%s'", runner.page);
        _fail(&runner, "--page", message);
    }
#if !defined(PYCO_NO_GRAPHICS)
    _zoom_device_free();
#endif
    _free_assets(&assets);
    _free_color_fonts(&assets, &allocator);
    ui::clear_tags(&page.tags);
    ui::clear_tags(&page.empty_tags);
    ui::clear_tree(&page.tree_main);
    ui::clear_tree(&page.tree_filtered);
    ui::clear_tree(&page.tree_rename);
    ui::clear_tree(&page.drag_tree);
    ui::clear_tile_view(&page.tiles);
    diagram::graph_free(&page.diagram);
    diagram::graph_free(&page.diagram_down);
    ui::clear_table(&page.table_wide);
    ui::clear_table(&page.table_narrow);
    ui::clear_properties(&page.properties_main);
    ui::clear_properties(&page.properties_hovered);
    ui::clear_nodes_outline(&page.nodes_outline);
    ui::clear_properties(&page.nodes_properties);
    if (page.nodes_tree._state)
    {
        nodes::tree_free(&page.nodes_tree);
    }
    ui::clear_dock(&page.dock_wide);
    ui::clear_dock(&page.dock_narrow);
    ui::clear_dock(&page.dock_detail);
    ui::clear_grid(&page.grid_sheet);
    ui::clear_grid(&page.grid_split);
    ui::clear_grid(&page.grid_plain);
    ui::clear_grid(&page.grid_formula);
    _reset_code_views(&page);
    ui::free_code(&page.code);
    ui::free_code(&page.code_sections);
    ui::free_code(&page.code_short);
    ui::free_code(&page.code_long);
    ui::free_code(&page.code_peek);
    ui::free_code(&page.code_wrapped);
    ui::free_code(&page.code_readonly);
    ui::free_code(&page.code_disabled);
    ui::free_code(&page.code_found);
    ui::free_code(&page.code_layers);
    ui::free_code(&page.code_lines);
    ui::free_code(&page.code_grid);
    ui::free_code(&page.code_remote);
    ui::free_code(&page.code_markup);
    ui::curve_free(&page.curve_tone);
    ui::curve_free(&page.curve_easing_shape);
    ui::curve_free(&page.curve_step);
    ui::curve_free(&page.curve_field_value);
    ui::curve_free(&page.curve_red);
    ui::curve_free(&page.curve_green);
    ui::curve_free(&page.curve_blue);
    ui::curve_free(&page.curve_photoshop);
    ui::histogram_free(&page.histogram);
    ui::canvas_free(&page.canvas_detail);
    ui::canvas_free(&page.canvas_small);
    ui::canvas_free(&page.canvas_plain);
    ui::canvas_free(&page.canvas_probe);
    free(&allocator, page.waveform_sound, sizeof(float32_t) * page.waveform_frames * 2);

    application::shutdown();
    bool leaks = !tracking_check(&tracking) || tracking_stats(&tracking).live_count != 0;
    if (leaks)
    {
        tracking_report(&tracking, log_level_t::error);
        _fail(&runner, "memory", "leaks or damaged canaries (above)");
    }
    // a block freed written past its end, or a free of one the tracker never gave - logged where they happened, and
    // once passed over: they fail the run too
    tracking_stats_t freed = tracking_stats(&tracking);
    if (freed.canary_failures || freed.unknown_frees)
    {
        printf("memory: %llu canary(ies) damaged, %llu free(s) of a block never given\n", (unsigned long long)freed.canary_failures, (unsigned long long)freed.unknown_frees);
        _fail(&runner, "memory", "a block freed written past its end, or one freed that was never given (above)");
    }
    tracking_free(&tracking);
    printf("the invariant, by a double: %u page run(s) at rest after their last frame, each declared once more and its buffer the frame before's - %u differing; %u not at rest and not asked; %u passed over for an atlas repack\n",
           g_double.asked, g_double.differing, g_double.unrested, g_double.repacked);
    printf("run A, the invariant under a moving clock: %u page(s), %u frame(s) asked for and drawn, %u not asked for and each the frame before again (%u with the inspector's band left out), %u passed over for an atlas repack\n",
           g_runs.pages, g_runs.drawn, g_runs.doubled, g_runs.inspector, g_runs.repacked);
    printf("run B, the reverse: %u of %u page(s) at rest within two seconds of driven clock, the slowest in %.3f s; %u of them once what animates on them by design was stopped, each named by its asker's line\n",
           g_runs.rested, g_runs.pages, g_runs.slowest, g_runs.stopped);
    printf("the zoom: a zoom of 1 byte for byte over %u page run(s), %u differing (%u with the inspector's band left out), in %.1f s\n", g_zoom.ones, g_zoom.ones_differing, g_zoom.inspector, g_zoom.one_seconds);
    if (runner.zoom)
    {
        printf("the zoom's property over %u page kind(s) at scales 1 and 2 and zooms 0.5, 1.5 and 2, at the origin and moved: %u picture(s) of band 0 against their references and %u element rectangle(s), %u differing; moved on software, %u within %u a channel and not to the bit, %u with %u pixel(s) past it inside glyph records' boxes; %.1f s; left out, each with its reason (ZOOM_LEFT_OUT): %u kind(s) of both forms, %u of the form at the origin alone, %u of the moved one alone\n",
               g_zoom.pages, g_zoom.pictures, g_zoom.elements, g_zoom.differing, g_zoom.rounded, ZOOM_MOVED_TOLERANCE, g_zoom.phased, g_zoom.phased_pixels, g_zoom.property_seconds, g_zoom.left_out, g_zoom.left_origin, g_zoom.left_moved);
        printf("a zoom that moves: %u page run(s) with the zoom from 1.5 to 2 in their last frame against the zoom held at 2, %u element rectangle(s) and %u record(s) of band 0 compared, %u differing by more than a pixel; %.1f s; %u kind(s) left out by their own line (ZOOM_MOVING_LEFT_OUT) beside the property's\n",
               g_zoom.moving, g_zoom.moving_elements, g_zoom.moving_records, g_zoom.moving_differing, g_zoom.moving_seconds, (uint32_t)PYCO_COUNT_OF(ZOOM_MOVING_LEFT_OUT));
    }
    else
    {
        printf("the zoom's property was not asked (--zoom asks it: after touching the solve, the scope fold, the recording, the emission, a text leaf's size or a component that reads a scale)\n");
    }
    printf("the system's cascade: asked %llu time(s) by the golden pages, which turn it off\n", (unsigned long long)g_system_asks);
    if (g_system_asks != 0)
    {
        runner.failed++;
    }
    if (_sdl_assertions_answered() != 0) // no page trips one on purpose: every SDL assertion pyco base answered is a fault
    {
        printf("pyco-ui-tests: %lld SDL assertion(s) answered by pyco base's handler (each said above)\n", (long long)_sdl_assertions_answered());
        _fail(&runner, "sdl_assertions", "an SDL assertion no page tripped on purpose");
    }
    if (runner.weighed_pages)
    {
        printf("the weighing, over %u gpu page(s): %llu record(s), %llu culled, %llu pixel(s) shaded, %llu of them walking a clip chain, %llu byte(s) uploaded\n", runner.weighed_pages, (unsigned long long)runner.records,
               (unsigned long long)runner.culled, (unsigned long long)runner.shaded_pixels, (unsigned long long)runner.clipped_pixels, (unsigned long long)runner.uploaded_bytes);
    }
    if (runner.weighed_pages)
    {
        printf("the verdicts, judged at every pixel centre: %llu contained, %llu dropped, %llu centre(s), %u page(s) failing\n", (unsigned long long)runner.judged_contained, (unsigned long long)runner.judged_dropped,
               (unsigned long long)runner.judged_centres, runner.judged_failures);
    }
    if (runner.timed_pages)
    {
        printf("the draw time, over %u gpu page(s): %.1f us, summed, a draw of each, from %u draws a page\n", runner.timed_pages, runner.draw_seconds * 1000000.0, runner.draw_repeats);
    }
    printf("pyco-ui-tests: %u passed, %u failed\n", runner.passed, runner.failed);
    test_peak_memory_print("pyco-ui-tests");
    return runner.failed ? 1 : 0;
}
