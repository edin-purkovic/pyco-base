// assets: an asset browser and an inspector in one window - the consumer that proves drag and drop's
// three parts together, the way imaging proved the authoring family. A folder tree on the left, the
// folder's files as tiles (or a list) in the middle, a material's inspector on the right, and every
// drag a person makes between them: a picture onto a slot of the material, a file onto a folder of
// the tree or onto a folder's tile, a selection carried down a folder of five hundred until the tile
// it began on has scrolled away.
//
// It works on **real files**, in a project it generates on first run into a directory of its own
// under the preferences directory - and it **writes** none outside that root, which its titlebar
// names. A move is `filesystem::rename` and a copy `filesystem::copy`, carried out by the folder
// that took the drop (the target knows a drop happened; a source that has scrolled away is told
// nothing).
//
// **Files from another application** are paths from anywhere. A file or a
// folder dragged in from a file manager and let go on a folder here is read where it is and
// **copied** into the project - never moved - under a name nothing there has: the import every
// engine does. A slot of the material takes a file only where it is one of the project's own - a
// picture dragged back in from the file manager - since being held over a slot imports nothing;
// and what the file is to the project is asked of the disk once a drag, never by a slot.
// Two things keep that copy honest, and each covers what the other cannot. **A path from another
// application is another application's spelling**: `/tmp/x` typed as `--root` is `/private/tmp/x`
// when a file manager drags it. So the root is made canonical once and every dropped path as it
// is taken (`filesystem::canonical_path`), and "the folder it would go into is the thing itself,
// or inside it" is asked of those two. And **a copy is of a snapshot**: all of what is to be
// copied is listed before anything is written, going through no symbolic link, so a destination
// inside its own source - by two spellings no comparison can see as one - is a finite copy of
// what was there and never a copy of its own output. The project is what is under the root, for
// the same reason: a symbolic link in it is a door out of the root, and is not shown.
//
//   assets                                    the project under the preferences directory, generated on first run
//   assets --root <dir>                       a project somewhere else: generated there when the directory is missing or empty
//   assets --folder <path>                    the folder shown first, from the root ("textures/terrain")
//   assets --select <name>                    a file of that folder selected first
//   assets --list                             the list instead of the tiles
//   assets --tile-size <points>               the tiles' pictures, 32 to 256
//   assets --open picker                      the albedo slot's picker staged open: a headless run cannot press its door
//   assets --theme <name>                     default, dark, light, one_dark, tiniri_dark, tiniri_light
//   assets --software                         the ui's software backend (always, in the nographics build)
//   assets --width <w> --height <h>           the window, in points
//   assets --inspect                          the inspector over it
//   assets --screenshot out.png --frames N    render N frames, save the backbuffer, quit
//   assets --track-memory --close-after N     every allocation through a tracking allocator; exit 1 on a leak
//   assets --selftest                         every drag through real SDL events at a hidden window - a drag
//                                             from another application among them, as SDL's drop events - on a
//                                             fresh project of its own, checked on disk; exit 0 on pass
//   assets --rest                             left alone on a hidden window until it asks for nothing;
//                                             exit 1 if it does not
//
// A tool on `application::run`, at rest until there is a reason to draw. Nothing it does later than
// the frame that asked for it needs a frame of its own asked for: a thumbnail decoded on a worker is
// handed over with `jobs::run_on_main`, and an iteration that ran a job is followed by a frame; a move
// or an import a drop asked for is carried out at the top of the frame after the drop's, and a frame
// that resolved input is followed by another until what it reads stops changing.
//
// One function of the app's serves all three lists: `_provide` is handed the ids that are dragged -
// by the tree, by the table and by the tile view - and answers in two formats, the app's own (the
// ids, for a folder and a slot) and text/uri-list (the files, for a path field). A drag **from**
// another application carries the second alone, and a folder takes it as an import.

#include "pyco_base.h"
#include "pyco_sdl.h" // --selftest pushes real mouse and key events, so the whole chain is exercised: SDL -> application -> the ui's hook -> the resolve
#include "assets_icons.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if !defined(_WIN32)
#include <sys/stat.h> // mkfifo: --selftest's one thing that is neither a file nor a folder
#include <unistd.h>   // symlink: --selftest gives its project a second spelling, which is what a path from another application is
#endif

using namespace pyco;

// ---- the icons -------------------------------------------------------------------------------
// The example's own glyphs, named one by one in examples/CMakeLists.txt; the folders, the files and
// the chrome draw from the built-in set, and neither is registered with the context.

static const shapes::figure_set_t &_icons()
{
    static const shapes::figure_set_t set = assets_icons::set();
    return set;
}

static uint32_t _icon(const char *name)
{
    uint32_t index = 0;
    ui::icon_index(_icons(), name, &index);
    return index;
}

static uint32_t _builtin(const char *name)
{
    uint32_t index = 0;
    ui::icon_index(ui::builtin_icons(), name, &index);
    return index;
}

// ---- the project -----------------------------------------------------------------------------
// What is on disk under the root, as the app knows it. An asset's **id is the app's and outlives its
// path**: a file that is moved or renamed keeps it, so a slot of the material that refers to a
// picture still refers to it after the picture has been dragged to another folder. An engine keeps
// that id in a meta file beside the asset; this example keeps it for the session, which is enough
// to show the rule - the app carries out the move, so it is the one that knows the old path and the
// new are one thing.

static constexpr application::format_name_t ASSET_FORMAT = application::own_format("example-assets"); // what a drag carries between the parts of this window: the ids, a uint64_t each
constexpr const char *MARKER_NAME = ".pyco-assets";                                                   // the file that says a directory is this example's own: what it may generate into and, for the selftest, remove
constexpr uint32_t SPRITE_COUNT = 500;                                                                // the folder that is too long for a window
constexpr uint32_t THUMBNAIL_SIZE = 256;                                                              // pixels on a thumbnail's longer side: the largest tile on a display of twice the density
constexpr uint32_t THUMBNAIL_CAPACITY = 256;                                                          // pictures kept; the least recently drawn goes first
constexpr uint32_t THUMBNAIL_IN_FLIGHT = 6;                                                           // decodes asked of the workers at once: a fast scroll past five hundred pictures decodes what it stops on
constexpr float32_t TREE_WIDTH = 220.0f;
constexpr float32_t INSPECTOR_WIDTH = 330.0f;
constexpr float32_t TREE_FLOOR = 160.0f;
// The inspector, in points: its labels as they open, the least a person may drag them to, and the
// least a value has - a slot's picture, its name at the floor a reference field cuts it to and its
// clear mark. What it cannot fold is the first and the last of those and its own edges: a slot that
// narrow says its name cut and no folder after it, the name being the last thing to give way.
constexpr float32_t INSPECTOR_LABELS = 104.0f;
constexpr float32_t INSPECTOR_LABELS_FLOOR = 72.0f;
constexpr float32_t INSPECTOR_VALUE_FLOOR = 120.0f;
constexpr float32_t INSPECTOR_EDGES = 16.0f; // the pane's padding at its two ends - a point, and the scrollbar's room - with room to spare
constexpr float32_t INSPECTOR_FLOOR = INSPECTOR_LABELS + INSPECTOR_VALUE_FLOOR + INSPECTOR_EDGES;
// The browser's bar, in points. What stands on it is said in numbers so that the pane's floor can
// be said from them: a bar whose parts are as wide as their content turns out to be has no floor
// anybody can name, and a divider dragged far enough then puts one control over another.
constexpr float32_t BAR_GAP = 8.0f;
constexpr float32_t CRUMB_GAP = 2.0f;
constexpr float32_t CRUMB_SQUARE = 30.0f;      // the home crumb, and the "..." the folded levels are behind
constexpr float32_t CRUMB_CHEVRON = 16.0f;     // the mark before a level
constexpr float32_t CRUMB_NAME_FLOOR = 48.0f;  // the least the folder shown keeps for its name before nothing is left to cut
constexpr float32_t CRUMB_NAME_PADDING = 8.0f; // ... of which this much at each end is the crumb's own
constexpr float32_t SEARCH_FLOOR = 88.0f;
constexpr float32_t SEARCH_WIDTH = 180.0f; // ... where there is room
constexpr float32_t MODE_WIDTH = 112.0f;
constexpr float32_t SLIDER_WIDTH = 104.0f;
constexpr float32_t BAR_EDGES = 24.0f; // the strip's own padding at its two ends, which is the theme's: with room to spare
// What can never fold: home, the "..." with its chevron, the folder shown at its floor, the search
// at its floor, the two modes and the slider - and what stands between them.
constexpr float32_t BROWSER_FLOOR = BAR_EDGES + CRUMB_SQUARE + (CRUMB_CHEVRON + CRUMB_SQUARE) + (CRUMB_CHEVRON + CRUMB_NAME_FLOOR) + 2.0f * CRUMB_GAP + 3.0f * BAR_GAP + SEARCH_FLOOR + MODE_WIDTH + SLIDER_WIDTH;
constexpr float32_t DIVIDER_ROOM = 8.0f; // what a pane's divider takes of the room, with room to spare
// ... and so the least the window may be: the tree and the inspector at their floors beside it.
constexpr int32_t WINDOW_FLOOR = (int32_t)(TREE_FLOOR + BROWSER_FLOOR + INSPECTOR_FLOOR + 2.0f * DIVIDER_ROOM + 0.5f);
constexpr float32_t TILE_SIZE_DEFAULT = 96.0f;
constexpr float32_t TILE_SIZE_SMALLEST = 32.0f;
constexpr float32_t TILE_SIZE_LARGEST = 256.0f;

enum class asset_kind_t : uint32_t
{
    other = 0,
    folder,
    picture,
    sound,
    material,
};
static const char *const KIND_NAMES[] = {"File", "Folder", "Picture", "Sound", "Material"};

struct asset_t
{
    uint64_t id;     // nonzero, and the same for as long as the session knows the thing - through a move and a rename
    uint64_t parent; // the folder it is in; 0 for the root itself
    asset_kind_t kind;
    char *path;       // absolute, the project's own memory
    const char *name; // its last part, inside `path`
    uint64_t path_hash;
    uint64_t size;
    int64_t modified_time;
    uint32_t children; // a folder's: what is directly in it
    bool seen;         // by the scan in flight
};

struct project_t
{
    allocator_t *allocator;
    char *root;             // absolute, no trailing separator
    list_t<asset_t> assets; // ascending by id, which is the order they were first seen in: a lookup is a binary search
    uint64_t next_id;
    uint64_t root_id;
};

static asset_t *_asset(project_t *project, uint64_t id)
{
    uint32_t low = 0;
    uint32_t high = project->assets.length;
    while (low < high)
    {
        uint32_t middle = low + (high - low) / 2;
        if (project->assets.data[middle].id < id)
        {
            low = middle + 1;
        }
        else
        {
            high = middle;
        }
    }
    return low < project->assets.length && project->assets.data[low].id == id ? &project->assets.data[low] : nullptr;
}

static const asset_t *_asset(const project_t &project, uint64_t id) { return _asset((project_t *)&project, id); }

static asset_t *_asset_at(project_t *project, const char *path)
{
    uint64_t hash = hash_text(path);
    for (uint32_t index = 0; index < project->assets.length; index++)
    {
        asset_t *asset = &project->assets.data[index];
        if (asset->path_hash == hash && strcmp(asset->path, path) == 0)
        {
            return asset;
        }
    }
    return nullptr;
}

// An asset's path is replaced whole: its name points into it and its hash is of it.
static void _set_path(project_t *project, asset_t *asset, char *path)
{
    if (asset->path)
    {
        free(project->allocator, asset->path);
    }
    asset->path = path;
    asset->path_hash = hash_text(path);
    string_t name = filesystem::path_file_name(string(path));
    asset->name = name.data;
}

static asset_kind_t _kind_of(const char *name, bool directory)
{
    if (directory)
    {
        return asset_kind_t::folder;
    }
    if (filesystem::path_has_extension(string(name), "png;bmp"))
    {
        return asset_kind_t::picture;
    }
    if (filesystem::path_has_extension(string(name), "wav"))
    {
        return asset_kind_t::sound;
    }
    return filesystem::path_has_extension(string(name), "pdoc") ? asset_kind_t::material : asset_kind_t::other;
}

// An asset's path from the root, for a person: "textures/brick.png", and "" for the root itself.
static const char *_relative(const project_t &project, const asset_t &asset)
{
    size_t root_length = strlen(project.root);
    return strlen(asset.path) > root_length ? asset.path + root_length + 1 : "";
}

// What this app shows: files and folders. A pipe, a socket or a device is neither - whatever
// opens one to read it may wait for ever - so the scan leaves it out, and pyco base's copy refuses
// a folder that holds one.
static bool _copies(filesystem::path_kind_t kind) { return kind == filesystem::path_kind_t::file || kind == filesystem::path_kind_t::directory; }

// One folder read from disk into the list, and every folder under it. Nothing here holds an
// `asset_t *` across a push - the list may move - so a folder is named by its id and looked up again.
// **A symbolic link is not an asset**: the project is what is under the root, and a link is a door
// out of it - shown as a folder it would be somewhere a move writes to, and one that points at the
// directory it stands in is a tree with no end. So every asset's path is the root's, which is
// canonical, and the names under it: the file system's own spelling, with nothing to resolve.
// **Nor is what is neither a file nor a folder**: an asset is told by its name, so a pipe called
// `x.png` would be a picture, and its thumbnail's decode would open it on a worker and never come
// back.
static void _scan_folder(project_t *project, uint64_t folder_id)
{
    const char *folder_path = string_duplicate(allocator_temporary(), _asset(project, folder_id)->path);
    list_t<filesystem::entry_t> entries = {};
    uint32_t children = 0;
    if (filesystem::list(project->allocator, folder_path, &entries))
    {
        for (uint32_t index = 0; index < entries.length; index++)
        {
            const filesystem::entry_t &entry = entries.data[index];
            if (entry.name.length == 0 || entry.name.data[0] == '.')
            {
                continue; // the marker, and whatever the OS keeps beside a person's files
            }
            char *path = filesystem::path_join(project->allocator, string(folder_path), entry.name);
            if (filesystem::is_symbolic_link(path) || !_copies(entry.kind))
            {
                free(project->allocator, path);
                continue;
            }
            asset_t *asset = _asset_at(project, path);
            if (asset)
            {
                free(project->allocator, path);
            }
            else
            {
                asset = list_push_zeroed(&project->assets);
                asset->id = project->next_id++;
                _set_path(project, asset, path);
            }
            asset->parent = folder_id;
            asset->kind = _kind_of(asset->name, entry.kind == filesystem::path_kind_t::directory);
            asset->size = entry.size;
            asset->modified_time = entry.modified_time;
            asset->seen = true;
            children++;
            if (asset->kind == asset_kind_t::folder)
            {
                _scan_folder(project, asset->id);
            }
        }
    }
    filesystem::free_entries(project->allocator, &entries);
    _asset(project, folder_id)->children = children;
}

// The whole project read again. What is still where it was keeps its id; what the app moved had its
// path changed before this ran, so it keeps its id too; what is new is given one, and what is gone
// is forgotten.
static void _scan(project_t *project)
{
    for (uint32_t index = 0; index < project->assets.length; index++)
    {
        project->assets.data[index].seen = false;
    }
    if (!project->root_id)
    {
        asset_t *root = list_push_zeroed(&project->assets);
        root->id = project->next_id++;
        root->kind = asset_kind_t::folder;
        _set_path(project, root, string_duplicate(project->allocator, project->root));
        project->root_id = root->id;
    }
    _asset(project, project->root_id)->seen = true;
    _scan_folder(project, project->root_id);
    uint32_t kept = 0;
    for (uint32_t index = 0; index < project->assets.length; index++)
    {
        asset_t &asset = project->assets.data[index];
        if (!asset.seen)
        {
            free(project->allocator, asset.path);
            continue;
        }
        project->assets.data[kept++] = asset;
    }
    project->assets.length = kept;
}

static void _project_free(project_t *project)
{
    for (uint32_t index = 0; index < project->assets.length; index++)
    {
        free(project->allocator, project->assets.data[index].path);
    }
    list_free(&project->assets);
    if (project->root)
    {
        free(project->allocator, project->root);
    }
    *project = {};
}

// ---- generating the project ---------------------------------------------------------------------
// Everything from arithmetic over the pixel's place and a seed of the file's own: a picture is the
// same on every machine, and nothing reads the clock.

enum class pattern_t : uint32_t
{
    bricks = 0,
    blotches,
    stripes,
    checker,
    rings,
    glow,
};

struct picture_t
{
    const char *path; // from the root
    uint32_t width, height;
    pattern_t pattern;
    uint32_t first, second; // 0xRRGGBB
};

// Three shapes on purpose - square, twice as wide as tall, twice as tall as wide - since a thumbnail
// is fitted into its tile and a browser of squares would never show it.
static const picture_t PICTURES[] = {
    {"textures/brick.png", 256, 256, pattern_t::bricks, 0xB5523B, 0xD9C8B4},
    {"textures/brick_normals.png", 256, 256, pattern_t::bricks, 0x8080FF, 0x6E78E6},
    {"textures/moss.png", 256, 256, pattern_t::blotches, 0x3F6B3A, 0x8FB36A},
    {"textures/slate.png", 256, 256, pattern_t::blotches, 0x4A5560, 0x7C8894},
    {"textures/banner.png", 384, 192, pattern_t::stripes, 0xC89B3C, 0x2F3E5C},
    {"textures/pillar.png", 160, 320, pattern_t::rings, 0xD8D2C4, 0x8C7B66},
    {"textures/tiles.png", 256, 256, pattern_t::checker, 0xE6E1D6, 0x3B5D7A},
    {"textures/ember.png", 256, 256, pattern_t::glow, 0xFF9A3C, 0x2A0F0A},
    {"textures/terrain/grass.png", 256, 256, pattern_t::blotches, 0x4F8F3A, 0xA6CF6B},
    {"textures/terrain/sand.png", 256, 256, pattern_t::blotches, 0xD8C28A, 0xEBDDB0},
    {"textures/terrain/rock.png", 320, 160, pattern_t::rings, 0x6B6660, 0x9C958C},
    {"textures/terrain/water.png", 256, 256, pattern_t::stripes, 0x2E6FA8, 0x7FB7E0},
};

static const char *const FOLDERS[] = {"textures", "textures/terrain", "sounds", "materials", "sprites", "sprites/archive", "sprites/used"};

struct sound_t
{
    const char *path;
    float32_t frequency; // hertz
    float32_t seconds;
};
static const sound_t SOUNDS[] = {
    {"sounds/impact.wav", 110.0f, 0.30f},
    {"sounds/footstep.wav", 220.0f, 0.12f},
    {"sounds/chime.wav", 880.0f, 0.45f},
    {"sounds/hum.wav", 60.0f, 0.60f},
    {"sounds/click.wav", 1760.0f, 0.04f},
};

static const char *const MATERIALS[] = {"materials/brick_wall.pdoc", "materials/mossy_stone.pdoc", "materials/wet_slate.pdoc"};

static uint8_t _channel(uint32_t packed, uint32_t shift) { return (uint8_t)((packed >> shift) & 0xFFu); }

static float32_t _pattern_weight(pattern_t pattern, uint32_t x, uint32_t y, uint32_t width, uint32_t height, uint64_t seed)
{
    float32_t u = ((float32_t)x + 0.5f) / (float32_t)width;
    float32_t v = ((float32_t)y + 0.5f) / (float32_t)height;
    switch (pattern)
    {
    case pattern_t::bricks:
    {
        uint32_t row = y / 32;
        uint32_t shifted = x + (row % 2 ? 32u : 0u);
        bool mortar = y % 32 < 3 || shifted % 64 < 3;
        return mortar ? 1.0f : 0.18f * random_hash_float((uint64_t)row * 977u + shifted / 64, seed);
    }
    case pattern_t::blotches:
    {
        // value noise at two scales: a cell's corners hashed, smoothed between
        float32_t sum = 0.0f;
        float32_t scale = 6.0f;
        for (uint32_t octave = 0; octave < 2; octave++)
        {
            float32_t cell_x = u * scale;
            float32_t cell_y = v * scale;
            uint32_t left = (uint32_t)cell_x;
            uint32_t top = (uint32_t)cell_y;
            float32_t along = cell_x - (float32_t)left;
            float32_t down = cell_y - (float32_t)top;
            along = along * along * (3.0f - 2.0f * along);
            down = down * down * (3.0f - 2.0f * down);
            float32_t corners[4];
            for (uint32_t corner = 0; corner < 4; corner++)
            {
                corners[corner] = random_hash_float((uint64_t)(top + corner / 2) * 7919u + left + corner % 2, seed + octave);
            }
            float32_t upper = corners[0] + (corners[1] - corners[0]) * along;
            float32_t lower = corners[2] + (corners[3] - corners[2]) * along;
            sum += (upper + (lower - upper) * down) * (octave ? 0.35f : 0.65f);
            scale *= 3.0f;
        }
        return sum;
    }
    case pattern_t::stripes:
        return fmodf((u * (float32_t)width + v * (float32_t)height) / 48.0f, 1.0f) < 0.5f ? 0.0f : 1.0f;
    case pattern_t::checker:
        return ((x / 32 + y / 32) % 2) ? 1.0f : 0.0f;
    case pattern_t::rings:
    {
        float32_t distance = sqrtf((u - 0.5f) * (u - 0.5f) * (float32_t)(width * width) + (v - 0.5f) * (v - 0.5f) * (float32_t)(height * height));
        return 0.5f + 0.5f * sinf(distance * 0.22f);
    }
    case pattern_t::glow:
    {
        float32_t distance = sqrtf((u - 0.5f) * (u - 0.5f) + (v - 0.5f) * (v - 0.5f)) * 2.0f;
        return clamp(distance * distance, 0.0f, 1.0f);
    }
    }
    return 0.0f;
}

static bool _write_picture(allocator_t *allocator, const char *path, const picture_t &picture, uint64_t seed)
{
    image_t image = {picture.width, picture.height, allocate_array<uint8_t>(allocator, (size_t)picture.width * picture.height * 4), allocator};
    for (uint32_t y = 0; y < picture.height; y++)
    {
        for (uint32_t x = 0; x < picture.width; x++)
        {
            float32_t weight = _pattern_weight(picture.pattern, x, y, picture.width, picture.height, seed);
            uint8_t *pixel = image.pixels + ((size_t)y * picture.width + x) * 4;
            for (uint32_t channel = 0; channel < 3; channel++)
            {
                uint32_t shift = 16 - channel * 8;
                float32_t value = (float32_t)_channel(picture.first, shift) + ((float32_t)_channel(picture.second, shift) - (float32_t)_channel(picture.first, shift)) * weight;
                pixel[channel] = (uint8_t)(value + 0.5f);
            }
            pixel[3] = 255;
        }
    }
    bool saved = image_save_png(image, path);
    image_free(&image);
    return saved;
}

// One of the five hundred: a disc in a hue of its own on nothing, so the folder is a spectrum from
// its first file to its last and a thumbnail there has an alpha to keep.
static bool _write_sprite(allocator_t *allocator, const char *path, uint32_t index)
{
    constexpr uint32_t SIDE = 48;
    image_t image = {SIDE, SIDE, allocate_array<uint8_t>(allocator, (size_t)SIDE * SIDE * 4), allocator};
    color_t hue = color_from_hsv(360.0f * (float32_t)index / (float32_t)SPRITE_COUNT, 0.65f, 0.9f);
    for (uint32_t y = 0; y < SIDE; y++)
    {
        for (uint32_t x = 0; x < SIDE; x++)
        {
            float32_t distance = sqrtf(((float32_t)x - 23.5f) * ((float32_t)x - 23.5f) + ((float32_t)y - 23.5f) * ((float32_t)y - 23.5f));
            float32_t cover = clamp(21.0f - distance, 0.0f, 1.0f);
            float32_t shade = distance < 12.0f - (float32_t)(index % 7) ? 0.75f : 1.0f; // a darker heart of seven sizes, so two neighbours differ by more than a hue
            uint8_t *pixel = image.pixels + ((size_t)y * SIDE + x) * 4;
            pixel[0] = (uint8_t)(hue.r * shade * 255.0f + 0.5f);
            pixel[1] = (uint8_t)(hue.g * shade * 255.0f + 0.5f);
            pixel[2] = (uint8_t)(hue.b * shade * 255.0f + 0.5f);
            pixel[3] = (uint8_t)(cover * 255.0f + 0.5f);
        }
    }
    bool saved = image_save_png(image, path);
    image_free(&image);
    return saved;
}

// A sine that dies away, sixteen bits, one channel: the smallest file that is a sound.
static bool _write_sound(allocator_t *allocator, const char *path, const sound_t &sound)
{
    constexpr uint32_t RATE = 22050;
    uint32_t frames = (uint32_t)(sound.seconds * (float32_t)RATE);
    uint32_t data_size = frames * 2;
    size_t size = 44 + (size_t)data_size;
    uint8_t *bytes = allocate_array<uint8_t>(allocator, size);
    const uint32_t header[] = {0x46464952u, 36u + data_size, 0x45564157u, 0x20746D66u, 16u, 0x00010001u, RATE, RATE * 2u, 0x00100002u, 0x61746164u, data_size}; // RIFF .. WAVE fmt  16 PCM/mono rate bytes-a-second block/bits data ..
    memcpy(bytes, header, sizeof(header));
    for (uint32_t frame = 0; frame < frames; frame++)
    {
        float32_t time = (float32_t)frame / (float32_t)RATE;
        float32_t value = sinf(time * sound.frequency * 6.2831853f) * (1.0f - time / sound.seconds);
        int16_t sample = (int16_t)(value * 24000.0f);
        memcpy(bytes + 44 + (size_t)frame * 2, &sample, sizeof(sample));
    }
    bool written = filesystem::write(path, bytes, size);
    free(allocator, bytes);
    return written;
}

static bool _generate(allocator_t *allocator, const char *root)
{
    bool ok = filesystem::make_directory(root);
    for (uint32_t index = 0; ok && index < PYCO_COUNT_OF(FOLDERS); index++)
    {
        ok = filesystem::make_directory(filesystem::path_join(allocator_temporary(), string(root), string(FOLDERS[index])));
    }
    for (uint32_t index = 0; ok && index < PYCO_COUNT_OF(PICTURES); index++)
    {
        ok = _write_picture(allocator, filesystem::path_join(allocator_temporary(), string(root), string(PICTURES[index].path)), PICTURES[index], 1000u + index);
    }
    for (uint32_t index = 0; ok && index < PYCO_COUNT_OF(SOUNDS); index++)
    {
        ok = _write_sound(allocator, filesystem::path_join(allocator_temporary(), string(root), string(SOUNDS[index].path)), SOUNDS[index]);
    }
    for (uint32_t index = 0; ok && index < PYCO_COUNT_OF(MATERIALS); index++)
    {
        string_t stem = filesystem::path_stem(string(MATERIALS[index]));
        const char *text = string_format(allocator_temporary(), "material \"%.*s\"\n    roughness: 0.%u\n", (int)stem.length, stem.data, 4u + index * 2u);
        ok = filesystem::write_text(filesystem::path_join(allocator_temporary(), string(root), string(MATERIALS[index])), text);
    }
    for (uint32_t index = 0; ok && index < SPRITE_COUNT; index++)
    {
        const char *name = string_format(allocator_temporary(), "sprites/orb_%03u.png", index);
        ok = _write_sprite(allocator, filesystem::path_join(allocator_temporary(), string(root), string(name)), index);
    }
    // the marker last: a project that was cut short while it was written is generated again
    return ok && filesystem::write_text(filesystem::path_join(allocator_temporary(), string(root), string(MARKER_NAME)), "generated by pyco base's assets example; safe to delete\n");
}

static bool _is_ours(const char *root) { return filesystem::exists(filesystem::path_join(allocator_temporary(), string(root), string(MARKER_NAME))); }

static bool _is_empty(const char *root)
{
    list_t<filesystem::entry_t> entries = {};
    bool listed = filesystem::list(allocator_default(), root, &entries);
    bool empty = !listed || entries.length == 0;
    filesystem::free_entries(allocator_default(), &entries);
    return empty;
}

// ---- the app ---------------------------------------------------------------------------------

enum class thumbnail_state_t : uint32_t
{
    none = 0, // nothing asked yet: the workers were busy
    queued,   // a worker has it
    ready,
    failed, // no picture could be read from the file: the icon stands in, and it is not asked again until the file changes
};

// One picture of the cache. The key is what it was made from - the file's path and when it was
// last written - so a picture edited on disk, moved or renamed is decoded again, and a decode that
// lands after its file changed is thrown away.
struct thumbnail_t
{
    uint64_t asset; // 0 = a free slot
    uint64_t key;
    thumbnail_state_t state;
    shapes::surface_t surface; // the software backend's picture; on the gpu, the pixels the texture was made from are given back at once
#if !defined(PYCO_NO_GRAPHICS)
    graphics::texture_t texture;
#endif
    uint64_t used; // the frame it was last asked for
};

struct app_t;

// A decode in flight: everything the worker needs in memory of its own, since the cache may give
// the slot to another picture before this lands.
struct decode_t
{
    app_t *app;
    uint64_t asset;
    uint64_t key;
    char *path;
    image_t picture; // the worker's answer; empty when the file gave none
};

struct material_t
{
    uint64_t albedo; // asset ids; 0 = none
    uint64_t normal;
    uint64_t sound;
    char name[64];
    char export_path[512];
};

enum class command_kind_t : uint32_t
{
    none = 0,
    go,         // show a folder, and select `select` in it
    transfer,   // move or copy `ids` into `target`
    rename,     // `target` to `text`
    new_folder, // in `target`
    import,     // copy the files and folders at `paths` - from anywhere, as another application spelt them - into `target`
};

// What a frame decided and the next one carries out, before anything is declared: a folder opened
// by a double click is opened by the frame that reported it only after that frame handed its tiles
// over, and a move changes the very list the view is in the middle of drawing.
struct command_t
{
    command_kind_t kind;
    uint64_t target;
    uint64_t select;
    bool copy;
    uint64_t *ids; // the app's allocator
    char **paths;  // ... and so are these: one block, as filesystem::uri_list_paths makes it
    uint32_t count;
    char text[256];
};

constexpr uint32_t FIELD_ALBEDO = 0;
constexpr uint32_t FIELD_NORMAL = 1;
constexpr uint32_t FIELD_SOUND = 2;
constexpr uint32_t FIELD_NAME = 3;
constexpr uint32_t FIELD_EXPORT = 4;
constexpr uint32_t FIELD_COUNT = 5;
constexpr uint32_t WATCH_COUNT = 4;
constexpr uint32_t ROW_PROBES = 32;
constexpr uint32_t BAR_PROBES = 16;

// Where things were in the frame last declared, in window points - all the selftest aims by, and
// every number in it out of a public door: `element_result` for an id the component names
// (`tile_view_id`, a field's own label) and the rectangle a tree hands its row callback.
struct probe_t
{
    rectangle_t view; // the tile view
    float64_t scroll; // how far down it is scrolled, points
    rectangle_t fields[FIELD_COUNT];
    uint64_t watch[WATCH_COUNT]; // tiles asked after, by id
    rectangle_t watched[WATCH_COUNT];
    bool present[WATCH_COUNT]; // declared, and inside the view's window
    uint64_t rows[ROW_PROBES]; // the tree's rows on screen
    rectangle_t row_boxes[ROW_PROBES];
    uint32_t row_count;
    uint64_t list_rows[ROW_PROBES]; // ... and the list's, while the list is what is shown
    rectangle_t list_boxes[ROW_PROBES];
    uint32_t list_count;
    // the browser's bar: the strip, and each thing on it that is shown
    rectangle_t bar;
    rectangle_t bar_parts[BAR_PROBES];
    const char *bar_names[BAR_PROBES];
    uint32_t bar_count;
    bool crumb_shown;        // the folder shown has its crumb on the bar: declared, and not folded
    rectangle_t shown_crumb; // ... that crumb, and the name's own element inside it
    rectangle_t shown_name;
    bool crumbs_folded;               // some of the path is behind the "..."
    rectangle_t folded;               // ... which is here
    uint64_t folded_rows[ROW_PROBES]; // its menu's rows, while it is open: which folder each goes to
    rectangle_t folded_boxes[ROW_PROBES];
    uint32_t folded_count;
};

static const char *const PRESET_LABELS[] = {"Default", "Dark", "Light", "One Dark", "Tiniri", "Tiniri Light"};
static const char *const THEME_NAMES[] = {"default", "dark", "light", "one_dark", "tiniri_dark", "tiniri_light"};
static const char *const MODE_LABELS[] = {"Tiles", "List"};

constexpr uint32_t MODE_TILES = 0;
constexpr uint32_t MODE_LIST = 1;
constexpr uint64_t COLUMN_NAME = 1;
constexpr uint64_t COLUMN_KIND = 2;
constexpr uint64_t COLUMN_SIZE = 3;

struct app_t
{
    allocator_t *allocator;
    application::window_t window;
    ui::context_t panel;
#if !defined(PYCO_NO_GRAPHICS)
    graphics::context_t gpu;
#endif
    jobs::context_t jobs;
    ui::theme_preset_t preset;
    float32_t scale; // the ui's points-to-pixels, as the last frame declared at

    project_t project;
    uint64_t folder;               // the folder shown
    list_t<uint64_t> shown;        // what is in it, in display order - what the search leaves of it
    list_t<ui::tree_node_t> nodes; // the folders, depth first
    bool lists_stale;              // the two above are rebuilt before the next frame declares
    char search[64];
    uint32_t mode;
    float32_t tile_size;
    bool home; // the view goes back to its top: a folder was opened

    ui::tree_t tree;
    ui::tile_view_t tiles;
    ui::table_t table;
    ui::properties_t properties;
    float32_t tree_width;
    float32_t inspector_width;

    material_t material;
    list_t<command_t> commands;
    char message[256]; // the last thing that happened, for the statusbar

    // the drag as this frame sees it
    bool drag_in_flight;
    uint32_t drag_count;
    bool over_folder;         // it is over something that takes files
    uint64_t over_target;     // ... this folder
    uint32_t over_operation;  // ... which a release now would do this to
    const char *over_field;   // ... or over a field of the inspector that takes it: its label
    bool drag_external;       // it comes from another application ...
    bool drag_files;          // ... and is files, where it is not text
    uint64_t drag_file_asset; // the asset its one file is, where that is one of the project's own; 0 otherwise. Asked once a drag (`_declare`)
    const char *field_seen;   // the last field a drag was seen over, for the selftest: a slot that lights is one that said so here
    uint32_t drags_ended;     // how many have ended, and what the last one came to: the selftest's two questions
    uint32_t last_operation;

    thumbnail_t thumbnails[THUMBNAIL_CAPACITY];
    map_t<uint64_t, uint32_t> thumbnail_slots; // asset id -> its slot
    uint32_t thumbnails_in_flight;
    uint32_t thumbnails_decoded; // how many have come back from the workers as a picture: what the selftest asks of the cache
    bool thumbnails_inline;      // decoded where they are asked for: a screenshot must not depend on how fast the workers were

    uint64_t context_asset; // what the open context menu is about; 0 = the folder's own ground
    bool stage_picker;      // --open picker, until it has been asked for once
    probe_t probe;
};

// ---- names and orders ----------------------------------------------------------------------------

// A name's order and a search ignore the case of the twenty-six letters and nothing else: a file
// system's names are bytes, and folding more than ASCII is a decision about a language.
static int _lower(char character) { return character >= 'A' && character <= 'Z' ? character + 32 : character; }

static int _compare_text(const char *first, const char *second)
{
    for (;; first++, second++)
    {
        int left = _lower(*first);
        int right = _lower(*second);
        if (left != right || !left)
        {
            return left - right;
        }
    }
}

static bool _contains_text(const char *text, const char *wanted)
{
    if (!wanted[0])
    {
        return true;
    }
    size_t length = strlen(wanted);
    for (; *text; text++)
    {
        size_t matched = 0;
        while (matched < length && text[matched] && _lower(text[matched]) == _lower(wanted[matched]))
        {
            matched++;
        }
        if (matched == length)
        {
            return true;
        }
    }
    return false;
}

// What a list is sorted from: an asset's own fields beside its id, so the comparison reads no
// project. The order is the list's - by name where the tiles are, and by the table's column.
struct sort_entry_t
{
    uint64_t id;
    const char *name;
    asset_kind_t kind;
    uint64_t size;
};
static uint64_t SORT_COLUMN = COLUMN_NAME; // qsort hands its comparison nothing but the two entries
static bool SORT_DESCENDING = false;

static int _compare_entries(const void *first, const void *second)
{
    const sort_entry_t *left = (const sort_entry_t *)first;
    const sort_entry_t *right = (const sort_entry_t *)second;
    int order = 0;
    if (SORT_COLUMN == COLUMN_KIND)
    {
        order = _compare_text(KIND_NAMES[(uint32_t)left->kind], KIND_NAMES[(uint32_t)right->kind]);
    }
    else if (SORT_COLUMN == COLUMN_SIZE)
    {
        order = left->size < right->size ? -1 : (left->size > right->size ? 1 : 0);
    }
    order = order ? order : _compare_text(left->name, right->name); // names break every tie, so an order is one order
    return SORT_DESCENDING ? -order : order;
}

// What is directly in a folder, sorted; from the frame's temporary memory.
static sort_entry_t *_children(const project_t &project, uint64_t folder, bool folders_only, const char *search, uint64_t column, bool descending, uint32_t *count)
{
    sort_entry_t *entries = allocate_array<sort_entry_t>(allocator_temporary(), project.assets.length + 1);
    uint32_t found = 0;
    for (uint32_t index = 0; index < project.assets.length; index++)
    {
        const asset_t &asset = project.assets.data[index];
        if (asset.parent != folder || (folders_only && asset.kind != asset_kind_t::folder) || (search && !_contains_text(asset.name, search)))
        {
            continue;
        }
        entries[found++] = {asset.id, asset.name, asset.kind, asset.size};
    }
    SORT_COLUMN = column;
    SORT_DESCENDING = descending;
    qsort(entries, found, sizeof(sort_entry_t), _compare_entries);
    *count = found;
    return entries;
}

static void _add_folders(app_t *app, uint64_t folder, uint32_t depth)
{
    const asset_t *asset = _asset(app->project, folder);
    uint32_t count = 0;
    sort_entry_t *children = _children(app->project, folder, true, nullptr, COLUMN_NAME, false, &count);
    ui::tree_node_t node = {};
    node.id = folder;
    node.depth = depth;
    node.label = depth ? asset->name : "Project";
    node.figures = &ui::builtin_icons();
    node.icon = _builtin(depth ? "folder" : "folder-open");
    node.has_children = count > 0;
    list_push(&app->nodes, node);
    for (uint32_t index = 0; index < count; index++)
    {
        _add_folders(app, children[index].id, depth + 1);
    }
}

// An id that is no longer shown is no longer selected: a file moved out of the folder leaves it.
static void _prune(list_t<uint64_t> *selection, const list_t<uint64_t> &shown, uint64_t *active)
{
    uint32_t kept = 0;
    bool active_kept = false;
    for (uint32_t index = 0; index < selection->length; index++)
    {
        bool found = false;
        for (uint32_t place = 0; place < shown.length && !found; place++)
        {
            found = shown.data[place] == selection->data[index];
        }
        if (found)
        {
            selection->data[kept++] = selection->data[index];
        }
    }
    selection->length = kept;
    for (uint32_t place = 0; place < shown.length && !active_kept; place++)
    {
        active_kept = shown.data[place] == *active;
    }
    *active = active_kept ? *active : 0;
}

static void _rebuild_lists(app_t *app)
{
    app->lists_stale = false;
    if (!_asset(app->project, app->folder))
    {
        app->folder = app->project.root_id; // the folder shown was removed behind the app
    }
    app->nodes.length = 0;
    _add_folders(app, app->project.root_id, 0);
    uint32_t count = 0;
    bool list = app->mode == MODE_LIST;
    sort_entry_t *children = _children(app->project, app->folder, false, app->search, list && app->table.sort_column ? app->table.sort_column : COLUMN_NAME, list && app->table.sort_descending, &count);
    app->shown.length = 0;
    for (uint32_t index = 0; index < count; index++)
    {
        list_push(&app->shown, children[index].id);
    }
    _prune(&app->tiles.selected, app->shown, &app->tiles.active);
    _prune(&app->table.selection, app->shown, &app->table.active);
}

static void _queue(app_t *app, const command_t &command)
{
    app->commands.allocator = app->allocator;
    list_push(&app->commands, command);
}

static void _go(app_t *app, uint64_t folder, uint64_t select = 0) { _queue(app, {.kind = command_kind_t::go, .target = folder, .select = select}); }

// ---- moving and copying ------------------------------------------------------------------------
// Every destination is a folder of the project joined with a name that holds no separator, so
// nothing here can name a path outside the root.

static bool _name_ok(const char *name) { return name[0] && name[0] != '.' && !strchr(name, '/') && !strchr(name, '\\') && strlen(name) < 200; }

// A path in `folder` that nothing has: the name itself where it is free - "moss.png" - and then, for
// a copy, "moss copy.png", "moss copy 2.png"; for anything else "New folder 2", "New folder 3".
// From the project's allocator.
static char *_free_path(project_t *project, const char *folder, const char *name, bool copy)
{
    string_t stem = filesystem::path_stem(string(name));
    string_t extension = filesystem::path_extension(string(name));
    for (uint32_t attempt = 0; attempt < 10000; attempt++)
    {
        const char *candidate = name;
        if (attempt == 1 && copy)
        {
            candidate = string_format(allocator_temporary(), "%.*s copy%.*s", (int)stem.length, stem.data, (int)extension.length, extension.data);
        }
        else if (attempt > 0)
        {
            candidate = string_format(allocator_temporary(), "%.*s%s %u%.*s", (int)stem.length, stem.data, copy ? " copy" : "", attempt + (copy ? 0u : 1u), (int)extension.length, extension.data);
        }
        char *path = filesystem::path_join(project->allocator, string(folder), string(candidate));
        if (!filesystem::exists(path))
        {
            return path;
        }
        free(project->allocator, path);
    }
    return nullptr;
}

// Why pyco base's copy or move did not happen, as the statusbar says it.
static const char *_transfer_why(filesystem::transfer_cause_t cause)
{
    switch (cause)
    {
    case filesystem::transfer_cause_t::none:
        return "";
    case filesystem::transfer_cause_t::exists:
        return "there is one of that name there already";
    case filesystem::transfer_cause_t::inside_itself:
        return "a folder does not go into itself";
    case filesystem::transfer_cause_t::special:
        return "it holds what is neither a file nor a folder";
    case filesystem::transfer_cause_t::mount:
        return "another disk is inside it";
    case filesystem::transfer_cause_t::too_long:
        return "a path in it would be too long";
    case filesystem::transfer_cause_t::missing:
        return "it is not there";
    case filesystem::transfer_cause_t::permission:
        return "permission was refused";
    case filesystem::transfer_cause_t::full:
        return "the disk is full";
    case filesystem::transfer_cause_t::refused:
        return "there was no memory for it";
    case filesystem::transfer_cause_t::changed:
        return "it changed while it was copied";
    case filesystem::transfer_cause_t::cancelled:
        return "it was cancelled";
    case filesystem::transfer_cause_t::other:
        return "it could not be copied";
    }
    return "";
}

// What a move, a copy or an import came to, for the statusbar: how many went where, and what did
// not and why.
static void _report(app_t *app, const char *verb, uint32_t done, const char *where, uint32_t refused, const char *why)
{
    int written = snprintf(app->message, sizeof(app->message), "%s %u into %s", verb, done, where);
    if (refused && written > 0 && (size_t)written < sizeof(app->message))
    {
        snprintf(app->message + written, sizeof(app->message) - (size_t)written, "; %u refused%s%s", refused, why[0] ? ": " : "", why);
    }
}

// A thing was moved from `old_path` to `new_path` by the app: it and, for a folder, everything
// under it are the same assets at new paths - which is what keeps their ids, and with them what
// the material refers to.
static void _repath(project_t *project, uint64_t id, const char *old_path, const char *new_path)
{
    size_t old_length = strlen(old_path);
    for (uint32_t index = 0; index < project->assets.length; index++)
    {
        asset_t *asset = &project->assets.data[index];
        if (asset->id == id)
        {
            _set_path(project, asset, string_duplicate(project->allocator, new_path));
        }
        else if (strncmp(asset->path, old_path, old_length) == 0 && asset->path[old_length] == '/')
        {
            _set_path(project, asset, string_format(project->allocator, "%s%s", new_path, asset->path + old_length));
        }
    }
}

static void _transfer(app_t *app, const uint64_t *ids, uint32_t count, uint64_t target, bool copy)
{
    project_t *project = &app->project;
    const asset_t *folder = _asset(project, target);
    if (!folder || folder->kind != asset_kind_t::folder)
    {
        return;
    }
    const char *folder_path = string_duplicate(allocator_temporary(), folder->path);
    const char *folder_name = target == project->root_id ? "the project" : string_duplicate(allocator_temporary(), folder->name);
    uint32_t done = 0;
    uint32_t refused = 0;
    const char *why = "";
    for (uint32_t index = 0; index < count; index++)
    {
        asset_t *asset = _asset(project, ids[index]);
        if (!asset || asset->id == project->root_id)
        {
            continue;
        }
        if (!copy && asset->parent == target)
        {
            continue; // let go in the folder it is already in: nothing to do, and nothing to say
        }
        // pyco base's copy and move: never over something, a folder never into itself, whole or not at all
        const char *old_path = string_duplicate(allocator_temporary(), asset->path);
        const char *name = string_duplicate(allocator_temporary(), asset->name);
        char *new_path = copy ? _free_path(project, folder_path, name, true) : filesystem::path_join(project->allocator, string(folder_path), string(name));
        filesystem::transfer_answer_t *answer = allocate_struct<filesystem::transfer_answer_t>(allocator_temporary());
        bool ok = new_path && answer && (copy ? filesystem::copy(old_path, new_path, answer) : filesystem::move(old_path, new_path, answer));
        if (!ok)
        {
            why = answer && new_path ? _transfer_why(answer->cause) : "there was no memory for it";
        }
        if (ok && !copy)
        {
            _repath(project, ids[index], old_path, new_path);
        }
        if (new_path)
        {
            free(project->allocator, new_path);
        }
        done += ok ? 1 : 0;
        refused += ok ? 0 : 1;
    }
    _scan(project);
    app->lists_stale = true;
    if (done || refused)
    {
        _report(app, copy ? "Copied" : "Moved", done, folder_name, refused, why);
    }
}

// ---- taking files in from another application -------------------------------------------------

// Files and folders from anywhere, copied into a folder of the project: read where they are,
// never moved, each to a name nothing there has. What was dropped is another application's
// spelling of a path, made canonical as it is taken; and pyco base's copy refuses a folder into its
// own inside by the folders' identities, whatever either spelling - the project's own
// folder, a directory the project is in, and a folder of the project let go on its own inside.
static void _import(app_t *app, char *const *paths, uint32_t count, uint64_t target)
{
    project_t *project = &app->project;
    const asset_t *folder = _asset(project, target);
    if (!folder || folder->kind != asset_kind_t::folder)
    {
        return;
    }
    const char *destination = string_duplicate(allocator_temporary(), folder->path);
    const char *folder_name = target == project->root_id ? "the project" : string_duplicate(allocator_temporary(), folder->name);
    uint32_t done = 0;
    uint32_t refused = 0;
    const char *why = "";
    for (uint32_t index = 0; index < count; index++)
    {
        char *source = filesystem::canonical_path(project->allocator, paths[index]);
        const char *name = source ? filesystem::path_file_name(string(source)).data : ""; // its last part, to the end of `source`
        const char *refusal = nullptr;
        if (!source)
        {
            refusal = "it is not there";
        }
        else if (!_name_ok(name))
        {
            refusal = "its name is not one a file can have here";
        }
        else
        {
            char *new_path = _free_path(project, destination, name, true);
            filesystem::transfer_answer_t *answer = allocate_struct<filesystem::transfer_answer_t>(allocator_temporary());
            if (!new_path || !answer || !filesystem::copy(source, new_path, answer))
            {
                refusal = answer && new_path ? _transfer_why(answer->cause) : "there was no memory for it";
            }
            if (new_path)
            {
                free(project->allocator, new_path);
            }
        }
        if (source)
        {
            free(project->allocator, source);
        }
        done += refusal ? 0 : 1;
        refused += refusal ? 1 : 0;
        why = refusal ? refusal : why; // the last one's reason, as a move says it
    }
    _scan(project);
    app->lists_stale = true;
    _report(app, "Imported", done, folder_name, refused, why);
}

static void _rename(app_t *app, uint64_t id, const char *text)
{
    project_t *project = &app->project;
    asset_t *asset = _asset(project, id);
    const asset_t *parent = asset ? _asset(project, asset->parent) : nullptr;
    if (!asset || !parent || strcmp(asset->name, text) == 0)
    {
        return;
    }
    if (!_name_ok(text))
    {
        snprintf(app->message, sizeof(app->message), "\"%s\" is not a name a file can have here", text);
        return;
    }
    const char *old_path = string_duplicate(allocator_temporary(), asset->path);
    const char *new_path = filesystem::path_join(allocator_temporary(), string(parent->path), string(text));
    if (filesystem::exists(new_path))
    {
        snprintf(app->message, sizeof(app->message), "There is a \"%s\" here already", text);
        return;
    }
    if (!filesystem::rename(old_path, new_path))
    {
        snprintf(app->message, sizeof(app->message), "%s", error());
        return;
    }
    _repath(project, id, old_path, new_path);
    _scan(project);
    app->lists_stale = true;
    snprintf(app->message, sizeof(app->message), "Renamed to %s", text);
}

static void _run_commands(app_t *app)
{
    for (uint32_t index = 0; index < app->commands.length; index++)
    {
        command_t &command = app->commands.data[index];
        switch (command.kind)
        {
        case command_kind_t::go:
        {
            const asset_t *folder = _asset(app->project, command.target);
            if (folder && folder->kind == asset_kind_t::folder)
            {
                bool moved = app->folder != command.target;
                app->folder = command.target;
                app->home = moved;
                if (moved)
                {
                    app->search[0] = 0;
                    ui::tile_view_deselect_all(&app->tiles);
                    ui::table_deselect_all(&app->table);
                }
                app->lists_stale = true;
                ui::tree_reveal(&app->tree, command.target);
                if (command.select)
                {
                    ui::tile_view_select(&app->tiles, command.select, false);
                    ui::tile_view_reveal(&app->tiles, command.select);
                    ui::table_reveal(&app->table, command.select);
                    app->home = false; // the reveal says where the view goes
                }
            }
            break;
        }
        case command_kind_t::transfer:
            _transfer(app, command.ids, command.count, command.target, command.copy);
            free(app->allocator, command.ids);
            break;
        case command_kind_t::import:
            _import(app, command.paths, command.count, command.target);
            free(app->allocator, command.paths);
            break;
        case command_kind_t::rename:
            _rename(app, command.target, command.text);
            break;
        case command_kind_t::new_folder:
        {
            const asset_t *folder = _asset(app->project, command.target);
            char *path = folder ? _free_path(&app->project, folder->path, "New folder", false) : nullptr;
            if (path && filesystem::make_directory(path))
            {
                _scan(&app->project);
                app->lists_stale = true;
                const asset_t *made = _asset_at(&app->project, path);
                if (made && command.target == app->folder)
                {
                    // named where it stands, as every file manager does with a folder it has just made
                    ui::tile_view_select(&app->tiles, made->id, false);
                    ui::tile_view_reveal(&app->tiles, made->id);
                    ui::tile_view_rename(&app->tiles, made->id, made->name);
                }
            }
            if (path)
            {
                free(app->project.allocator, path);
            }
            break;
        }
        case command_kind_t::none:
            break;
        }
    }
    app->commands.length = 0;
}

// ---- what a drag carries, and what takes it ----------------------------------------------------

static const char *const DRAG_FORMATS[] = {ASSET_FORMAT.text, application::FORMAT_FILES};
// What a folder and a slot take, **the app's own first**. A drag from this window carries both and
// is taken as its ids - which is what moves a file and keeps the asset it is - where one from
// another application carries files alone, the app's format being the process's own and neither
// taken in nor handed out: so files are what comes from outside, and nothing else is.
static const char *const TAKEN_FORMATS[] = {ASSET_FORMAT.text, application::FORMAT_FILES};
// A folder moves what is let go on it, and copies it under the copy key - Option on a Mac, Control
// elsewhere - which is the core's choice among what the two ends allow. Another application
// allows a copy or a link and never a move, so what a folder does with files from outside is copy
// them: the import.
static const ui::drop_target_t FOLDER_TARGET = {TAKEN_FORMATS, PYCO_COUNT_OF(TAKEN_FORMATS), application::DROP_MOVE | application::DROP_COPY};
// ... and a slot links: so a drag from here allows all three, and each place it is let go picks its own.
constexpr uint32_t DRAG_OPERATIONS = application::DROP_COPY | application::DROP_MOVE | application::DROP_LINK;

// The one provider: the tree, the table and the tile view each hand it the ids that are dragged.
// Called from the next frame's input, so `user_data` is the app, which is there for as long as the
// window is.
static bool _provide(void *user_data, const uint64_t *ids, uint32_t count, const char *mime_type, allocator_t *allocator, void **data, size_t *size)
{
    app_t *app = (app_t *)user_data;
    if (count == 0)
    {
        return false;
    }
    if (strcmp(mime_type, ASSET_FORMAT.text) == 0)
    {
        *size = (size_t)count * sizeof(uint64_t);
        *data = allocate(allocator, *size, alignof(uint64_t));
        memcpy(*data, ids, *size);
        return true;
    }
    if (strcmp(mime_type, application::FORMAT_FILES) == 0)
    {
        const char **paths = allocate_array<const char *>(allocator_temporary(), count);
        uint32_t found = 0;
        for (uint32_t index = 0; index < count; index++)
        {
            const asset_t *asset = _asset(app->project, ids[index]);
            if (asset)
            {
                paths[found++] = asset->path;
            }
        }
        return found > 0 && filesystem::uri_list_from_paths(allocator, paths, found, data, size) && *data;
    }
    return false;
}

// A drop on a folder, written down for the next frame: the bytes are the drag's own and are gone
// with it, so what they say is copied here - the ids of a drag from this window, or the paths of
// one from another application.
static void _take(app_t *app, const ui::drop_t &drop, uint64_t folder)
{
    if (!drop.format || !drop.data)
    {
        return;
    }
    command_t command = {};
    command.target = folder;
    if (ui::format_matches(ASSET_FORMAT.text, drop.format))
    {
        if (drop.size < sizeof(uint64_t) || drop.size % sizeof(uint64_t) != 0)
        {
            return;
        }
        command.kind = command_kind_t::transfer;
        command.copy = drop.operation == application::DROP_COPY;
        command.count = (uint32_t)(drop.size / sizeof(uint64_t));
        command.ids = allocate_array<uint64_t>(app->allocator, command.count);
        memcpy(command.ids, drop.data, drop.size);
    }
    else if (ui::format_matches(application::FORMAT_FILES, drop.format))
    {
        command.kind = command_kind_t::import;
        command.count = filesystem::uri_list_paths(app->allocator, drop.data, drop.size, &command.paths);
        if (command.count == 0)
        {
            return; // a list that names no file on this machine: nothing was allocated for it
        }
    }
    else
    {
        return;
    }
    _queue(app, command);
}

// A field's event is about its value and says nothing of a drag held over it - but its frame is an
// item like any other, and what the resolve said of an item is anybody's to read by its id.
static void _over_field(ui::builder_t frame, app_t *app, const char *id, const char *label)
{
    ui::item_t item = ui::interaction(frame, ui::id(frame, id));
    if (item.drag_over)
    {
        app->over_field = label;
        app->field_seen = label;
        app->over_operation = item.drop.operation;
    }
}

static void _over(app_t *app, uint64_t folder, uint32_t operation)
{
    app->over_folder = true;
    app->over_target = folder;
    app->over_operation = operation;
}

// ---- thumbnails ---------------------------------------------------------------------------------
// The cache is the app's, because what to keep, for how long and how much of it is a policy: here
// two hundred and fifty-six pictures, the least recently drawn given up first, decoded and scaled on
// the workers and handed to the main thread, which is the only one that touches the cache and the
// only one that may make a texture the frame then draws.

static uint64_t _thumbnail_key(const asset_t &asset) { return asset.path_hash ^ ((uint64_t)asset.modified_time * 0x9E3779B97F4A7C15ull); }

static void _thumbnail_drop_picture(app_t *app, thumbnail_t *entry)
{
    shapes::surface_free(&entry->surface);
#if !defined(PYCO_NO_GRAPHICS)
    if (handle_is_valid(entry->texture.handle))
    {
        graphics::destroy(app->gpu, entry->texture);
    }
    entry->texture = {};
#else
    PYCO_UNUSED(app); // without the graphics module a picture is its surface and nothing else
#endif
}

// The worker's answer becomes the entry's picture - where the entry still wants it.
static void _thumbnail_adopt(app_t *app, uint64_t asset, uint64_t key, image_t *picture)
{
    uint32_t *slot = map_get(&app->thumbnail_slots, asset);
    thumbnail_t *entry = slot ? &app->thumbnails[*slot] : nullptr;
    if (!entry || entry->key != key || entry->state != thumbnail_state_t::queued)
    {
        image_free(picture); // the file changed, or the slot went to another picture, while this was being decoded
        return;
    }
    if (!picture->pixels)
    {
        entry->state = thumbnail_state_t::failed;
        return;
    }
    entry->state = thumbnail_state_t::ready;
    app->thumbnails_decoded++;
    bool keep_pixels = true;
#if !defined(PYCO_NO_GRAPHICS)
    if (graphics::is_valid(app->gpu))
    {
        entry->texture = graphics::make_texture(app->gpu, {.width = picture->width, .height = picture->height, .data = picture->pixels, .data_size = picture->width * picture->height * 4, .label = "assets thumbnail"});
        keep_pixels = false;
    }
#endif
    if (keep_pixels)
    {
        entry->surface = {picture->width, picture->height, picture->pixels, picture->allocator}; // an image and a surface are the same four fields: the pixels change hands
        *picture = {};
    }
    image_free(picture);
}

static void _decode(decode_t *decode)
{
    image_t whole = {};
    if (image_load(&whole, decode->app->allocator, decode->path))
    {
        image_thumbnail(whole, THUMBNAIL_SIZE, decode->app->allocator, &decode->picture);
        image_free(&whole);
    }
}

static void _decode_landed(void *user_data, uint32_t worker_index)
{
    PYCO_UNUSED(worker_index); // the main thread's turn: there is one of it
    decode_t *decode = (decode_t *)user_data;
    app_t *app = decode->app;
    _thumbnail_adopt(app, decode->asset, decode->key, &decode->picture);
    app->thumbnails_in_flight--;
    free(app->allocator, decode->path);
    free(app->allocator, decode, sizeof(*decode));
}

static void _decode_job(void *user_data, uint32_t worker_index)
{
    PYCO_UNUSED(worker_index); // a decode keeps nothing per worker
    decode_t *decode = (decode_t *)user_data;
    _decode(decode);
    while (!jobs::run_on_main(decode->app->jobs, {_decode_landed, decode}))
    {
        thread_yield(); // the main thread's queue is full: it empties at the next poll, and the cache is waiting on this count
    }
}

// The slot a picture of `asset` goes in: its own, a free one, or the one drawn longest ago. None
// while a drag is in flight and nothing is free: a drag's image may be showing any of them.
static thumbnail_t *_thumbnail_slot(app_t *app, uint64_t asset)
{
    uint32_t *known = map_get(&app->thumbnail_slots, asset);
    if (known)
    {
        return &app->thumbnails[*known];
    }
    uint64_t frame = application::frame_index();
    uint32_t chosen = UINT32_MAX;
    for (uint32_t index = 0; index < THUMBNAIL_CAPACITY; index++)
    {
        const thumbnail_t &entry = app->thumbnails[index];
        if (!entry.asset)
        {
            chosen = index;
            break;
        }
        bool idle = entry.used + 1 < frame && !app->drag_in_flight; // not in this frame's picture nor in the last one's
        if (idle && (chosen == UINT32_MAX || entry.used < app->thumbnails[chosen].used))
        {
            chosen = index;
        }
    }
    if (chosen == UINT32_MAX)
    {
        return nullptr;
    }
    thumbnail_t *entry = &app->thumbnails[chosen];
    if (entry->asset)
    {
        _thumbnail_drop_picture(app, entry);
        map_remove(&app->thumbnail_slots, entry->asset);
    }
    *entry = {};
    entry->asset = asset;
    app->thumbnail_slots.allocator = app->allocator;
    map_set(&app->thumbnail_slots, asset, chosen);
    return entry;
}

// A picture's thumbnail as a paint, where there is one yet. Asked for what is drawn and nothing
// else - the tile view pulls a screenful - so the cache holds what has been looked at.
static bool _thumbnail(app_t *app, const asset_t &asset, ui::paint_t *out)
{
    if (asset.kind != asset_kind_t::picture)
    {
        return false;
    }
    thumbnail_t *entry = _thumbnail_slot(app, asset.id);
    if (!entry)
    {
        return false;
    }
    uint64_t key = _thumbnail_key(asset);
    if (entry->key != key)
    {
        _thumbnail_drop_picture(app, entry); // the file is another file now: written again, moved or renamed
        entry->key = key;
        entry->state = thumbnail_state_t::none;
    }
    entry->used = application::frame_index();
    if (entry->state == thumbnail_state_t::none && (app->thumbnails_inline || app->thumbnails_in_flight < THUMBNAIL_IN_FLIGHT))
    {
        entry->state = thumbnail_state_t::queued;
        if (app->thumbnails_inline)
        {
            decode_t decode = {app, asset.id, key, asset.path, {}};
            _decode(&decode);
            _thumbnail_adopt(app, asset.id, key, &decode.picture);
        }
        else
        {
            decode_t *decode = allocate_struct<decode_t>(app->allocator);
            *decode = {app, asset.id, key, string_duplicate(app->allocator, asset.path), {}};
            app->thumbnails_in_flight++;
            if (!jobs::run(app->jobs, {_decode_job, decode}))
            {
                app->thumbnails_in_flight--;
                entry->state = thumbnail_state_t::none; // the queue was full: asked again the next time it is drawn
                free(app->allocator, decode->path);
                free(app->allocator, decode, sizeof(*decode));
            }
        }
    }
    if (entry->state != thumbnail_state_t::ready)
    {
        return false;
    }
#if !defined(PYCO_NO_GRAPHICS)
    if (handle_is_valid(entry->texture.handle))
    {
        *out = ui::image(entry->texture);
        return true;
    }
#endif
    *out = ui::image(&entry->surface);
    return true;
}

static void _thumbnails_free(app_t *app)
{
    for (uint32_t index = 0; index < THUMBNAIL_CAPACITY; index++)
    {
        _thumbnail_drop_picture(app, &app->thumbnails[index]);
        app->thumbnails[index] = {};
    }
    map_free(&app->thumbnail_slots);
}

// ---- what an asset looks like --------------------------------------------------------------------

static uint32_t _asset_icon(const asset_t &asset, const shapes::figure_set_t **figures)
{
    *figures = &_icons();
    switch (asset.kind)
    {
    case asset_kind_t::folder:
        *figures = &ui::builtin_icons();
        return _builtin("folder");
    case asset_kind_t::picture:
        return _icon("photo");
    case asset_kind_t::sound:
        return _icon("music");
    case asset_kind_t::material:
        return _icon("box");
    case asset_kind_t::other:
        break;
    }
    *figures = &ui::builtin_icons();
    return _builtin("file");
}

// From the frame's temporary memory: there until the frame has been drawn.
static const char *_size_text(const asset_t &asset)
{
    if (asset.kind == asset_kind_t::folder)
    {
        return string_format(allocator_temporary(), asset.children == 1 ? "%u item" : "%u items", asset.children);
    }
    if (asset.size < 1024)
    {
        return string_format(allocator_temporary(), "%u B", (uint32_t)asset.size);
    }
    if (asset.size < 1024 * 1024)
    {
        return string_format(allocator_temporary(), "%.1f KB", (float64_t)asset.size / 1024.0);
    }
    return string_format(allocator_temporary(), "%.1f MB", (float64_t)asset.size / (1024.0 * 1024.0));
}

// What the tile at a place shows: pulled inside the solve, for the tiles on screen.
static void _tile(void *user_data, uint32_t index, uint64_t id, ui::tile_t *out)
{
    PYCO_UNUSED(index); // an asset is found by its id; its place is the view's business
    app_t *app = (app_t *)user_data;
    const asset_t *asset = _asset(app->project, id);
    if (!asset)
    {
        return;
    }
    out->label = asset->name;
    out->detail = _size_text(*asset);
    out->icon = _asset_icon(*asset, &out->figures);
    _thumbnail(app, *asset, &out->picture);
    out->no_drop = asset->kind != asset_kind_t::folder; // a file takes no file
}

// A label alone, which is what type-ahead walks: no picture is decoded for a tile a typed letter passes.
static const char *_tile_label(void *user_data, uint32_t index, uint64_t id)
{
    PYCO_UNUSED(index);
    const asset_t *asset = _asset(((app_t *)user_data)->project, id);
    return asset ? asset->name : "";
}

// ---- the material's slots ------------------------------------------------------------------------
// A slot is handed an id and asks what it means: these four functions are the whole of what the
// reference fields know about an asset. `user_data` says which kind the slot holds.

struct slot_t
{
    app_t *app;
    asset_kind_t kind;
};

static bool _slot_describe(void *user_data, uint64_t value, ui::reference_t *out)
{
    const slot_t *slot = (const slot_t *)user_data;
    const asset_t *asset = _asset(slot->app->project, value);
    out->detail = KIND_NAMES[(uint32_t)slot->kind];
    if (!asset)
    {
        return false; // moved out from under the app, or deleted: the field says missing
    }
    const asset_t *parent = _asset(slot->app->project, asset->parent);
    out->name = asset->name;
    out->detail = parent && parent->id != slot->app->project.root_id ? string_format(allocator_temporary(), "%s/", _relative(slot->app->project, *parent)) : "/";
    out->icon = _asset_icon(*asset, &out->figures);
    _thumbnail(slot->app, *asset, &out->picture);
    return true;
}

// The index-th asset of the slot's kind whose name holds what was typed, in name order; 0 past the
// last. Worked out afresh at each ask, which for the rows a picker shows over a few hundred assets
// is nothing; a project of a hundred thousand keeps the list between asks, keyed on what was typed.
static uint64_t _slot_match(const slot_t &slot, const char *filter, uint32_t wanted, uint32_t *count)
{
    const project_t &project = slot.app->project;
    sort_entry_t *entries = allocate_array<sort_entry_t>(allocator_temporary(), project.assets.length + 1);
    uint32_t found = 0;
    for (uint32_t index = 0; index < project.assets.length; index++)
    {
        const asset_t &asset = project.assets.data[index];
        if (asset.kind == slot.kind && _contains_text(asset.name, filter ? filter : ""))
        {
            entries[found++] = {asset.id, asset.name, asset.kind, asset.size};
        }
    }
    SORT_COLUMN = COLUMN_NAME;
    SORT_DESCENDING = false;
    qsort(entries, found, sizeof(sort_entry_t), _compare_entries);
    if (count)
    {
        *count = found;
    }
    return wanted < found ? entries[wanted].id : 0;
}

static uint32_t _slot_count(void *user_data, const char *filter)
{
    uint32_t count = 0;
    _slot_match(*(const slot_t *)user_data, filter, 0, &count);
    return count;
}

static uint64_t _slot_candidate(void *user_data, const char *filter, uint32_t index) { return _slot_match(*(const slot_t *)user_data, filter, index, nullptr); }

// The asset the one file of this frame's drag is, or 0: where the drag carries no file or
// several, where its file is not there or could not be asked, and where it is no asset of the
// project. The path is another application's spelling, so it is made canonical, as the root was -
// **which asks the disk**, and is why this is asked once a drag (`_declare`) and by no slot.
static uint64_t _dragged_file_asset(ui::builder_t frame, app_t *app)
{
    const void *data = nullptr;
    size_t size = 0;
    char **paths = nullptr;
    if (!ui::drag_data(frame, application::FORMAT_FILES, &data, &size) || filesystem::uri_list_paths(allocator_temporary(), data, size, &paths) != 1)
    {
        return 0;
    }
    const char *canonical = filesystem::canonical_path(allocator_temporary(), paths[0]);
    const asset_t *asset = canonical ? _asset_at(&app->project, canonical) : nullptr;
    return asset ? asset->id : 0;
}

// What a drag's bytes are to a slot: one asset of the kind it holds, or nothing - so a picture's
// slot does not light under a sound, nor under two pictures. **A lookup, and nothing but one**:
// the field asks it as it declares - on every frame a drag that offers one of its formats is in
// flight, for each of the three slots, and again at the drop - so it writes no file and asks the
// disk nothing. **Files, from another application, are looked up too and never imported**: one
// file that is an asset of the project already - a picture dragged back in from the file manager -
// is that asset, which the frame that first saw the drag worked out (`_dragged_file_asset`); a
// file from anywhere else is nothing to a slot, which holds an asset's id and has none for it.
// Importing is what a folder does, on a drop. The answer is looked up afresh here, by its id: an
// asset that went while the drag was held is no asset at the drop.
static bool _slot_resolve(void *user_data, const char *format, const void *data, size_t size, uint64_t *value)
{
    const slot_t *slot = (const slot_t *)user_data;
    const asset_t *asset = nullptr;
    if (ui::format_matches(ASSET_FORMAT.text, format))
    {
        uint64_t id = 0;
        if (size != sizeof(id))
        {
            return false;
        }
        memcpy(&id, data, sizeof(id));
        asset = _asset(slot->app->project, id);
    }
    else if (ui::format_matches(application::FORMAT_FILES, format))
    {
        asset = _asset(slot->app->project, slot->app->drag_file_asset);
    }
    if (!asset || asset->kind != slot->kind)
    {
        return false;
    }
    *value = asset->id;
    return true;
}

// ---- the window ------------------------------------------------------------------------------

static rectangle_t _points(rectangle_t pixels, float32_t scale) { return {pixels.x / scale, pixels.y / scale, pixels.width / scale, pixels.height / scale}; }

static void _titlebar(ui::builder_t frame, app_t *app)
{
    application::titlebar_metrics_t metrics = application::titlebar_metrics(app->window);
    ui::begin_titlebar(frame);
    // where it is working: this moves and copies real files, and only under here
    ui::text(frame, ui::format(frame, "pyco base assets - %s", app->project.root), {.truncate = pyco::text::truncate_t::middle, .width = ui::grow()});
    ui::titlebar_right(frame);
    if (!metrics.system_buttons)
    {
        if (ui::icon_button(frame, ui::builtin_icons(), _builtin("minus"), "##minimise", {.kind = ui::button_kind_t::ghost, .tooltip = "Minimise"}))
        {
            application::minimize(app->window);
        }
        if (ui::icon_button(frame, ui::builtin_icons(), _builtin("square"), "##restore", {.kind = ui::button_kind_t::ghost, .tooltip = "Maximise"}))
        {
            if (application::is_maximized(app->window))
            {
                application::restore(app->window);
            }
            else
            {
                application::maximize(app->window);
            }
        }
        if (ui::icon_button(frame, ui::builtin_icons(), _builtin("x"), "##close", {.kind = ui::button_kind_t::danger, .tooltip = "Close"}))
        {
            application::request_quit();
        }
    }
    ui::end_titlebar(frame);
}

// A row of the folder tree, as the tree declares it: where a drop on it is read, and where the
// selftest learns where it is.
static void _tree_row(void *user_data, ui::builder_t frame, const ui::tree_row_t &row)
{
    app_t *app = (app_t *)user_data;
    if (app->probe.row_count < ROW_PROBES)
    {
        app->probe.rows[app->probe.row_count] = row.id;
        app->probe.row_boxes[app->probe.row_count++] = _points(row.item.rectangle, ui::scale(frame));
    }
    if (row.item.drag_over)
    {
        _over(app, row.id, row.item.drop.operation);
    }
    if (row.item.dropped)
    {
        _take(app, row.item.drop, row.id);
    }
}

static void _folders(ui::builder_t frame, app_t *app)
{
    // on the page's own ground: a selected row is `surface_active`, which on the Default preset is the very value of the recessed strips
    ui::begin_box(frame, {.id = "folders", .width = ui::grow(), .height = ui::grow(), .padding = ui::edges(0.0f, 6.0f)});
    ui::tree_options_t options = {};
    options.drag_formats = DRAG_FORMATS; // a folder is carried like a file: into another folder, or onto a path
    options.drag_format_count = PYCO_COUNT_OF(DRAG_FORMATS);
    options.drag_provide = _provide;
    options.drag_operations = DRAG_OPERATIONS;
    options.drop_target = &FOLDER_TARGET; // every row is a folder and takes files; a shut one springs open under a held drag, which is the tree's own doing
    options.row_callback = _tree_row;
    options.user_data = app;
    app->probe.row_count = 0;
    ui::tree_event_t event = ui::tree_view(frame, &app->tree, app->nodes.data, app->nodes.length, options);
    if (event.selection_changed && app->tree.active && app->tree.active != app->folder)
    {
        _go(app, app->tree.active);
    }
    ui::end_box(frame);
}

// A thing on the browser's bar, written down for the selftest: where the last frame put it.
static void _bar_probe(ui::builder_t frame, app_t *app, const char *name, uint64_t id)
{
    ui::element_result_t solved = ui::element_result(frame, id);
    if (solved.present && !solved.hidden && app->probe.bar_count < BAR_PROBES)
    {
        app->probe.bar_names[app->probe.bar_count] = name;
        app->probe.bar_parts[app->probe.bar_count++] = _points(solved.rectangle, ui::scale(frame));
    }
}

// One level of the path that is a folder to go to: a button, on an item that takes what is let go
// on it - a press opens the folder, and a drag let go on it moves what is carried up to it.
static void _crumb(ui::builder_t frame, app_t *app, const asset_t &folder)
{
    bool root = folder.id == app->project.root_id;
    ui::item_t crumb = ui::begin_item(frame, {.id = "crumb", .key = folder.id, .direction = ui::direction_t::row, .align_y = ui::alignment_t::center}, {.drop_target = &FOLDER_TARGET});
    bool pressed = root ? ui::icon_button(frame, _icons(), _icon("home"), "##project", {.kind = ui::button_kind_t::ghost, .width = CRUMB_SQUARE, .tooltip = "The project"}) : ui::button(frame, folder.name, {.kind = ui::button_kind_t::ghost, .key = folder.id});
    ui::end_box(frame);
    if (pressed && folder.id != app->folder)
    {
        _go(app, folder.id);
    }
    if (crumb.drag_over)
    {
        _over(app, folder.id, crumb.drop.operation);
    }
    if (crumb.dropped)
    {
        _take(app, crumb.drop, folder.id);
    }
}

// The folder's path, each level a folder of its own. **A path has no bound and a bar has**, so the
// row is the solver's collapsing kind: the levels that do not fit are folded away, nearest the
// project first, and stand behind one "..." crumb whose menu goes to each of them - the way every
// file dialog does it. Home never folds, and neither does **the folder being shown**, which is
// what says where the person is: it is the last thing on the path to give way, and only when it
// alone does not fit is its name cut. What the solve folded is read back the frame after
// (`element_result(...).hidden`), so the "..." is declared only once something has been folded
// and never folds itself - a bar that fits carries none, and the two states cannot chase each
// other. A folded level takes no drop, being nowhere: the tree beside the bar is the way to a
// folder that is not on it.
// Where a walk of the levels between the project and the folder shown begins, from the project's side: one past the
// nearest, `depth - 1` - and 0 for a depth of 0, a folder that resolves to no asset, whose `depth - 1` once wrapped and
// read the chain far past its 32. A walk takes `level > 1` and steps first, so it sees depth - 2 .. 1.
static uint32_t _nearest_between(uint32_t depth) { return depth > 0 ? depth - 1 : 0; }

static void _breadcrumb(ui::builder_t frame, app_t *app)
{
    uint64_t chain[32]; // the folder shown first, the project last
    uint32_t depth = 0;
    for (const asset_t *asset = _asset(app->project, app->folder); asset && depth < PYCO_COUNT_OF(chain); asset = _asset(app->project, asset->parent))
    {
        chain[depth++] = asset->id;
    }
    uint64_t row_id = ui::id(frame, "breadcrumb");
    bool folded = false;
    for (uint32_t level = 1; level + 1 < depth; level++) // the levels between the project and the folder shown
    {
        folded = folded || ui::element_result(frame, ui::child_id(row_id, "level", chain[level])).hidden;
    }
    app->probe.crumbs_folded = folded;
    app->probe.folded = {};
    app->probe.folded_count = 0;
    ui::begin_box(frame, {.id = "breadcrumb", .direction = ui::direction_t::row, .gap = ui::points(CRUMB_GAP), .align_y = ui::alignment_t::center, .collapse = true});

    // the project: always there
    ui::begin_box(frame, {.id = "level", .key = app->project.root_id, .direction = ui::direction_t::row, .align_y = ui::alignment_t::center, .never_collapse = true});
    _crumb(frame, app, *_asset(app->project, app->project.root_id));
    ui::end_box(frame);
    _bar_probe(frame, app, "home", ui::child_id(row_id, "level", app->project.root_id));

    // what was folded, behind one crumb that never folds
    if (folded)
    {
        ui::begin_box(frame, {.id = "folded", .direction = ui::direction_t::row, .align_y = ui::alignment_t::center, .never_collapse = true});
        ui::icon(frame, ui::builtin_icons(), _builtin("chevron-right"), {.size = CRUMB_CHEVRON});
        if (ui::icon_button(frame, _icons(), _icon("dots"), "##folded", {.kind = ui::button_kind_t::ghost, .width = CRUMB_SQUARE, .tooltip = "The folders between"}))
        {
            ui::open_popup(frame, "folded levels");
        }
        app->probe.folded = _points(ui::element_result(frame, ui::element_id(frame, ui::last(frame))).rectangle, ui::scale(frame));
        if (ui::begin_popup(frame, "folded levels"))
        {
            for (uint32_t level = _nearest_between(depth); level > 1;) // from the project's side down, as the path reads
            {
                level--;
                const asset_t *folder = _asset(app->project, chain[level]);
                if (!ui::element_result(frame, ui::child_id(row_id, "level", chain[level])).hidden)
                {
                    continue; // it is on the bar
                }
                // a row's id is its label, and two levels of a path may have one name (`a/b/a`): the
                // folder's id after "##" is what makes two rows of them, each going where it says
                if (ui::menu_item(frame, ui::builtin_icons(), _builtin("folder"), string_format(allocator_temporary(), "%s##%llu", folder->name, (unsigned long long)folder->id)))
                {
                    _go(app, folder->id);
                }
                if (app->probe.folded_count < ROW_PROBES)
                {
                    app->probe.folded_rows[app->probe.folded_count] = folder->id;
                    app->probe.folded_boxes[app->probe.folded_count++] = _points(ui::element_result(frame, ui::element_id(frame, ui::last(frame))).rectangle, ui::scale(frame));
                }
            }
            ui::end_popup(frame);
        }
        ui::end_box(frame);
        _bar_probe(frame, app, "folded", ui::child_id(row_id, "folded"));
    }

    // the levels between, which fold: the nearer the project the sooner
    for (uint32_t level = _nearest_between(depth); level > 1;)
    {
        level--;
        const asset_t *folder = _asset(app->project, chain[level]);
        ui::begin_box(frame, {.id = "level", .key = folder->id, .direction = ui::direction_t::row, .align_y = ui::alignment_t::center, .priority = depth - level});
        ui::icon(frame, ui::builtin_icons(), _builtin("chevron-right"), {.size = CRUMB_CHEVRON});
        _crumb(frame, app, *folder);
        ui::end_box(frame);
        _bar_probe(frame, app, "level", ui::child_id(row_id, "level", folder->id));
    }

    // the folder shown: never folded, and its name the last thing to be cut. It is where the person
    // is and not somewhere to go, so it is a name and no button - and it still takes a drop, which
    // is a drop in this folder. Its crumb is a **row**: a `fit` leaf lying across a column keeps
    // its own width however narrow the column is made, so the name was never cut at all and ran
    // on under the search field - it has to lie along its box to be cut with it.
    app->probe.crumb_shown = depth <= 1;
    app->probe.shown_crumb = {};
    app->probe.shown_name = {};
    if (depth > 1)
    {
        const asset_t *shown = _asset(app->project, chain[0]);
        const ui::theme_t &tokens = ui::theme(frame);
        ui::begin_box(frame, {.id = "level", .key = shown->id, .width = ui::fit(CRUMB_CHEVRON + CRUMB_NAME_FLOOR), .direction = ui::direction_t::row, .align_y = ui::alignment_t::center, .never_collapse = true});
        ui::icon(frame, ui::builtin_icons(), _builtin("chevron-right"), {.size = CRUMB_CHEVRON});
        ui::item_t crumb = ui::begin_item(frame, {.id = "crumb", .key = shown->id, .width = ui::fit(CRUMB_NAME_FLOOR), .direction = ui::direction_t::row, .padding = ui::edges(CRUMB_NAME_PADDING, 0.0f)}, {.drop_target = &FOLDER_TARGET});
        ui::text(frame, shown->name, {.truncate = pyco::text::truncate_t::end, .width = ui::fit(CRUMB_NAME_FLOOR - 2.0f * CRUMB_NAME_PADDING), .style = {.text = ui::solid(tokens.text)}, .id = "name"});
        ui::end_box(frame);
        ui::end_box(frame);
        if (crumb.drag_over)
        {
            _over(app, shown->id, crumb.drop.operation);
        }
        if (crumb.dropped)
        {
            _take(app, crumb.drop, shown->id);
        }
        ui::element_result_t solved = ui::element_result(frame, ui::child_id(row_id, "level", shown->id));
        app->probe.crumb_shown = solved.present && !solved.hidden;
        uint64_t crumb_id = ui::child_id(ui::child_id(row_id, "level", shown->id), "crumb", shown->id);
        app->probe.shown_crumb = _points(ui::element_result(frame, crumb_id).rectangle, ui::scale(frame));
        app->probe.shown_name = _points(ui::element_result(frame, ui::child_id(crumb_id, "name")).rectangle, ui::scale(frame));
        _bar_probe(frame, app, "shown", ui::child_id(row_id, "level", shown->id));
    }
    ui::end_box(frame);
}

static const asset_t *_selected_one(const app_t &app)
{
    const list_t<uint64_t> &selection = app.mode == MODE_LIST ? app.table.selection : app.tiles.selected;
    return selection.length == 1 ? _asset(app.project, selection.data[0]) : nullptr;
}

static uint32_t _selected_count(const app_t &app) { return app.mode == MODE_LIST ? app.table.selection.length : app.tiles.selected.length; }

// The menu a right click asks for: on a tile or a row, what can be done to it; on the folder's own
// ground, what can be done in it.
static void _context_menu(ui::builder_t frame, app_t *app)
{
    if (!ui::begin_popup(frame, "context"))
    {
        return;
    }
    const asset_t *asset = _asset(app->project, app->context_asset);
    if (asset)
    {
        if (asset->kind == asset_kind_t::folder && ui::menu_item(frame, ui::builtin_icons(), _builtin("folder-open"), "Open"))
        {
            _go(app, asset->id);
        }
        if (ui::menu_item(frame, ui::builtin_icons(), _builtin("pencil"), "Rename", "F2"))
        {
            if (app->mode == MODE_TILES)
            {
                ui::tile_view_rename(&app->tiles, asset->id, asset->name);
            }
            else
            {
                // the list has no field of its own: the tiles do the renaming
                app->mode = MODE_TILES;
                app->lists_stale = true;
                ui::tile_view_select(&app->tiles, asset->id, false);
                ui::tile_view_reveal(&app->tiles, asset->id);
                ui::tile_view_rename(&app->tiles, asset->id, asset->name);
            }
        }
    }
    else if (ui::menu_item(frame, _icons(), _icon("folder-plus"), "New folder"))
    {
        _queue(app, {.kind = command_kind_t::new_folder, .target = app->folder});
    }
    ui::end_popup(frame);
}

// What activating an asset does: a folder opens; a file has nothing here to open it.
static void _activate(app_t *app, uint64_t id)
{
    const asset_t *asset = _asset(app->project, id);
    if (!asset)
    {
        return;
    }
    if (asset->kind == asset_kind_t::folder)
    {
        _go(app, id);
    }
    else
    {
        snprintf(app->message, sizeof(app->message), "%s: this example has nothing to open a file with - drag it onto a slot", asset->name);
    }
}

static void _tiles(ui::builder_t frame, app_t *app)
{
    uint64_t view_id = ui::tile_view_id(frame, app->tiles);
    if (app->home)
    {
        app->home = false;
        ui::set_scroll_offset(frame, view_id, {}); // a folder just opened is shown from its top, not from where the last one was left
    }
    ui::tile_view_options_t options = {};
    options.tile = _tile;
    options.label = _tile_label;
    options.user_data = app;
    options.tile_size = app->tile_size;
    options.details = true;
    options.zoom = true;
    options.multiple_selection = true;
    options.marquee = true;
    options.drag_formats = DRAG_FORMATS;
    options.drag_format_count = PYCO_COUNT_OF(DRAG_FORMATS);
    options.drag_provide = _provide;
    options.drag_operations = DRAG_OPERATIONS;
    options.drop_target = &FOLDER_TARGET; // a folder's tile takes files, and so does the ground between the tiles: that is the folder shown
    ui::tile_view_event_t event = ui::tile_view(frame, &app->tiles, app->shown.data, app->shown.length, options);
    if (event.tile_size > 0.0f)
    {
        app->tile_size = event.tile_size; // the wheel's zoom is the view's answer and the app's number
    }
    if (event.activated)
    {
        _activate(app, event.activated);
    }
    if (event.renamed)
    {
        command_t command = {.kind = command_kind_t::rename, .target = event.renamed};
        snprintf(command.text, sizeof(command.text), "%s", app->tiles.rename_text);
        _queue(app, command);
    }
    if (event.context_requested)
    {
        app->context_asset = event.context_tile;
        ui::open_popup_anchored(frame, "context", event.context_element);
    }
    if (event.drag_over)
    {
        _over(app, event.drag_over_tile ? event.drag_over_tile : app->folder, event.drop.operation);
    }
    if (event.dropped)
    {
        _take(app, event.drop, event.dropped_on ? event.dropped_on : app->folder);
    }

    // where things are, for the selftest: the view, how far it is scrolled, and the tiles it asked after
    float32_t scale = ui::scale(frame);
    ui::element_result_t view = ui::element_result(frame, view_id);
    app->probe.view = _points(view.rectangle, scale);
    app->probe.scroll = ui::scroll_offset(frame, view_id).y;
    for (uint32_t index = 0; index < WATCH_COUNT; index++)
    {
        ui::element_result_t tile = app->probe.watch[index] ? ui::element_result(frame, ui::tile_view_id(frame, app->tiles, app->probe.watch[index])) : ui::element_result_t{};
        app->probe.watched[index] = _points(tile.rectangle, scale);
        float32_t middle = app->probe.watched[index].y + app->probe.watched[index].height * 0.5f;
        app->probe.present[index] = tile.present && !tile.hidden && middle > app->probe.view.y && middle < app->probe.view.y + app->probe.view.height;
    }
}

static void _list_cell(void *user_data, uint32_t row_index, uint64_t row_id, uint64_t column_id, ui::table_cell_t *out)
{
    PYCO_UNUSED(row_index);
    app_t *app = (app_t *)user_data;
    const asset_t *asset = _asset(app->project, row_id);
    if (!asset)
    {
        return;
    }
    if (column_id == COLUMN_NAME)
    {
        out->text = asset->name;
        out->icon = _asset_icon(*asset, &out->figures);
    }
    else if (column_id == COLUMN_KIND)
    {
        out->text = KIND_NAMES[(uint32_t)asset->kind];
        out->dimmed = true;
    }
    else
    {
        out->text = _size_text(*asset);
        out->dimmed = true;
    }
}

// The table's `no_drop`: a folder's row takes files and a file's row takes nothing.
static bool _list_row_takes(void *user_data, uint32_t row_index, uint64_t row_id)
{
    PYCO_UNUSED(row_index);
    const asset_t *asset = _asset(((app_t *)user_data)->project, row_id);
    return asset && asset->kind == asset_kind_t::folder;
}

static void _list_row(void *user_data, ui::builder_t frame, const ui::table_row_t &row)
{
    app_t *app = (app_t *)user_data;
    if (app->probe.list_count < ROW_PROBES)
    {
        app->probe.list_rows[app->probe.list_count] = row.id;
        app->probe.list_boxes[app->probe.list_count++] = _points(row.item.rectangle, ui::scale(frame));
    }
    if (row.item.drag_over)
    {
        _over(app, row.id, row.item.drop.operation);
    }
    if (row.item.dropped)
    {
        _take(app, row.item.drop, row.id);
    }
}

// The same folder as rows. The list stands on an item of the app's that takes files for the folder
// shown, which is what the tile view's own ground is: a table's rows fill only what they need, and
// a file let go under the last of them is let go in the folder.
static void _list(ui::builder_t frame, app_t *app)
{
    static const ui::table_column_t columns[] = {
        {.id = COLUMN_NAME, .label = "Name", .minimum_width = 160.0f, .sortable = true},
        {.id = COLUMN_KIND, .label = "Kind", .width = 110.0f, .sortable = true},
        {.id = COLUMN_SIZE, .label = "Size", .width = 96.0f, .sortable = true, .right_aligned = true},
    };
    ui::item_t ground = ui::begin_item(frame, {.id = "list ground", .width = ui::grow(), .height = ui::grow()}, {.drop_target = &FOLDER_TARGET});
    ui::table_options_t options = {};
    options.multiple_selection = true;
    options.striped = true;
    options.cell = _list_cell;
    options.row_callback = _list_row;
    options.row_takes = _list_row_takes;
    options.user_data = app;
    options.drag_formats = DRAG_FORMATS;
    options.drag_format_count = PYCO_COUNT_OF(DRAG_FORMATS);
    options.drag_provide = _provide;
    options.drag_operations = DRAG_OPERATIONS;
    options.drop_target = &FOLDER_TARGET;
    app->probe.list_count = 0;
    ui::table_event_t event = ui::table_view(frame, &app->table, columns, PYCO_COUNT_OF(columns), app->shown.data, app->shown.length, options);
    if (event.context_menu)
    {
        app->context_asset = event.context_menu;
        ui::open_popup(frame, "context");
    }
    ui::end_box(frame);
    if (event.sorted)
    {
        app->lists_stale = true; // the order is the app's: the table says which column, and the rows are sorted before the next frame
    }
    if (event.activated)
    {
        _activate(app, event.activated);
    }
    if (ground.drag_over && !app->over_folder)
    {
        _over(app, app->folder, ground.drop.operation);
    }
    if (ground.dropped)
    {
        _take(app, ground.drop, app->folder);
    }
}

static void _browser(ui::builder_t frame, app_t *app)
{
    ui::begin_box(frame, {.id = "browser", .width = ui::grow(), .height = ui::grow()});
    ui::begin_toolbar(frame);
    // **The bar holds what is on it at every width the pane can be.** One row of the example's own,
    // so its gaps are numbers: the path, which is as wide as it is and folds where it does not
    // fit; a spacer; the search field, which is the part with slack - its floor, and its full
    // width where there is room; and the two things that are as wide as they are, the modes and
    // the size. The pane's floor (BROWSER_FLOOR) is what cannot fold, so no divider and no window
    // takes the bar under it - and nothing on it is ever squeezed.
    uint64_t bar_id = ui::id(frame, "bar");
    app->probe.bar = _points(ui::element_result(frame, bar_id).rectangle, ui::scale(frame));
    app->probe.bar_count = 0;
    ui::begin_box(frame, {.id = "bar", .width = ui::grow(), .direction = ui::direction_t::row, .gap = ui::points(BAR_GAP), .align_y = ui::alignment_t::center});
    _breadcrumb(frame, app);
    ui::spacer(frame);
    ui::begin_box(frame, {.id = "search", .width = ui::grow(4.0f, SEARCH_FLOOR, SEARCH_WIDTH)});
    if (ui::search_field(frame, "##search", app->search, sizeof(app->search), {.placeholder = "Search this folder"}).changed)
    {
        app->lists_stale = true;
    }
    ui::end_box(frame);
    _bar_probe(frame, app, "search", ui::child_id(bar_id, "search"));
    uint32_t mode = app->mode;
    ui::begin_box(frame, {.id = "modes", .width = ui::fixed(MODE_WIDTH), .direction = ui::direction_t::row, .align_x = ui::alignment_t::end});
    bool switched = ui::button_group(frame, MODE_LABELS, PYCO_COUNT_OF(MODE_LABELS), &mode);
    ui::end_box(frame);
    _bar_probe(frame, app, "modes", ui::child_id(bar_id, "modes"));
    if (switched)
    {
        // the selection goes with the person from one view of the folder to the other
        list_t<uint64_t> *from = app->mode == MODE_LIST ? &app->table.selection : &app->tiles.selected;
        list_t<uint64_t> *to = app->mode == MODE_LIST ? &app->tiles.selected : &app->table.selection;
        to->allocator = to->allocator ? to->allocator : app->allocator;
        to->length = 0;
        for (uint32_t index = 0; index < from->length; index++)
        {
            list_push(to, from->data[index]);
        }
        app->mode = mode;
        app->lists_stale = true;
    }
    ui::begin_box(frame, {.id = "size", .width = ui::fixed(SLIDER_WIDTH)});
    ui::slider(frame, "##size", &app->tile_size, {.minimum = TILE_SIZE_SMALLEST, .maximum = TILE_SIZE_LARGEST, .step = 1.0, .disabled = app->mode == MODE_LIST});
    ui::tooltip(frame, "The tiles' size - Control or Command and the wheel, or a pinch, over the tiles");
    ui::end_box(frame);
    _bar_probe(frame, app, "size", ui::child_id(bar_id, "size"));
    ui::end_box(frame); // the bar
    ui::end_toolbar(frame);
    if (app->mode == MODE_LIST)
    {
        _list(frame, app);
    }
    else
    {
        _tiles(frame, app);
    }
    _context_menu(frame, app);
    ui::end_box(frame);
}

// One slot of the material: a reference field over the app's four functions, and what happened to
// it said in the statusbar.
static void _slot(ui::builder_t frame, app_t *app, const char *label, const char *id, asset_kind_t kind, uint64_t *value, uint32_t field)
{
    if (!ui::begin_property(frame, &app->properties, label))
    {
        return;
    }
    slot_t slot = {app, kind}; // read during the call, so the stack will do
    ui::reference_field_options_t options = {};
    options.describe = _slot_describe;
    options.candidate_count = _slot_count;
    options.candidate = _slot_candidate;
    options.formats = TAKEN_FORMATS; // the app's own ids; and a file, which a slot takes where it is one of the project's own
    options.format_count = PYCO_COUNT_OF(TAKEN_FORMATS);
    options.resolve = _slot_resolve;
    options.user_data = &slot;
    if (field == FIELD_ALBEDO && app->stage_picker)
    {
        // A headless run cannot press the slot's door, so --open picker asks for the same layer once,
        // by the name the field gives it: the field's own id with "picker" one level under it.
        app->stage_picker = false;
        ui::open(frame, ui::child_id(ui::id(frame, id), "picker"), {.kind = ui::layer_kind_t::popup, .anchor_id = ui::id(frame, id), .placement = {.gap = 4.0f}, .focus = ui::layer_focus_t::take});
    }
    ui::reference_event_t event = ui::reference_field(frame, id, value, options);
    _over_field(frame, app, id, label);
    app->probe.fields[field] = _points(ui::element_result(frame, ui::id(frame, id)).rectangle, ui::scale(frame));
    const asset_t *now = _asset(app->project, *value);
    if (event.dropped || event.picked)
    {
        snprintf(app->message, sizeof(app->message), "%s is now %s", label, now ? now->name : "nothing");
    }
    else if (event.cleared)
    {
        snprintf(app->message, sizeof(app->message), "%s was cleared", label);
    }
    else if ((event.located || event.opened) && now)
    {
        _go(app, now->parent, now->id); // "show me where this is": its folder, with it selected
    }
    ui::end_property(frame, &app->properties);
}

static void _inspector(ui::builder_t frame, app_t *app)
{
    ui::begin_box(frame, {.id = "inspector",
                          .width = ui::grow(),
                          .height = ui::grow(),
                          .padding = {.left = ui::points(1.0f), .top = ui::points(8.0f), .right = ui::points(ui::scrollbar_width(frame)), .bottom = ui::points(8.0f)},
                          .overflow = ui::overflow_t::scroll_y,
                          .scrollbars = true});
    float32_t scale = ui::scale(frame);
    if (ui::begin_properties(frame, &app->properties, {.label_width = INSPECTOR_LABELS, .minimum_label_width = INSPECTOR_LABELS_FLOOR, .minimum_value_width = INSPECTOR_VALUE_FLOOR}))
    {
        if (ui::begin_property_group(frame, &app->properties, "Material"))
        {
            if (ui::begin_property(frame, &app->properties, "Name"))
            {
                // a text field takes text and nothing else: a file carried over it lights nothing
                ui::text_field(frame, "##name", app->material.name, sizeof(app->material.name));
                app->probe.fields[FIELD_NAME] = _points(ui::element_result(frame, ui::id(frame, "##name")).rectangle, scale);
                ui::end_property(frame, &app->properties);
            }
            _slot(frame, app, "Albedo", "##albedo", asset_kind_t::picture, &app->material.albedo, FIELD_ALBEDO);
            _slot(frame, app, "Normal map", "##normal", asset_kind_t::picture, &app->material.normal, FIELD_NORMAL);
            _slot(frame, app, "Footstep", "##sound", asset_kind_t::sound, &app->material.sound, FIELD_SOUND);
            if (ui::begin_property(frame, &app->properties, "Export to"))
            {
                // a path takes one file of its kind, as text/uri-list - the drag's second format
                if (ui::path_field(frame, "##export", app->material.export_path, sizeof(app->material.export_path), {.kind = ui::path_field_kind_t::save_file, .extensions = "pdoc", .placeholder = "a .pdoc file"}).committed)
                {
                    snprintf(app->message, sizeof(app->message), "It would export to %s", app->material.export_path);
                }
                app->probe.fields[FIELD_EXPORT] = _points(ui::element_result(frame, ui::id(frame, "##export")).rectangle, scale);
                _over_field(frame, app, "##export", "the export path");
                ui::end_property(frame, &app->properties);
            }
            ui::end_property_group(frame, &app->properties);
        }
        const asset_t *one = _selected_one(*app);
        uint32_t selected = _selected_count(*app);
        if (ui::begin_property_group(frame, &app->properties, "Selection", {.summary = selected ? ui::format(frame, "%u", selected) : "none"}))
        {
            if (one)
            {
                if (ui::begin_property(frame, &app->properties, "File", {.read_only = true}))
                {
                    ui::text(frame, one->name, {.truncate = pyco::text::truncate_t::middle, .width = ui::grow()});
                    ui::end_property(frame, &app->properties);
                }
                if (ui::begin_property(frame, &app->properties, "Kind", {.read_only = true}))
                {
                    ui::text_muted(frame, KIND_NAMES[(uint32_t)one->kind]);
                    ui::end_property(frame, &app->properties);
                }
                if (ui::begin_property(frame, &app->properties, "Size", {.read_only = true}))
                {
                    ui::text_muted(frame, _size_text(*one));
                    ui::end_property(frame, &app->properties);
                }
                if (ui::begin_property(frame, &app->properties, "Path", {.read_only = true}))
                {
                    ui::text_muted(frame, _relative(app->project, *one), {.truncate = pyco::text::truncate_t::middle, .width = ui::grow()});
                    ui::end_property(frame, &app->properties);
                }
            }
            else if (ui::begin_property(frame, &app->properties, "Files", {.read_only = true}))
            {
                ui::text_muted(frame, selected ? ui::format(frame, "%u selected", selected) : "nothing selected");
                ui::end_property(frame, &app->properties);
            }
            ui::end_property_group(frame, &app->properties);
        }
        ui::end_properties(frame, &app->properties);
    }
    ui::text_muted(frame, "Drag a picture onto Albedo or Normal map and a sound onto Footstep; a slot lights only under what it would hold. A click on a slot's name shows where the thing is. Files dragged in from another application are copied into the folder they are let go on. Nothing is written outside the project: the export path is only kept.",
                   {.wrap = pyco::text::wrap_t::word, .width = ui::grow(), .padding = ui::edges(12.0f, 10.0f)});
    ui::end_box(frame);
}

static const char *_operation_word(uint32_t operation)
{
    if (operation == application::DROP_COPY)
    {
        return "copy";
    }
    return operation == application::DROP_LINK ? "link" : "move";
}

static void _statusbar(ui::builder_t frame, app_t *app)
{
    const asset_t *folder = _asset(app->project, app->folder);
    uint32_t selected = _selected_count(*app);
    ui::begin_statusbar(frame);
    ui::statusbar_item(frame, ui::builtin_icons(), _builtin("folder-open"), folder && folder->id != app->project.root_id ? _relative(app->project, *folder) : "Project", ui::statusbar_item_kind_t::accent);
    ui::statusbar_item(frame, ui::format(frame, app->shown.length == 1 ? "%u item" : "%u items", app->shown.length), ui::statusbar_item_kind_t::normal, 0.0f, 1);
    if (selected)
    {
        ui::statusbar_item(frame, ui::format(frame, "%u selected", selected), ui::statusbar_item_kind_t::normal, 0.0f, 2);
    }
    ui::statusbar_separator(frame);
    if (app->drag_in_flight)
    {
        // what is carried, and what letting go here would do
        const asset_t *target = app->over_folder ? _asset(app->project, app->over_target) : nullptr;
        const char *carried = ui::format(frame, app->drag_count == 1 ? "Carrying %u item" : "Carrying %u items", app->drag_count);
        if (app->drag_external)
        {
            // held by another application, which draws it: files - a folder copies them in - or text
            carried = app->drag_files ? ui::format(frame, app->drag_count == 1 ? "%u file from another application" : "%u files from another application", app->drag_count) : "Text from another application";
        }
        if (app->over_field)
        {
            ui::statusbar_item(frame, ui::format(frame, "%s - release to set %s", carried, app->over_field), ui::statusbar_item_kind_t::normal, 0.0f, 3);
        }
        else if (target && app->over_operation)
        {
            const char *where = target->id == app->project.root_id ? "the project" : target->name;
            ui::statusbar_item(frame, ui::format(frame, "%s - release to %s into %s", carried, _operation_word(app->over_operation), where), ui::statusbar_item_kind_t::normal, 0.0f, 3);
        }
        else
        {
            ui::statusbar_item(frame, carried, ui::statusbar_item_kind_t::normal, 0.0f, 3);
        }
    }
    else if (app->message[0])
    {
        ui::statusbar_item(frame, app->message, ui::statusbar_item_kind_t::normal, 0.0f, 3);
    }

    ui::statusbar_right(frame);
    if (ui::statusbar_item(frame, PRESET_LABELS[(uint32_t)app->preset]))
    {
        ui::open_popup(frame, "theme");
    }
    ui::tooltip(frame, "The theme preset");
    if (ui::begin_popup(frame, "theme"))
    {
        for (uint32_t index = 0; index < PYCO_COUNT_OF(PRESET_LABELS); index++)
        {
            if (ui::menu_item(frame, PRESET_LABELS[index], nullptr, index == (uint32_t)app->preset) && index != (uint32_t)app->preset)
            {
                app->preset = (ui::theme_preset_t)index;
                ui::set_theme(ui::context(frame), app->preset);
            }
        }
        ui::end_popup(frame);
    }
    ui::statusbar_separator(frame);
    ui::statusbar_item(frame, ui::backend(ui::context(frame)) == ui::backend_t::gpu ? "gpu" : "software");
    ui::end_statusbar(frame);
}

static void _declare(ui::builder_t frame, app_t *app)
{
    app->scale = ui::scale(frame);
    // The drag as this frame sees it. It is visible through the frame it ends in, which is where
    // what became of it is read - by anything, whether or not it was the drag's source.
    const ui::drag_payload_t *payload = ui::drag_payload(frame);
    app->drag_in_flight = payload && !payload->ended;
    app->drag_count = payload ? payload->count : 0;
    app->drag_external = payload && payload->external;
    app->drag_files = payload && ui::drag_offers(frame, application::FORMAT_FILES) != nullptr;
    // **What a dragged file is to the project is a fact of the drag**, so it is worked out once,
    // in the first frame that sees the drag, and the slots look the answer up: a slot's `resolve`
    // is asked as the slot declares - every frame the drag is in flight, by each slot - and the
    // disk asked there is asked three times a frame, and of a path that cannot be asked says three
    // lines to the log a frame for as long as it is held. **Every drag is asked afresh**, a file
    // of the project or not: the answer is one drag's, and says nothing of the next one's file.
    if (payload && payload->began)
    {
        app->drag_file_asset = _dragged_file_asset(frame, app);
    }
    app->over_folder = false;
    app->over_target = 0;
    app->over_operation = 0;
    app->over_field = nullptr;
    if (payload && payload->ended)
    {
        app->drags_ended++;
        app->last_operation = payload->operation;
        if (!payload->operation)
        {
            snprintf(app->message, sizeof(app->message), "Nothing took it");
        }
    }

    const ui::theme_t &tokens = ui::theme(frame);
    ui::begin_box(frame, {.id = "window", .width = ui::grow(), .height = ui::grow(), .style = {.fill = ui::solid(tokens.background)}});
    _titlebar(frame, app);
    ui::begin_box(frame, {.id = "body", .width = ui::grow(), .height = ui::grow(), .direction = ui::direction_t::row});
    // The floors are the bar's: the browser is never narrower than what its bar cannot fold, so
    // neither divider can put one of the bar's controls over another.
    const ui::pane_options_t outer = {.split = ui::split_axis_t::columns, .size = &app->tree_width, .minimum_first = TREE_FLOOR, .minimum_second = BROWSER_FLOOR + INSPECTOR_FLOOR + DIVIDER_ROOM};
    // the inspector keeps its width when the window resizes: the browser is what flexes
    const ui::pane_options_t inner = {.split = ui::split_axis_t::columns, .size = &app->inspector_width, .minimum_first = BROWSER_FLOOR, .minimum_second = INSPECTOR_FLOOR, .track_second = true};
    ui::begin_pane(frame, "workspace", outer);
    _folders(frame, app);
    ui::split_next(frame, outer);
    ui::begin_pane(frame, "work", inner);
    _browser(frame, app);
    ui::split_next(frame, inner);
    _inspector(frame, app);
    ui::end_pane(frame);
    ui::end_pane(frame);
    ui::end_box(frame); // the body
    _statusbar(frame, app);
    ui::end_box(frame); // the window
}

// The hit test the custom titlebar needs: the window's edges resize it and the bar drags it, from
// geometry the last solve recorded (titlebar_drag_at) - never from a hover state.
static application::hit_test_t _hit_test(application::window_t window, vector2_t point, void *user_data)
{
    using application::hit_test_t;
    app_t *app = (app_t *)user_data;
    int32_t width = 0;
    int32_t height = 0;
    application::window_size(window, &width, &height);
    const float32_t edge = 6.0f;
    if (!application::is_fullscreen(window) && !application::is_maximized(window))
    {
        bool left = point.x < edge;
        bool right = point.x > (float32_t)width - edge;
        bool top = point.y < edge;
        bool bottom = point.y > (float32_t)height - edge;
        if (top && left)
        {
            return hit_test_t::resize_top_left;
        }
        if (top && right)
        {
            return hit_test_t::resize_top_right;
        }
        if (bottom && left)
        {
            return hit_test_t::resize_bottom_left;
        }
        if (bottom && right)
        {
            return hit_test_t::resize_bottom_right;
        }
        if (top)
        {
            return hit_test_t::resize_top;
        }
        if (bottom)
        {
            return hit_test_t::resize_bottom;
        }
        if (left)
        {
            return hit_test_t::resize_left;
        }
        if (right)
        {
            return hit_test_t::resize_right;
        }
    }
    if (ui::titlebar_drag_at(app->panel, point.x, point.y) && !application::is_fullscreen(window))
    {
        return hit_test_t::draggable;
    }
    return hit_test_t::normal;
}

// ---- the selftest --------------------------------------------------------------------------------
// Every drag a person makes here, through the whole real chain: a pushed SDL event, application's
// translation, the ui's poll hook, the resolve. One event a frame, as a hand makes them - a press, a
// motion and a release in one frame are a different thing to the core, and not what is being proved -
// and every motion carries its deltas, since the drag threshold is a sum of them. Each step aims
// through what the last frame said of itself (`probe_t`) and each outcome is read off the disk and
// the app's own model, never off the view. **The ui's motion is off for the whole run**
// (`set_motion_scale(panel, 0)` in `main`): a menu on its way in is a transform root for the length
// of its entrance, and a row asked where it is in that time answers in the menu's own space - the
// first run of the folded levels' menu pressed at (4, 36) for a row that stood at (228, 78).
//
// **A drag from another application is SDL's drop events**, pushed like the rest: a begin and its
// positions over the window, then the files - or the text - and the complete in one frame, which is
// how the OS hands a drop over. What they carry stands in the directory the selftest was given,
// beside its project. A pushed drop has no drag pasteboard behind it, so nothing is known of it
// while it hovers and it is published for a frame when it is let go, as on every platform that
// cannot read ahead: that a slot **lights** under a picture before the release is therefore a
// hand's to check, and what is checked here is what a drop comes to.

constexpr uint32_t ACTION_CAPACITY = 48;
constexpr uint32_t DROP_PATHS = 5; // the most one pushed drop carries

enum class action_kind_t : uint32_t
{
    idle = 0, // a frame with nothing in it
    move,
    press,
    release,
    escape,
    copy_key, // down or up
    wait,     // seconds, on the clock: a spring delay, an edge's rest
    // a drag from another application, as SDL tells of one
    drop_arrive, // it comes over the window, at `to`
    drop_move,   // ... moves there
    drop_let_go, // ... and is let go: `paths`, or `text`, and the end of it
};

struct action_t
{
    action_kind_t kind;
    vector2_t to;
    bool down;
    float64_t seconds;
    const char *paths[DROP_PATHS]; // the selftest's own strings, which outlive the poll that reads them
    uint32_t path_count;
    const char *text;
};

// The selftest's deep folder: six levels, two of them of one name, and the last a name no bar at
// the window's floor can hold.
static const char *const SELFTEST_DEEP = "textures/terrain/alpha/terrain/gamma/a_folder_with_a_rather_long_name_indeed";
static const char *const SELFTEST_DEEP_TWIN = "textures/terrain/alpha/terrain"; // the second of the two

// What stands in the directory the selftest is given, beside the example's marker - each name said
// once, and every path of the selftest's made from that directory and one of them. **None is
// worked out from the root**: the root is whatever `main` made of the name it started from, and a
// name read off it is right only while `main`'s canonical step is there - with that step out the
// selftest has to stand all the same, and fail at the stage that needs it.
static const char *const SELFTEST_PROJECT = "project";   // the project the selftest works on
static const char *const SELFTEST_LINK = "project_link"; // ... its second spelling, a symbolic link to it, which the selftest starts from
static const char *const SELFTEST_OUTSIDE = "outside";   // ... and what is dragged in as if from another application

struct selftest_t
{
    uint32_t checks;
    uint32_t failures;
    uint32_t stage;
    bool finished; // the last stage ran: a run that stopped short did not pass
    vector2_t pointer;
    bool pressed; // the pushed button is down
    action_t actions[ACTION_CAPACITY];
    uint32_t action_count;
    uint32_t action_at;
    float64_t wait_until;  // now() the script stands still until
    float64_t stage_began; // ... and when the stage it is in began: a stage that waits on the app gives up in the end
    uint32_t drags_before; // the app's count of ended drags when a gesture began
    uint64_t carried;      // the asset a stage drags
    float64_t scroll_before;
    bool left_window; // the tile a drag began on was seen to leave the view with the drag still in flight
    // What the drags from another application carry, all of it in the directory the selftest was
    // given: that directory itself, which the project is in; what stands in it outside the project;
    // and the project's own root under a second spelling.
    char home[1024];
    char outside[1024];
    char outside_picture[1100];
    char outside_sound[1100];
    char outside_note[1100];
    char outside_hidden[1100];  // a file whose name is not one a file can have here
    char outside_pack[1100];    // a folder: a file, a folder with a file in it and, where there are symbolic links, two of them
    char outside_loop[1100];    // a path that cannot be asked - a symbolic link to itself - and, where there are none, one that is not there
    char root_alias[1024];      // the root as another application may spell it: through a link
    char alias_materials[1100]; // ... a folder of the project under that spelling
    char alias_picture[1100];   // ... and a picture of it
    char alias_second[1100];    // ... and another
    uint32_t assets_before;     // how many assets the project held before something that may not add one
    uint64_t value_before;      // what a slot held before something that may not change it
    uint32_t errors;            // how many lines the log was told as errors, counted by a sink of the selftest's
    uint32_t errors_before;     // ... and how many before something that says exactly one
};

constexpr float64_t STAGE_TIMEOUT = 30.0; // seconds: five hundred files at the edge scroll's own pace are five or six

static void _check(selftest_t *test, bool ok, const char *what)
{
    test->checks++;
    if (!ok)
    {
        test->failures++;
        log_error("assets selftest: %s", what);
    }
}

// The selftest's log sink: how many errors the log was told. A sink does not log.
static void _count_error(void *user_data, log_level_t level, const char *message)
{
    PYCO_UNUSED(message);
    if (level == log_level_t::error)
    {
        (*(uint32_t *)user_data)++;
    }
}

static SDL_WindowID _window_id(application::window_t window) { return SDL_GetWindowID(application::sdl_window(window)); }

static void _push_motion(application::window_t window, selftest_t *test, vector2_t to, bool held)
{
    SDL_Event event = {};
    event.type = SDL_EVENT_MOUSE_MOTION;
    event.motion.windowID = _window_id(window);
    event.motion.state = held ? SDL_BUTTON_LMASK : 0;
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

static void _push_drop(application::window_t window, SDL_EventType type, vector2_t at, const char *data)
{
    SDL_Event event = {};
    event.type = type;
    event.drop.windowID = _window_id(window);
    event.drop.x = at.x;
    event.drop.y = at.y;
    event.drop.data = data;
    SDL_PushEvent(&event);
}

static void _push_key(application::window_t window, SDL_Scancode scancode, SDL_Keycode key, SDL_Keymod modifier, bool down)
{
    SDL_Event event = {};
    event.type = down ? SDL_EVENT_KEY_DOWN : SDL_EVENT_KEY_UP;
    event.key.windowID = _window_id(window);
    event.key.scancode = scancode;
    event.key.key = key;
    event.key.mod = modifier;
    event.key.down = down;
    SDL_PushEvent(&event);
}

// The copy key going down or coming up, as the platform delivers it: Option on Apple, Control
// elsewhere. SDL_PushEvent queues the key event and does nothing else, where SDL's keyboard layer,
// sending a modifier key from the platform, also sets the modifier flags application's translation
// reads for the events that carry none of their own - a mouse motion - so both halves: the key
// event, and SDL_SetModState, that layer's public door.
static void _push_copy_key(application::window_t window, bool down)
{
#if defined(__APPLE__)
    const SDL_Scancode scancode = SDL_SCANCODE_LALT;
    const SDL_Keycode key = SDLK_LALT;
    const SDL_Keymod modifier = SDL_KMOD_LALT;
#else
    const SDL_Scancode scancode = SDL_SCANCODE_LCTRL;
    const SDL_Keycode key = SDLK_LCTRL;
    const SDL_Keymod modifier = SDL_KMOD_LCTRL;
#endif
    SDL_SetModState(down ? modifier : SDL_KMOD_NONE);
    _push_key(window, scancode, key, down ? modifier : SDL_KMOD_NONE, down);
}

static void _act(selftest_t *test, action_t action)
{
    if (test->action_count < ACTION_CAPACITY)
    {
        test->actions[test->action_count++] = action;
    }
}

static vector2_t _middle(rectangle_t box) { return {box.x + box.width * 0.5f, box.y + box.height * 0.5f}; }
static vector2_t _tile_point(rectangle_t box) { return {box.x + box.width * 0.5f, box.y + box.height * 0.3f}; } // on its picture

// A click, a frame apart at each step.
static void _act_click(selftest_t *test, vector2_t at)
{
    _act(test, {.kind = action_kind_t::move, .to = at});
    _act(test, {.kind = action_kind_t::idle});
    _act(test, {.kind = action_kind_t::press});
    _act(test, {.kind = action_kind_t::release});
    _act(test, {.kind = action_kind_t::idle});
    _act(test, {.kind = action_kind_t::idle});
}

// A press on `from` carried to `to` and held there: past the threshold, half way, and there. What
// ends it - a release, Escape - is the stage's to add.
static void _act_carry(selftest_t *test, vector2_t from, vector2_t to)
{
    _act(test, {.kind = action_kind_t::move, .to = from});
    _act(test, {.kind = action_kind_t::idle});
    _act(test, {.kind = action_kind_t::press});
    _act(test, {.kind = action_kind_t::move, .to = {from.x + 8.0f, from.y + 3.0f}});
    _act(test, {.kind = action_kind_t::move, .to = {(from.x + to.x) * 0.5f, (from.y + to.y) * 0.5f}});
    _act(test, {.kind = action_kind_t::move, .to = {to.x - 2.0f, to.y - 1.0f}});
    _act(test, {.kind = action_kind_t::move, .to = to});
    _act(test, {.kind = action_kind_t::idle});
    _act(test, {.kind = action_kind_t::idle});
}

static void _act_release(selftest_t *test)
{
    _act(test, {.kind = action_kind_t::release});
    _act(test, {.kind = action_kind_t::idle});
    _act(test, {.kind = action_kind_t::idle});
    _act(test, {.kind = action_kind_t::idle}); // the frame that carries the drop out, and the one that shows it
}

// A drag from another application: it comes over the window and moves to `at`, a frame apart at
// each step, and is let go there - what it carries and the end of it in one frame. The frames
// after are the one it is published in, the one it is taken in, the one that carries the command
// out and the one that shows it.
static void _act_drop(selftest_t *test, vector2_t at, const char *const *paths, uint32_t count, const char *text = nullptr)
{
    _act(test, {.kind = action_kind_t::drop_arrive, .to = {at.x - 6.0f, at.y - 4.0f}});
    _act(test, {.kind = action_kind_t::drop_move, .to = {at.x - 2.0f, at.y - 1.0f}});
    _act(test, {.kind = action_kind_t::drop_move, .to = at});
    _act(test, {.kind = action_kind_t::idle});
    action_t let_go = {.kind = action_kind_t::drop_let_go, .to = at};
    for (uint32_t index = 0; index < count && index < DROP_PATHS; index++)
    {
        let_go.paths[let_go.path_count++] = paths[index];
    }
    let_go.text = text;
    _act(test, let_go);
    for (uint32_t frame_index = 0; frame_index < 4; frame_index++)
    {
        _act(test, {.kind = action_kind_t::idle});
    }
}

static const asset_t *_find(app_t *app, const char *relative) { return _asset_at(&app->project, filesystem::path_join(allocator_temporary(), string(app->project.root), string(relative))); }

static const char *_beside(const char *directory, const char *relative) { return filesystem::path_join(allocator_temporary(), string(directory), string(relative)); }

#if !defined(_WIN32)
// **The selftest starts from another spelling of its root**: a symbolic link beside it, which is
// what the root is set to - so that the one line of `main` that makes the root canonical is what
// every stage after it stands on, on every machine and not only where a root happens to be typed
// under a directory that is a link. With that line out the app's paths are the link's, a path
// dragged in from another application is the file system's, and the two are strangers: the
// project's own folder is taken for somebody else's, and a file of its own for a file from
// outside. The link stands beside the project (`SELFTEST_LINK`), inside the directory the selftest
// was given (`home`), which `main` made afresh a moment ago: nothing has that name. `*root` is
// given back and set, from `allocator`.
static bool _selftest_alias(allocator_t *allocator, const char *home, char **root)
{
    char *alias = filesystem::path_join(allocator, string(home), string(SELFTEST_LINK));
    if (symlink(*root, alias) != 0)
    {
        log_error("assets: the selftest could not make the link %s", alias);
        free(allocator, alias);
        return false;
    }
    free(allocator, *root);
    *root = alias;
    return true;
}
#endif

// What the selftest's drags from another application carry: a directory **beside** the project
// (`SELFTEST_OUTSIDE`) - outside the root, which is all "another application's" asks of it - the
// root's second spelling, the symbolic link `main` made and started from (`_selftest_alias`), and
// `home` itself: the directory the selftest was given and made afresh, which the project is in.
// All of it stands in `home`, and nothing of the selftest's lies anywhere else. `home` is as the
// file system names it; the root is not asked for anything here.
static bool _selftest_ground(allocator_t *allocator, const char *home, selftest_t *test)
{
    snprintf(test->home, sizeof(test->home), "%s", home);
    snprintf(test->outside, sizeof(test->outside), "%s/%s", home, SELFTEST_OUTSIDE);
    snprintf(test->outside_picture, sizeof(test->outside_picture), "%s/outside.png", test->outside);
    snprintf(test->outside_sound, sizeof(test->outside_sound), "%s/step.wav", test->outside);
    snprintf(test->outside_note, sizeof(test->outside_note), "%s/note.pdoc", test->outside);
    snprintf(test->outside_hidden, sizeof(test->outside_hidden), "%s/.kept_out_of_sight", test->outside);
    snprintf(test->outside_pack, sizeof(test->outside_pack), "%s/pack", test->outside);
    snprintf(test->outside_loop, sizeof(test->outside_loop), "%s/a_link_to_itself", test->outside);
    bool ok = filesystem::make_directory(_beside(test->outside_pack, "inner"));
    ok = ok && _write_picture(allocator, test->outside_picture, PICTURES[0], 7001u);
    ok = ok && _write_sound(allocator, test->outside_sound, SOUNDS[0]);
    ok = ok && filesystem::write_text(test->outside_note, "material \"outside\"\n    roughness: 0.5\n");
    ok = ok && filesystem::write_text(test->outside_hidden, "a name that begins with a dot");
    ok = ok && _write_sprite(allocator, _beside(test->outside_pack, "one.png"), 1);
    ok = ok && _write_sprite(allocator, _beside(test->outside_pack, "inner/two.png"), 2);
#if defined(_WIN32)
    snprintf(test->root_alias, sizeof(test->root_alias), "%s/%s", home, SELFTEST_PROJECT); // no second spelling to make here: the root is dropped as itself
#else
    // two links in the folder that is dropped: to a folder beside it, and to the folder it stands in - a tree with no end to what follows it
    ok = ok && symlink("inner", _beside(test->outside_pack, "a_link_to_inner")) == 0 && symlink(".", _beside(test->outside_pack, "a_link_to_the_folder_it_stands_in")) == 0;
    // ... and one beside the folder, to itself: there is something of that name, and no end to following it
    ok = ok && symlink("a_link_to_itself", test->outside_loop) == 0;
    snprintf(test->root_alias, sizeof(test->root_alias), "%s/%s", home, SELFTEST_LINK);
    ok = ok && filesystem::is_symbolic_link(test->root_alias);
#endif
    snprintf(test->alias_materials, sizeof(test->alias_materials), "%s/materials", test->root_alias);
    snprintf(test->alias_picture, sizeof(test->alias_picture), "%s/textures/outside.png", test->root_alias);
    snprintf(test->alias_second, sizeof(test->alias_second), "%s/textures/terrain/grass.png", test->root_alias);
    if (!ok)
    {
        log_error("assets: what the selftest drags in from outside the project could not be made in %s: %s", test->outside, error());
    }
    return ok;
}

static bool _on_disk(const app_t &app, const char *relative) { return filesystem::exists(filesystem::path_join(allocator_temporary(), string(app.project.root), string(relative))); }

static bool _list_box(const app_t &app, uint64_t id, rectangle_t *box)
{
    for (uint32_t index = 0; index < app.probe.list_count; index++)
    {
        if (app.probe.list_rows[index] == id && app.probe.list_boxes[index].width > 0.0f)
        {
            *box = app.probe.list_boxes[index];
            return true;
        }
    }
    return false;
}

// **The bar holds what is on it**: every part the last frame showed is inside the strip, and no
// two of them share a point - the home crumb, the "..." where there is one, the levels, the folder
// shown, the search field, the modes and the size. And the folder shown's **name** is inside its
// own crumb: the crumb's box was always held to its room, while the name in it lay across a column
// and kept its whole width - a box in its place and its words run on under the search field. The
// name's element is what says so; rectangles cannot see ink, so a picture is still looked at
// (`--width` at the window's floor, a deep folder).
static bool _bar_holds(const app_t &app, selftest_t *test)
{
    const probe_t &probe = app.probe;
    bool holds = probe.bar.width > 0.0f;
    bool found[5] = {};
    static const char *const wanted[5] = {"home", "shown", "search", "modes", "size"};
    for (uint32_t index = 0; index < probe.bar_count; index++)
    {
        const rectangle_t &part = probe.bar_parts[index];
        bool inside = part.width > 0.0f && part.x >= probe.bar.x - 0.5f && part.x + part.width <= probe.bar.x + probe.bar.width + 0.5f;
        if (!inside)
        {
            log_error("assets selftest: %s is at %.1f..%.1f, outside its bar's %.1f..%.1f", probe.bar_names[index], (float64_t)part.x, (float64_t)(part.x + part.width), (float64_t)probe.bar.x, (float64_t)(probe.bar.x + probe.bar.width));
        }
        holds = holds && inside;
        for (uint32_t other = index + 1; other < probe.bar_count; other++)
        {
            const rectangle_t &beside = probe.bar_parts[other];
            bool apart = part.x + part.width <= beside.x + 0.5f || beside.x + beside.width <= part.x + 0.5f;
            if (!apart)
            {
                log_error("assets selftest: %s (%.1f..%.1f) is over %s (%.1f..%.1f)", probe.bar_names[index], (float64_t)part.x, (float64_t)(part.x + part.width), probe.bar_names[other], (float64_t)beside.x, (float64_t)(beside.x + beside.width));
            }
            holds = holds && apart;
        }
        for (uint32_t name = 0; name < PYCO_COUNT_OF(wanted); name++)
        {
            found[name] = found[name] || strcmp(probe.bar_names[index], wanted[name]) == 0;
        }
    }
    for (uint32_t name = 0; name < PYCO_COUNT_OF(wanted); name++)
    {
        if (!found[name])
        {
            log_error("assets selftest: the bar has no %s on it", wanted[name]);
        }
        holds = holds && found[name];
    }
    if (probe.crumb_shown && probe.shown_crumb.width > 0.0f)
    {
        const rectangle_t &name = probe.shown_name;
        const rectangle_t &crumb = probe.shown_crumb;
        bool within = name.width > 0.0f && name.x >= crumb.x - 0.5f && name.x + name.width <= crumb.x + crumb.width + 0.5f;
        if (!within)
        {
            log_error("assets selftest: the folder shown's name is at %.1f..%.1f, outside its crumb's %.1f..%.1f", (float64_t)name.x, (float64_t)(name.x + name.width), (float64_t)crumb.x, (float64_t)(crumb.x + crumb.width));
        }
        holds = holds && within;
    }
    PYCO_UNUSED(test); // it reports through the log: the stage counts the answer
    return holds;
}

static bool _row_box(const app_t &app, uint64_t id, rectangle_t *box)
{
    for (uint32_t index = 0; index < app.probe.row_count; index++)
    {
        if (app.probe.rows[index] == id && app.probe.row_boxes[index].width > 0.0f)
        {
            *box = app.probe.row_boxes[index];
            return true;
        }
    }
    return false;
}

// The stage that is waiting on the app - a tile to be declared, a folder to be shown - asks again
// next frame, and gives up after STAGE_TIMEOUT.
static bool _waiting(app_t *app, selftest_t *test, bool ready, const char *what)
{
    if (ready)
    {
        return false;
    }
    if (now() - test->stage_began > STAGE_TIMEOUT)
    {
        _check(test, false, what);
        // what the script was looking at when it gave up: the difference between "never scrolled" and "scrolled, and looked for the wrong thing"
        const probe_t &probe = app->probe;
        log_error("assets selftest: stage %u gave up with the view at %.0f, %.0f %.0f x %.0f scrolled %.0f, the watched tiles %s at %.0f, %.0f and %s at %.0f, %.0f, a drag %s", test->stage, (float64_t)probe.view.x,
                  (float64_t)probe.view.y, (float64_t)probe.view.width, (float64_t)probe.view.height, probe.scroll, probe.present[0] ? "shown" : "not shown", (float64_t)probe.watched[0].x, (float64_t)probe.watched[0].y,
                  probe.present[1] ? "shown" : "not shown", (float64_t)probe.watched[1].x, (float64_t)probe.watched[1].y, app->drag_in_flight ? "in flight" : "not in flight");
        test->finished = false;
        test->stage = UINT32_MAX; // nothing after a stage that never became ready means anything
        application::request_quit();
    }
    return true;
}

static void _next(selftest_t *test)
{
    test->stage++;
    test->stage_began = now();
}

// One stage: what the last one's gesture came to, and the next gesture. Called on a frame with
// nothing left to do; a stage that is not ready yet returns and is asked again.
static void _selftest_stage(app_t *app, selftest_t *test)
{
    project_t *project = &app->project;
    const asset_t *textures = _find(app, "textures");
    const asset_t *sounds = _find(app, "sounds");
    const asset_t *materials = _find(app, "materials");
    const asset_t *sprites = _find(app, "sprites");
    rectangle_t row = {};
    switch (test->stage)
    {
    case 0: // the tree's row opens its folder
    {
        if (_waiting(app, test, textures && _row_box(*app, textures->id, &row), "the tree never showed textures"))
        {
            return;
        }
        _act_click(test, _middle(row));
        _next(test);
        break;
    }
    case 1: // a picture dragged onto albedo sets it
    {
        const asset_t *brick = _find(app, "textures/brick.png");
        app->probe.watch[0] = brick ? brick->id : 0;
        if (_waiting(app, test, brick && app->folder == textures->id && app->probe.present[0] && app->probe.fields[FIELD_ALBEDO].width > 0.0f, "textures never showed brick.png"))
        {
            return;
        }
        test->carried = brick->id;
        test->drags_before = app->drags_ended;
        app->field_seen = nullptr;
        _act_carry(test, _tile_point(app->probe.watched[0]), _middle(app->probe.fields[FIELD_ALBEDO]));
        _act_release(test);
        _next(test);
        break;
    }
    case 2: // ... and a sound's folder is opened for the next
    {
        _check(test, app->material.albedo == test->carried, "a picture dragged onto albedo did not set it");
        _check(test, app->field_seen && strcmp(app->field_seen, "Albedo") == 0, "the slot never said a picture was over it");
        _check(test, app->drags_ended == test->drags_before + 1 && app->last_operation == application::DROP_LINK, "the slot did not take the picture as a link");
        _check(test, _on_disk(*app, "textures/brick.png"), "a link moved the file");
        if (_waiting(app, test, sounds && _row_box(*app, sounds->id, &row), "the tree never showed sounds"))
        {
            return;
        }
        _act_click(test, _middle(row));
        _next(test);
        break;
    }
    case 3: // a sound dragged onto albedo is refused and changes nothing
    {
        const asset_t *impact = _find(app, "sounds/impact.wav");
        app->probe.watch[0] = impact ? impact->id : 0;
        if (_waiting(app, test, impact && app->folder == sounds->id && app->probe.present[0], "sounds never showed impact.wav"))
        {
            return;
        }
        test->drags_before = app->drags_ended;
        app->field_seen = nullptr;
        _act_carry(test, _tile_point(app->probe.watched[0]), _middle(app->probe.fields[FIELD_ALBEDO]));
        _act_release(test);
        _next(test);
        break;
    }
    case 4: // ... and the same sound is taken by the slot that holds sounds
    {
        _check(test, app->material.albedo == test->carried, "a sound dragged onto albedo changed it");
        _check(test, !app->field_seen, "a picture's slot said it would take a sound");
        _check(test, app->drags_ended == test->drags_before + 1 && app->last_operation == 0, "a sound let go on a picture's slot was taken by something");
        test->drags_before = app->drags_ended;
        _act_carry(test, _tile_point(app->probe.watched[0]), _middle(app->probe.fields[FIELD_SOUND]));
        _act_release(test);
        _next(test);
        break;
    }
    case 5:
    {
        const asset_t *impact = _find(app, "sounds/impact.wav");
        _check(test, impact && app->material.sound == impact->id, "a sound dragged onto the sound's slot did not set it");
        if (_waiting(app, test, _row_box(*app, textures->id, &row), "the tree lost textures"))
        {
            return;
        }
        _act_click(test, _middle(row));
        _next(test);
        break;
    }
    case 6: // a picture dragged onto a folder in the tree moves the file on disk
    {
        const asset_t *brick = _find(app, "textures/brick.png");
        app->probe.watch[0] = brick ? brick->id : 0;
        if (_waiting(app, test, brick && app->folder == textures->id && app->probe.present[0] && _row_box(*app, materials->id, &row), "textures never showed brick.png again"))
        {
            return;
        }
        test->drags_before = app->drags_ended;
        _act_carry(test, _tile_point(app->probe.watched[0]), _middle(row));
        _act_release(test);
        _next(test);
        break;
    }
    case 7: // ... and with the copy key, copies one
    {
        _check(test, _on_disk(*app, "materials/brick.png") && !_on_disk(*app, "textures/brick.png"), "a picture dragged onto a folder of the tree was not moved on disk");
        _check(test, app->last_operation == application::DROP_MOVE, "a folder did not take the picture as a move");
        const asset_t *moved = _find(app, "materials/brick.png");
        _check(test, moved && moved->id == test->carried && app->material.albedo == test->carried, "the moved picture is not the asset the slot refers to");
        const asset_t *moss = _find(app, "textures/moss.png");
        app->probe.watch[0] = moss ? moss->id : 0;
        if (_waiting(app, test, moss && app->probe.present[0] && _row_box(*app, sounds->id, &row), "textures never showed moss.png"))
        {
            return;
        }
        test->drags_before = app->drags_ended;
        _act(test, {.kind = action_kind_t::copy_key, .down = true});
        _act_carry(test, _tile_point(app->probe.watched[0]), _middle(row));
        _act_release(test);
        _act(test, {.kind = action_kind_t::copy_key, .down = false});
        _act(test, {.kind = action_kind_t::idle});
        _next(test);
        break;
    }
    case 8: // Escape mid-drag changes nothing and ends the drag
    {
        _check(test, _on_disk(*app, "sounds/moss.png") && _on_disk(*app, "textures/moss.png"), "a picture dragged onto a folder under the copy key was not copied");
        _check(test, app->drags_ended == test->drags_before + 1 && app->last_operation == application::DROP_COPY, "the folder did not take it as a copy");
        const asset_t *slate = _find(app, "textures/slate.png");
        app->probe.watch[0] = slate ? slate->id : 0;
        if (_waiting(app, test, slate && app->probe.present[0] && _row_box(*app, sounds->id, &row), "textures never showed slate.png"))
        {
            return;
        }
        test->drags_before = app->drags_ended;
        _act_carry(test, _tile_point(app->probe.watched[0]), _middle(row));
        _act(test, {.kind = action_kind_t::escape});
        _act(test, {.kind = action_kind_t::idle});
        _act(test, {.kind = action_kind_t::idle});
        _next(test);
        break;
    }
    case 9: // ... with the button still down: the drag is over all the same
    {
        _check(test, !app->drag_in_flight && app->drags_ended == test->drags_before + 1 && app->last_operation == 0, "Escape did not end the drag");
        _act_release(test);
        _next(test);
        break;
    }
    case 10: // a drag held over a shut folder opens it
    {
        _check(test, _on_disk(*app, "textures/slate.png") && !_on_disk(*app, "sounds/slate.png"), "a drag ended by Escape moved its file");
        _check(test, app->drags_ended == test->drags_before + 1, "the release after Escape was a second drop");
        const asset_t *slate = _find(app, "textures/slate.png");
        if (_waiting(app, test, slate && app->probe.present[0] && _row_box(*app, textures->id, &row), "textures never showed slate.png again"))
        {
            return;
        }
        _check(test, !ui::tree_expanded(app->tree, textures->id), "textures was open before anything was held over it");
        _act_carry(test, _tile_point(app->probe.watched[0]), _middle(row));
        _act(test, {.kind = action_kind_t::wait, .seconds = (float64_t)ui::DRAG_SPRING_DELAY + 0.4});
        _act(test, {.kind = action_kind_t::idle});
        _act(test, {.kind = action_kind_t::idle});
        _next(test);
        break;
    }
    case 11:
    {
        _check(test, ui::tree_expanded(app->tree, textures->id), "a drag held over a shut folder did not open it");
        _check(test, app->drag_in_flight, "the drag that opened the folder is no longer in flight");
        _act(test, {.kind = action_kind_t::escape});
        _act(test, {.kind = action_kind_t::idle});
        _act_release(test);
        _next(test);
        break;
    }
    case 12: // the folder of five hundred
    {
        if (_waiting(app, test, sprites && _row_box(*app, sprites->id, &row), "the tree never showed sprites"))
        {
            return;
        }
        _act_click(test, _middle(row));
        _next(test);
        break;
    }
    case 13: // a drag pushed against the bottom of it scrolls it
    {
        const asset_t *first = _find(app, "sprites/orb_000.png");
        const asset_t *used = _find(app, "sprites/used");
        app->probe.watch[0] = first ? first->id : 0;
        app->probe.watch[1] = used ? used->id : 0;
        if (_waiting(app, test, first && used && app->folder == sprites->id && app->probe.present[0], "sprites never showed its first file"))
        {
            return;
        }
        _check(test, !app->probe.present[1], "the folder at the end of five hundred files was on screen before anything scrolled");
        test->carried = first->id;
        test->drags_before = app->drags_ended;
        test->scroll_before = app->probe.scroll;
        test->left_window = false;
        // to the view's bottom edge, inside the few points that count as being at it, and held there
        _act_carry(test, _tile_point(app->probe.watched[0]), {app->probe.view.x + app->probe.view.width * 0.5f, app->probe.view.y + app->probe.view.height - 3.0f});
        _next(test);
        break;
    }
    case 14: // ... until the tile it began on has left the window, with the drag still in flight
    {
        test->left_window = test->left_window || (!app->probe.present[0] && app->drag_in_flight && app->probe.scroll > test->scroll_before);
        // ... and on, to the folder at the very end
        // ... far enough into the window that the pointer can leave the edge's band to reach its picture
        bool reached = app->probe.present[1] && _tile_point(app->probe.watched[1]).y < app->probe.view.y + app->probe.view.height - 2.0f * (float32_t)ui::DRAG_SCROLL_BAND;
        if (_waiting(app, test, test->left_window && reached, "the edge scroll never brought the far folder into the window"))
        {
            return;
        }
        _check(test, app->drag_in_flight, "the drag ended when the tile it began on scrolled away");
        _act(test, {.kind = action_kind_t::move, .to = {app->probe.view.x + app->probe.view.width * 0.5f, app->probe.view.y + app->probe.view.height * 0.5f}}); // off the edge: the view stands still
        _act(test, {.kind = action_kind_t::idle});
        _act(test, {.kind = action_kind_t::idle});
        _next(test);
        break;
    }
    case 15: // ... and is then dropped on that folder's tile, far down
    {
        if (_waiting(app, test, app->probe.present[1], "the far folder left the window again"))
        {
            return;
        }
        vector2_t at = _tile_point(app->probe.watched[1]);
        _act(test, {.kind = action_kind_t::move, .to = {at.x - 3.0f, at.y - 2.0f}});
        _act(test, {.kind = action_kind_t::move, .to = at});
        _act(test, {.kind = action_kind_t::idle});
        _act_release(test);
        _next(test);
        break;
    }
    case 16: // the name field takes no file
    {
        _check(test, _on_disk(*app, "sprites/used/orb_000.png") && !_on_disk(*app, "sprites/orb_000.png"), "a file carried down five hundred and let go on a folder's tile was not moved into it");
        _check(test, app->drags_ended == test->drags_before + 1 && app->last_operation == application::DROP_MOVE, "the folder's tile did not take it as a move");
        const asset_t *second = _find(app, "sprites/orb_001.png");
        _check(test, second && !ui::tile_view_selected(app->tiles, test->carried), "the moved file is still selected in the folder it left");
        if (_waiting(app, test, materials && _row_box(*app, materials->id, &row), "the tree lost materials"))
        {
            return;
        }
        _act_click(test, _middle(row));
        _next(test);
        break;
    }
    case 17:
    {
        const asset_t *wall = _find(app, "materials/brick_wall.pdoc");
        app->probe.watch[0] = wall ? wall->id : 0;
        if (_waiting(app, test, wall && app->folder == materials->id && app->probe.present[0] && app->probe.fields[FIELD_NAME].width > 0.0f, "materials never showed brick_wall.pdoc"))
        {
            return;
        }
        test->carried = wall->id;
        test->drags_before = app->drags_ended;
        _act_carry(test, _tile_point(app->probe.watched[0]), _middle(app->probe.fields[FIELD_NAME]));
        _act_release(test);
        _next(test);
        break;
    }
    case 18: // ... and the path field takes that same file, as a path
    {
        _check(test, strcmp(app->material.name, "Brick wall") == 0, "a file dragged onto the name changed it");
        _check(test, app->drags_ended == test->drags_before + 1 && app->last_operation == 0, "a file let go on a text field was taken by something");
        if (_waiting(app, test, app->probe.present[0] && app->probe.fields[FIELD_EXPORT].width > 0.0f, "materials lost brick_wall.pdoc"))
        {
            return;
        }
        test->drags_before = app->drags_ended;
        _act_carry(test, _tile_point(app->probe.watched[0]), _middle(app->probe.fields[FIELD_EXPORT]));
        _act_release(test);
        _next(test);
        break;
    }
    case 19:
    {
        const asset_t *wall = _asset(*project, test->carried);
        _check(test, wall && strcmp(app->material.export_path, wall->path) == 0, "a .pdoc file dragged onto the export path did not set it");
        _check(test, _on_disk(*app, "materials/brick_wall.pdoc"), "the path field took the file away");
        if (_waiting(app, test, _row_box(*app, textures->id, &row), "the tree lost textures"))
        {
            return;
        }
        _act_click(test, _middle(row));
        _next(test);
        break;
    }
    case 20: // the same folder as a list: the table's rows drag through the same provider
    {
        if (_waiting(app, test, app->folder == textures->id, "textures was never shown again"))
        {
            return;
        }
        app->mode = MODE_LIST; // the switch is the toolbar's; what is proved here is the drag from a row
        app->lists_stale = true;
        _act(test, {.kind = action_kind_t::idle});
        _act(test, {.kind = action_kind_t::idle});
        _act(test, {.kind = action_kind_t::idle});
        _next(test);
        break;
    }
    case 21: // a row dragged onto a folder's row moves the file
    {
        const asset_t *tiles = _find(app, "textures/tiles.png");
        const asset_t *terrain = _find(app, "textures/terrain");
        rectangle_t from = {};
        if (_waiting(app, test, tiles && terrain && _list_box(*app, tiles->id, &from) && _list_box(*app, terrain->id, &row), "the list never showed tiles.png and terrain"))
        {
            return;
        }
        test->drags_before = app->drags_ended;
        _act_carry(test, _middle(from), _middle(row));
        _act_release(test);
        _next(test);
        break;
    }
    case 22: // a folder dragged from the tree onto another folder of the tree takes everything in it along
    {
        _check(test, _on_disk(*app, "textures/terrain/tiles.png") && !_on_disk(*app, "textures/tiles.png"), "a row dragged onto a folder's row was not moved into it");
        _check(test, app->drags_ended == test->drags_before + 1 && app->last_operation == application::DROP_MOVE, "the folder's row did not take it as a move");
        app->mode = MODE_TILES;
        app->lists_stale = true;
        rectangle_t from = {};
        if (_waiting(app, test, sounds && materials && _row_box(*app, sounds->id, &from) && _row_box(*app, materials->id, &row), "the tree lost sounds or materials"))
        {
            return;
        }
        test->carried = sounds->id;
        test->drags_before = app->drags_ended;
        _act_carry(test, _middle(from), _middle(row));
        _act_release(test);
        _next(test);
        break;
    }
    case 23: // ... and what the material refers to inside it is still the same thing
    {
        const asset_t *moved = _find(app, "materials/sounds");
        const asset_t *impact = _find(app, "materials/sounds/impact.wav");
        _check(test, _on_disk(*app, "materials/sounds/impact.wav") && !_on_disk(*app, "sounds"), "a folder dragged onto a folder of the tree was not moved with what is in it");
        _check(test, moved && moved->id == test->carried && impact && impact->id == app->material.sound, "the moved folder and the sound in it are not the assets they were");
        // The rest is the app's own doors, which no gesture here reaches: a rename, the names it
        // refuses, a folder into itself, a folder made. Each is asked the way the views ask it.
        const asset_t *brick = _asset(*project, app->material.albedo);
        command_t rename = {.kind = command_kind_t::rename, .target = brick ? brick->id : 0};
        snprintf(rename.text, sizeof(rename.text), "brick_red.png");
        _queue(app, rename);
        _queue(app, {.kind = command_kind_t::new_folder, .target = materials->id});
        _queue(app, {.kind = command_kind_t::new_folder, .target = materials->id});
        _act(test, {.kind = action_kind_t::idle});
        _act(test, {.kind = action_kind_t::idle});
        _next(test);
        break;
    }
    case 24:
    {
        const asset_t *brick = _asset(*project, app->material.albedo);
        _check(test, brick && strcmp(brick->name, "brick_red.png") == 0 && _on_disk(*app, "materials/brick_red.png") && !_on_disk(*app, "materials/brick.png"), "a rename did not rename the file and keep the asset");
        _check(test, _on_disk(*app, "materials/New folder") && _on_disk(*app, "materials/New folder 2"), "two new folders were not made under two names");
        // names that would leave the folder, and a folder put into its own child: refused, nothing moved
        command_t escape = {.kind = command_kind_t::rename, .target = brick ? brick->id : 0};
        snprintf(escape.text, sizeof(escape.text), "../escaped.png");
        _queue(app, escape);
        command_t hidden = {.kind = command_kind_t::rename, .target = brick ? brick->id : 0};
        snprintf(hidden.text, sizeof(hidden.text), ".hidden");
        _queue(app, hidden);
        const asset_t *terrain = _find(app, "textures/terrain");
        for (uint32_t as_copy = 0; as_copy < 2; as_copy++) // a move the OS would refuse too; a copy it would not, and would never finish
        {
            command_t inward = {.kind = command_kind_t::transfer, .target = terrain ? terrain->id : 0, .copy = as_copy == 1, .count = 1};
            inward.ids = allocate_array<uint64_t>(app->allocator, 1);
            inward.ids[0] = textures->id;
            _queue(app, inward);
        }
        _act(test, {.kind = action_kind_t::idle});
        _act(test, {.kind = action_kind_t::idle});
        _next(test);
        break;
    }
    case 25:
    {
        const asset_t *brick = _asset(*project, app->material.albedo);
        _check(test, brick && strcmp(brick->name, "brick_red.png") == 0 && _on_disk(*app, "materials/brick_red.png") && !_on_disk(*app, "escaped.png") && !_on_disk(*app, "materials/.hidden"), "a name that is no name here was taken");
        _check(test, _on_disk(*app, "textures/terrain/grass.png") && !_on_disk(*app, "textures/terrain/textures"), "a folder was put into its own child");
        // a click on a slot's name asks where the thing is: its folder is shown, with it selected
        _check(test, brick && app->folder != brick->parent, "the folder the slot's picture is in was already the one shown");
        _act_click(test, _middle(app->probe.fields[FIELD_ALBEDO]));
        _act(test, {.kind = action_kind_t::idle});
        _next(test);
        break;
    }
    case 26:
    {
        const asset_t *brick = _asset(*project, app->material.albedo);
        _check(test, brick && app->folder == brick->parent && ui::tile_view_selected(app->tiles, brick->id), "a click on a slot's name did not show where the thing is");
        // every picture this run drew came off a worker: decoded and scaled there, handed to the main thread, and made a surface here
        _check(test, app->thumbnails_decoded > 0 && app->thumbnails_in_flight <= THUMBNAIL_IN_FLIGHT, "no thumbnail ever came back from the workers");
        // The bar. A path six folders deep, made in the project, and the window at the least it may be:
        // the two things that take room from it at once. The path ends in a name the bar cannot hold
        // there, which is what cuts it, and has two levels of one name, which a menu of them must
        // still tell apart.
        bool made = filesystem::make_directory(filesystem::path_join(allocator_temporary(), string(project->root), string(SELFTEST_DEEP)));
        _check(test, made, "the deep folder could not be made");
        _scan(project);
        app->lists_stale = true;
        application::set_size(app->window, WINDOW_FLOOR, 600);
        _act(test, {.kind = action_kind_t::idle});
        _act(test, {.kind = action_kind_t::idle});
        _next(test);
        break;
    }
    case 27:
    {
        const asset_t *deep = _find(app, SELFTEST_DEEP);
        _check(test, deep != nullptr, "the deep folder is not in the project");
        _go(app, deep ? deep->id : app->project.root_id);
        for (uint32_t frame_index = 0; frame_index < 4; frame_index++) // the folder shown, the bar solved, what it folded read back, and the frame that then declares the "..."
        {
            _act(test, {.kind = action_kind_t::idle});
        }
        _next(test);
        break;
    }
    case 28: // six deep at the window's floor: nothing on the bar is over anything else, and the folder shown is on it
    {
        const asset_t *deep = _find(app, SELFTEST_DEEP);
        int32_t width = 0;
        int32_t height = 0;
        application::window_size(app->window, &width, &height);
        if (_waiting(app, test, deep && app->folder == deep->id && width == WINDOW_FLOOR && app->probe.crumbs_folded && app->probe.folded.width > 0.0f, "the bar never folded its path at the window's floor"))
        {
            return;
        }
        _check(test, _bar_holds(*app, test), "at the window's floor and six folders deep, something on the bar is over something else or outside it");
        _check(test, app->probe.crumb_shown, "the folder being shown was folded off its own bar");
        // its name does not fit there: the crumb is held to its floor, and the name in it is cut to the crumb
        _check(test, app->probe.shown_crumb.width > 0.0f && app->probe.shown_crumb.width <= CRUMB_NAME_FLOOR + 0.5f && app->probe.shown_name.width > 0.0f && app->probe.shown_name.width <= CRUMB_NAME_FLOOR - 2.0f * CRUMB_NAME_PADDING + 0.5f,
               "at the window's floor the folder shown's name was not cut to its crumb's floor");
        _act_click(test, _middle(app->probe.folded));
        _next(test);
        break;
    }
    case 29: // what was folded is behind the "...": its menu goes there - to the second of two levels of one name, by its own row
    {
        const asset_t *terrain = _find(app, "textures/terrain");
        const asset_t *twin = _find(app, SELFTEST_DEEP_TWIN);
        rectangle_t first_row = {};
        rectangle_t second_row = {};
        for (uint32_t index = 0; terrain && twin && index < app->probe.folded_count; index++)
        {
            first_row = app->probe.folded_rows[index] == terrain->id ? app->probe.folded_boxes[index] : first_row;
            second_row = app->probe.folded_rows[index] == twin->id ? app->probe.folded_boxes[index] : second_row;
        }
        if (_waiting(app, test, first_row.width > 0.0f && second_row.width > 0.0f, "the menu behind the \"...\" crumb never showed the folded levels"))
        {
            return;
        }
        _check(test, terrain && twin && strcmp(terrain->name, twin->name) == 0 && second_row.y >= first_row.y + first_row.height - 0.5f, "two folded levels of one name are not two rows of the menu, one under the other");
        _act_click(test, _middle(second_row));
        _next(test);
        break;
    }
    case 30: // ... and the same path at the window the example opens at
    {
        const asset_t *twin = _find(app, SELFTEST_DEEP_TWIN);
        const asset_t *deep = _find(app, SELFTEST_DEEP);
        _check(test, twin && app->folder == twin->id, "a press on the second of two folded rows of one name did not go to the deeper folder");
        application::set_size(app->window, 1280, 800);
        _go(app, deep ? deep->id : app->project.root_id);
        for (uint32_t frame_index = 0; frame_index < 4; frame_index++)
        {
            _act(test, {.kind = action_kind_t::idle});
        }
        _next(test);
        break;
    }
    case 31:
    {
        const asset_t *deep = _find(app, SELFTEST_DEEP);
        int32_t width = 0;
        int32_t height = 0;
        application::window_size(app->window, &width, &height);
        if (_waiting(app, test, deep && app->folder == deep->id && width == 1280 && app->probe.bar.width > BROWSER_FLOOR, "the window never went back to the size it opens at"))
        {
            return;
        }
        _check(test, _bar_holds(*app, test), "at the default window and six folders deep, something on the bar is over something else or outside it");
        _check(test, app->probe.crumb_shown, "the folder being shown is not on the bar at the default window");
        // From here on, drags from another application: SDL's drop events, and files that stand
        // outside the project.
        _go(app, materials ? materials->id : project->root_id);
        for (uint32_t frame_index = 0; frame_index < 3; frame_index++)
        {
            _act(test, {.kind = action_kind_t::idle});
        }
        _next(test);
        break;
    }
    case 32: // a file from another application, let go on a folder of the tree
    {
        if (_waiting(app, test, materials && textures && app->folder == materials->id && app->probe.view.width > 0.0f && _row_box(*app, textures->id, &row), "the tree lost textures, or materials was never shown"))
        {
            return;
        }
        test->drags_before = app->drags_ended;
        const char *const paths[] = {test->outside_picture};
        _act_drop(test, _middle(row), paths, 1);
        _next(test);
        break;
    }
    case 33: // ... is copied into it and is still where it was. And a folder, let go on the ground of the folder shown
    {
        const asset_t *imported = _find(app, "textures/outside.png");
        _check(test, _on_disk(*app, "textures/outside.png") && filesystem::exists(test->outside_picture), "a file from another application let go on a folder of the tree was not copied into it, or was taken from where it stood");
        _check(test, app->drags_ended == test->drags_before + 1 && app->last_operation == application::DROP_COPY, "the folder did not take a file from another application as a copy");
        _check(test, imported && imported->kind == asset_kind_t::picture && strstr(app->message, "Imported 1 into textures") != nullptr, "the imported file is not an asset of the project, or the import was not said");
        test->drags_before = app->drags_ended;
        const char *const paths[] = {test->outside_pack};
        _act_drop(test, {app->probe.view.x + app->probe.view.width * 0.5f, app->probe.view.y + app->probe.view.height - 24.0f}, paths, 1);
        _next(test);
        break;
    }
    case 34: // ... is copied whole: what is in it, a link in it as a link
    {
        _check(test, _on_disk(*app, "materials/pack/one.png") && _on_disk(*app, "materials/pack/inner/two.png") && filesystem::exists(_beside(test->outside_pack, "inner/two.png")), "a folder from another application let go in the folder shown was not copied whole");
        _check(test, app->drags_ended == test->drags_before + 1 && app->last_operation == application::DROP_COPY, "the folder shown did not take a folder from another application as a copy");
#if !defined(_WIN32)
        _check(test, filesystem::is_symbolic_link(_beside(project->root, "materials/pack/a_link_to_inner")) && filesystem::is_symbolic_link(_beside(project->root, "materials/pack/a_link_to_the_folder_it_stands_in")),
               "a symbolic link inside a dropped folder was not copied as a link");
        _check(test, !_find(app, "materials/pack/a_link_to_inner") && !_find(app, "materials/pack/a_link_to_the_folder_it_stands_in") && strstr(app->message, "Imported 1 into") != nullptr,
               "a symbolic link copied inside a dropped folder was shown as an asset, or the import was not said");
#endif
        const asset_t *made = _find(app, "materials/New folder");
        app->probe.watch[0] = made ? made->id : 0;
        _act(test, {.kind = action_kind_t::idle});
        _act(test, {.kind = action_kind_t::idle});
        _next(test);
        break;
    }
    case 35: // two things at once, on a folder's tile
    {
        if (_waiting(app, test, app->probe.watch[0] && app->probe.present[0], "materials never showed the folder made in it"))
        {
            return;
        }
        test->drags_before = app->drags_ended;
        const char *const paths[] = {test->outside_pack, test->outside_sound};
        _act_drop(test, _tile_point(app->probe.watched[0]), paths, 2);
        _next(test);
        break;
    }
    case 36: // what may not go in - a name that is none here, a directory the project is in, the project's own folder under its other spelling, a folder of it into its own inside - with one thing beside them that may
    {
        if (_waiting(app, test, app->probe.present[0], "materials lost the folder made in it"))
        {
            return;
        }
        _check(test, _on_disk(*app, "materials/New folder/pack/inner/two.png") && _on_disk(*app, "materials/New folder/step.wav"), "two things from another application let go on a folder's tile were not both copied into it");
        _check(test, app->drags_ended == test->drags_before + 1 && app->last_operation == application::DROP_COPY && strstr(app->message, "Imported 2 into New folder") != nullptr, "the folder's tile did not take the two as one copy");
        test->drags_before = app->drags_ended;
        test->assets_before = project->assets.length;
        const char *const paths[] = {test->outside_hidden, test->home, test->root_alias, test->alias_materials, test->outside_note};
        _act_drop(test, _tile_point(app->probe.watched[0]), paths, 5);
        _next(test);
        break;
    }
    case 37: // a file of the project's own, by the path another application hands over, is to a slot the asset it is
    {
        // what a copy of each would have been called: the directory the project is in by its own name, and the project's
        // folder by the spelling it was dropped under and by the file system's own - the selftest's two names for it
        const char *under_home = _beside("materials/New folder", filesystem::path_file_name(string(test->home)).data);
        const char *under_link = _beside("materials/New folder", SELFTEST_LINK);
        const char *under_project = _beside("materials/New folder", SELFTEST_PROJECT);
        _check(test, _on_disk(*app, "materials/New folder/note.pdoc"), "the file let go beside four refusals was not imported");
        _check(test, !_on_disk(*app, under_home) && !_on_disk(*app, under_link) && !_on_disk(*app, under_project) && !_on_disk(*app, "materials/New folder/materials"),
               "a directory the project is in, the project's own folder, or a folder of it, was copied into its own inside");
        _check(test, !_on_disk(*app, "materials/New folder/.kept_out_of_sight"), "a file whose name is none a file can have here was imported under it");
        _check(test, strstr(app->message, "Imported 1 into New folder; 4 refused: a folder does not go into itself") != nullptr, "the import did not say what it refused, and why");
        _check(test, project->assets.length == test->assets_before + 1, "an import that refused four things and took one added some other number of assets");
        test->drags_before = app->drags_ended;
        test->assets_before = project->assets.length;
        const char *const paths[] = {test->alias_picture};
        _act_drop(test, _middle(app->probe.fields[FIELD_NORMAL]), paths, 1);
        _next(test);
        break;
    }
    case 38: // ... and a file from outside the project is nothing to one. Asked second: what the drag before was to the project says nothing of this one's file
    {
        _scan(project); // whatever a slot wrote, were it to copy or move: the count below is of the disk
        app->lists_stale = true;
        const asset_t *own = _find(app, "textures/outside.png");
        _check(test, own && app->material.normal == own->id && app->drags_ended == test->drags_before + 1 && app->last_operation == application::DROP_LINK,
               "a file of the project's own dragged in from another application was not taken by a slot as the asset it is");
        _check(test, project->assets.length == test->assets_before && _on_disk(*app, "textures/outside.png"), "a slot that took a file of the project's own copied or moved it");
        test->drags_before = app->drags_ended;
        test->value_before = app->material.albedo;
        const char *const paths[] = {test->outside_picture};
        _act_drop(test, _middle(app->probe.fields[FIELD_ALBEDO]), paths, 1);
        _next(test);
        break;
    }
    case 39: // ... nor are two at once, each of them the project's own - the first the very asset the slot beside this one just took: a slot holds one thing
    {
        _scan(project); // whatever a slot wrote, were it to import: the count below is of the disk
        app->lists_stale = true;
        _check(test, app->material.albedo == test->value_before && app->drags_ended == test->drags_before + 1 && app->last_operation == 0, "a file from outside the project let go on a slot was taken by it");
        _check(test, project->assets.length == test->assets_before, "a file held over a slot and let go was imported");
        test->drags_before = app->drags_ended;
        test->value_before = app->material.albedo; // read again before each of these drops: each is asked for itself, whatever the one before came to
        const char *const paths[] = {test->alias_picture, test->alias_second};
        _act_drop(test, _middle(app->probe.fields[FIELD_ALBEDO]), paths, 2);
        _next(test);
        break;
    }
    case 40: // ... nor is a path that cannot be asked, which is asked once: by the frame that first sees the drag, and by no slot
    {
        _check(test, app->material.albedo == test->value_before && app->drags_ended == test->drags_before + 1 && app->last_operation == 0, "two files of the project's own let go on a slot at once were taken as one of them");
        test->drags_before = app->drags_ended;
        test->value_before = app->material.albedo;
        test->errors_before = test->errors; // after this stage's own check: a check that fails says an error of its own
        const char *const paths[] = {test->outside_loop};
        _act_drop(test, _middle(app->probe.fields[FIELD_ALBEDO]), paths, 1);
        _next(test);
        break;
    }
    case 41: // the export path takes a file from another application as a path
    {
#if !defined(_WIN32)
        // three slots were asked about it, in the frame it was published in: one line, the frame's
        // own - read before any check of this stage, whose failing would be a line as well
        _check(test, test->errors == test->errors_before + 1, "a dragged path that could not be asked was not said to the log exactly once: a slot asked the disk for itself, or nothing asked");
#endif
        _check(test, app->material.albedo == test->value_before && app->drags_ended == test->drags_before + 1 && app->last_operation == 0, "a path that could not be asked, let go on a slot, was taken by it");
        test->drags_before = app->drags_ended;
        const char *const paths[] = {test->outside_note};
        _act_drop(test, _middle(app->probe.fields[FIELD_EXPORT]), paths, 1);
        _next(test);
        break;
    }
    case 42: // ... and the name takes text from one, where it is let go
    {
        _check(test, strcmp(app->material.export_path, test->outside_note) == 0 && app->drags_ended == test->drags_before + 1 && app->last_operation != 0, "a file from another application let go on the export path did not set it");
        test->drags_before = app->drags_ended;
        const rectangle_t &name = app->probe.fields[FIELD_NAME];
        _act_drop(test, {name.x + name.width - 14.0f, name.y + name.height * 0.5f}, nullptr, 0, "Granite"); // past the end of what it holds
        _next(test);
        break;
    }
    case 43: // ... and no file
    {
        _check(test, strcmp(app->material.name, "Brick wallGranite") == 0 && app->drags_ended == test->drags_before + 1 && app->last_operation != 0, "text from another application let go on the name was not put into it where it was let go");
        test->drags_before = app->drags_ended;
        const char *const paths[] = {test->outside_picture};
        _act_drop(test, _middle(app->probe.fields[FIELD_NAME]), paths, 1);
        _next(test);
        break;
    }
    case 44: // the two things under every copy here, asked of pyco base's door
    {
        _check(test, strcmp(app->material.name, "Brick wallGranite") == 0 && app->drags_ended == test->drags_before + 1 && app->last_operation == 0, "a file from another application let go on a text field was taken by something");
        // **A folder into its own inside is refused**, by the folders' identities and before anything is
        // made - and were a spelling to slip past that, the copy is of a snapshot, one finite copy.
        filesystem::transfer_answer_t *answer = allocate_struct<filesystem::transfer_answer_t>(allocator_temporary());
        bool copied = answer && filesystem::copy(_beside(project->root, "textures"), _beside(project->root, "textures/terrain/within"), answer);
        _check(test, answer && !copied && answer->cause == filesystem::transfer_cause_t::inside_itself && !_on_disk(*app, "textures/terrain/within"), "a folder was copied into its own inside");
#if !defined(_WIN32)
        // **The project is what is under the root.** A symbolic link in it is on disk and is no
        // folder of it: nothing can be moved through it to wherever it leads.
        const char *way_out = _beside(project->root, "textures/a_way_out");
        bool linked = symlink(test->outside, way_out) == 0;
        _scan(project);
        _check(test, linked && filesystem::exists(_beside(way_out, "outside.png")) && !_find(app, "textures/a_way_out") && !_find(app, "textures/a_way_out/outside.png"), "a symbolic link in the project was shown as a folder of it");
        filesystem::remove(way_out);
        // **Nor is what is neither a file nor a folder** - a pipe, here, named like a picture. It
        // is no asset; and a copy of a folder that holds one is refused by pyco base's door from its
        // listing, before anything is made or opened: a copy that opened it would wait on
        // the pipe for ever, which is a hang and no answer. Made, asked and removed inside this one
        // call, so no frame is ever declared with it there.
        const char *pipe_path = _beside(project->root, "textures/a_pipe.png");
        bool piped = mkfifo(pipe_path, 0600) == 0;
        _scan(project);
        _check(test, piped && !_find(app, "textures/a_pipe.png"), "a pipe in the project was shown as an asset of it");
        bool refused = answer && !filesystem::copy(_beside(project->root, "textures"), _beside(project->root, "never_made"), answer) && answer->cause == filesystem::transfer_cause_t::special;
        _check(test, piped && refused && !_on_disk(*app, "never_made"), "a folder holding a pipe was copied, or something of it was made");
        filesystem::remove(pipe_path);
#endif
        _scan(project);
        app->lists_stale = true;
        test->finished = true;
        application::request_quit();
        _next(test);
        break;
    }
    default:
        break;
    }
}

static void _selftest_step(app_t *app, selftest_t *test)
{
    if (application::frame_index() < 4)
    {
        test->stage_began = now();
        return; // the window's first frames: nothing has been laid out to aim at
    }
    if (now() < test->wait_until)
    {
        return;
    }
    if (test->action_at < test->action_count)
    {
        const action_t &action = test->actions[test->action_at++];
        switch (action.kind)
        {
        case action_kind_t::move:
            _push_motion(app->window, test, action.to, test->pressed); // a motion says which buttons are down, and SDL's own idea of that is not what was pushed at a hidden window
            break;
        case action_kind_t::press:
            _push_button(app->window, *test, true);
            test->pressed = true;
            break;
        case action_kind_t::release:
            _push_button(app->window, *test, false);
            test->pressed = false;
            break;
        case action_kind_t::escape:
            _push_key(app->window, SDL_SCANCODE_ESCAPE, SDLK_ESCAPE, SDL_GetModState(), true);
            _push_key(app->window, SDL_SCANCODE_ESCAPE, SDLK_ESCAPE, SDL_GetModState(), false);
            break;
        case action_kind_t::copy_key:
            _push_copy_key(app->window, action.down);
            break;
        case action_kind_t::wait:
            test->wait_until = now() + action.seconds;
            break;
        case action_kind_t::drop_arrive:
            _push_drop(app->window, SDL_EVENT_DROP_BEGIN, action.to, nullptr);
            _push_drop(app->window, SDL_EVENT_DROP_POSITION, action.to, nullptr); // the two come together: a drag is known of by its first position
            break;
        case action_kind_t::drop_move:
            _push_drop(app->window, SDL_EVENT_DROP_POSITION, action.to, nullptr);
            break;
        case action_kind_t::drop_let_go:
            for (uint32_t index = 0; index < action.path_count; index++)
            {
                _push_drop(app->window, SDL_EVENT_DROP_FILE, action.to, action.paths[index]);
            }
            if (action.text)
            {
                _push_drop(app->window, SDL_EVENT_DROP_TEXT, action.to, action.text);
            }
            _push_drop(app->window, SDL_EVENT_DROP_COMPLETE, action.to, nullptr);
            break;
        case action_kind_t::idle:
            break;
        }
        return;
    }
    test->action_count = 0;
    test->action_at = 0;
    _selftest_stage(app, test);
}

// ---- main --------------------------------------------------------------------------------------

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
        printf("assets --rest: at rest, %.3f s - %s\n", rest->state.held, said);
    }
    else
    {
        printf("assets --rest: NOT AT REST - still asking after %.1f s: %s, showing %s; --inspect says who asks\n", rest->state.held, said, showing);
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
    bool software;
    bool selftest;
    selftest_t test;
    const char *screenshot_path;
    uint64_t screenshot_frame;
    uint32_t close_after;
    rest_walk_t rest;
};

static void _frame(void *user_data)
{
    loop_t *loop = (loop_t *)user_data;
    app_t &app = *loop->app;
    ui::context_t panel = app.panel;
    _run_commands(&app);
    if (app.lists_stale)
    {
        _rebuild_lists(&app);
    }
    ui::builder_t frame = ui::begin(panel);
    _declare(frame, &app);
    ui::end(frame);

    uint32_t diagnostic_count = 0;
    const ui::diagnostic_t *diagnostics = ui::diagnostics(panel, &diagnostic_count);
    for (uint32_t index = 0; index < diagnostic_count; index++)
    {
        log_warn("assets: %s", diagnostics[index].message);
    }
    if (loop->selftest)
    {
        if (diagnostic_count)
        {
            _check(&loop->test, false, "a frame reported a diagnostic"); // asked every frame, and counted only where it fails
        }
        _selftest_step(&app, &loop->test);
    }

    bool take_screenshot = loop->screenshot_path && application::frame_index() == loop->screenshot_frame;
#if !defined(PYCO_NO_GRAPHICS)
    if (!loop->software)
    {
        graphics::commands_t commands = graphics::begin_frame(app.gpu);
        if (!handle_is_valid(commands.handle))
        {
            return;
        }
        if (graphics::begin_window(commands, app.window))
        {
            graphics::pass_description_t pass = {};
            pass.color_targets[0].load = graphics::load_action_t::clear;
            pass.color_targets[0].clear = ui::theme(panel).background;
            graphics::begin_pass(commands, pass);
            graphics::end_pass(commands);
            ui::render(panel, commands);
            if (take_screenshot)
            {
                graphics::screenshot(app.gpu, loop->screenshot_path);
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
        ui::present(panel, ui::theme(panel).background);
    }
    if (loop->screenshot_path && application::frame_index() > loop->screenshot_frame)
    {
        application::request_quit();
    }
    if (loop->close_after && application::frame_index() >= loop->close_after)
    {
        application::request_quit();
    }
    if (loop->rest.active)
    {
        const asset_t *shown = _asset(app.project, app.folder);
        _rest_step(&loop->rest, panel, string_format(allocator_temporary(), "the folder \"%s\" as %s", shown ? _relative(app.project, *shown) : "(none)", app.mode == MODE_LIST ? "a list" : "tiles"));
    }
}

int main(int argument_count, char **arguments)
{
    bool software = false;
    bool inspect = false;
    bool selftest = false;
    bool rest = false;
    bool track_memory = false;
    bool list = false;
    bool stage_picker = false;
    const char *screenshot_path = nullptr;
    const char *root_argument = nullptr;
    const char *folder_argument = nullptr;
    const char *select_argument = nullptr;
    uint64_t screenshot_frame = 8;
    uint32_t close_after = 0;
    float32_t tile_size = TILE_SIZE_DEFAULT;
    int32_t window_width = 1280;
    int32_t window_height = 800;
    ui::theme_preset_t preset = ui::theme_preset_t::default_theme;
    for (int index = 1; index < argument_count; index++)
    {
        const char *argument = arguments[index];
        bool has_value = index + 1 < argument_count;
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
        else if (strcmp(argument, "--rest") == 0)
        {
            rest = true;
        }
        else if (strcmp(argument, "--track-memory") == 0)
        {
            track_memory = true;
        }
        else if (strcmp(argument, "--list") == 0)
        {
            list = true;
        }
        else if (strcmp(argument, "--open") == 0 && has_value)
        {
            stage_picker = strcmp(arguments[++index], "picker") == 0;
        }
        else if (strcmp(argument, "--screenshot") == 0 && has_value)
        {
            screenshot_path = arguments[++index];
        }
        else if (strcmp(argument, "--frames") == 0 && has_value)
        {
            screenshot_frame = (uint64_t)strtoul(arguments[++index], nullptr, 10);
        }
        else if (strcmp(argument, "--close-after") == 0 && has_value)
        {
            close_after = (uint32_t)strtoul(arguments[++index], nullptr, 10);
        }
        else if (strcmp(argument, "--root") == 0 && has_value)
        {
            root_argument = arguments[++index];
        }
        else if (strcmp(argument, "--folder") == 0 && has_value)
        {
            folder_argument = arguments[++index];
        }
        else if (strcmp(argument, "--select") == 0 && has_value)
        {
            select_argument = arguments[++index];
        }
        else if (strcmp(argument, "--tile-size") == 0 && has_value)
        {
            tile_size = clamp((float32_t)strtod(arguments[++index], nullptr), TILE_SIZE_SMALLEST, TILE_SIZE_LARGEST);
        }
        else if (strcmp(argument, "--theme") == 0 && has_value)
        {
            const char *name = arguments[++index];
            for (uint32_t theme = 0; theme < PYCO_COUNT_OF(THEME_NAMES); theme++)
            {
                if (strcmp(name, THEME_NAMES[theme]) == 0)
                {
                    preset = (ui::theme_preset_t)theme;
                }
            }
        }
        else if (strcmp(argument, "--width") == 0 && has_value)
        {
            window_width = atoi(arguments[++index]);
        }
        else if (strcmp(argument, "--height") == 0 && has_value)
        {
            window_height = atoi(arguments[++index]);
        }
    }

    allocator_t *allocator = nullptr;
    tracking_allocator_t tracking = {};
    allocator_t tracked = {};
    if (track_memory)
    {
        tracking_init(&tracking);
        tracking_set_scope(&tracking, "assets");
        tracked = tracking_allocator(&tracking);
        allocator = &tracked;
    }
    allocator_t *owner = allocator ? allocator : allocator_default();

    if (!application::init({.allocator = allocator, .no_gamepads = true})) // a tool takes no gamepad (decision 8)
    {
        log_error("%s", error());
        return 1;
    }

    // The root: a directory of the example's own under the preferences directory - the selftest in
    // one beside it, made afresh every run - or the one it was pointed at. It is generated into only
    // when it is missing or empty, and removed only when it carries the example's own marker.
    static app_t app = {};
    app.allocator = owner;
    app.project.allocator = owner;
    if (root_argument)
    {
        // absolute, whatever was typed: a path the app hands out - in a drag's list of files - is read by something that does not share its working directory
        char *directory = filesystem::current_directory(owner);
        char *joined = filesystem::path_join(owner, string(directory ? directory : ""), string(root_argument)); // an absolute second part wins
        app.project.root = filesystem::path_normalize(owner, string(joined));
        free(owner, joined);
        if (directory)
        {
            free(owner, directory);
        }
    }
    else
    {
        char *preferences = filesystem::preferences_path(owner, "pyco", "assets");
        if (!preferences)
        {
            log_error("%s", error());
            return 1;
        }
        char *joined = filesystem::path_join(owner, string(preferences), string(selftest ? "selftest" : "project"));
        app.project.root = filesystem::path_normalize(owner, string(joined));
        free(owner, joined);
        free(owner, preferences);
    }
    size_t root_length = strlen(app.project.root);
    if (root_length > 1 && app.project.root[root_length - 1] == '/')
    {
        app.project.root[root_length - 1] = 0;
    }
    // **Everything the selftest makes is inside the directory it was given** - the project
    // (`project`), what it drags in as if from another application (`outside`) and the project's
    // second spelling (`project_link`) - so one rule covers all of it: the directory is used only
    // where it is missing or empty, or carries the example's marker, and then it is removed
    // first, a symbolic link in it as itself. The marker goes in before anything else, so that a
    // run cut short leaves something the next one may remove.
    char *selftest_home = nullptr;
    if (selftest)
    {
        if (filesystem::exists(app.project.root) && !_is_empty(app.project.root))
        {
            if (!_is_ours(app.project.root))
            {
                log_error("assets: %s holds something this example did not make; the selftest wants a directory of its own", app.project.root);
                return 1;
            }
            filesystem::remove_recursive(app.project.root);
        }
        selftest_home = app.project.root;
        if (!filesystem::make_directory(selftest_home) || !filesystem::write_text(filesystem::path_join(allocator_temporary(), string(selftest_home), string(MARKER_NAME)), "made by the selftest of pyco base's assets example; safe to delete\n"))
        {
            log_error("assets: the selftest's directory could not be made at %s: %s", selftest_home, error());
            return 1;
        }
        app.project.root = filesystem::path_join(owner, string(selftest_home), string(SELFTEST_PROJECT));
    }
    if (!filesystem::exists(app.project.root) || _is_empty(app.project.root))
    {
        if (!_generate(owner, app.project.root))
        {
            log_error("assets: the project could not be generated in %s: %s", app.project.root, error());
            return 1;
        }
    }
#if !defined(_WIN32)
    if (selftest && !_selftest_alias(owner, selftest_home, &app.project.root))
    {
        return 1;
    }
#endif
    // **As the file system names it**, once, now that it is there: every path this app compares
    // with one another application hands it - a file dragged in from a file manager - is compared
    // in that form, and a root typed as `/tmp/x` is `/private/tmp/x` to everything else on this OS.
    {
        char *canonical = filesystem::canonical_path(owner, app.project.root);
        if (!canonical)
        {
            log_error("assets: %s could not be asked where it is: %s", app.project.root, error());
            return 1;
        }
        free(owner, app.project.root);
        app.project.root = canonical;
    }
    if (selftest_home)
    {
        char *canonical = filesystem::canonical_path(owner, selftest_home);
        free(owner, selftest_home);
        selftest_home = canonical;
        if (!selftest_home)
        {
            log_error("assets: the selftest's directory could not be asked where it is: %s", error());
            return 1;
        }
    }
    app.project.next_id = 1;
    _scan(&app.project);

    application::window_t window = application::make_window({.title = "pyco base - assets",
                                                             .width = window_width,
                                                             .height = window_height,
                                                             .custom_titlebar = true,
                                                             .hidden = selftest || rest,
                                                             .minimum_width = WINDOW_FLOOR,
                                                             .minimum_height = 520});
    if (!application::is_valid(window))
    {
        log_error("%s", error());
        return 1;
    }
    app.window = window;
#if defined(PYCO_NO_GRAPHICS)
    PYCO_UNUSED(software); // there is no other backend to choose
    ui::context_t panel = ui::create({.allocator = allocator, .window = window, .theme = preset});
#else
    if (!software && !selftest)
    {
        app.gpu = graphics::create({.debug = true, .allocator = allocator});
        if (!graphics::is_valid(app.gpu) || !graphics::claim(app.gpu, window, {}))
        {
            log_error("%s", error());
            return 1;
        }
    }
    else
    {
        software = true;
    }
    ui::context_t panel = ui::create({.allocator = allocator, .graphics = app.gpu, .window = window, .theme = preset});
#endif
    if (!ui::is_valid(panel))
    {
        log_error("%s", error());
        return 1;
    }
    app.panel = panel;
    app.jobs = jobs::create({.name = "assets", .allocator = allocator});
    if (!jobs::is_valid(app.jobs))
    {
        log_error("%s", error());
        return 1;
    }
    ui::show_inspector(panel, inspect);
    if (screenshot_path)
    {
        ui::set_motion_scale(panel, 0.0f); // a picture must not read the clock: whatever the desk's pointer rests on is drawn settled
        app.thumbnails_inline = true;      // ... nor depend on how far the workers had got
    }
    if (selftest)
    {
        // Nor may a check: a menu on its way in is a transform root for the length of its entrance,
        // and a row asked where it is in that time answers in the menu's own space - the script
        // would press where the row is not. With no motion a layer is where it is from its first frame.
        ui::set_motion_scale(panel, 0.0f);
    }
    application::set_titlebar_height(window, 38.0f);
    application::set_hit_test(window, _hit_test, &app);

    app.preset = preset;
    app.mode = list ? MODE_LIST : MODE_TILES;
    app.tile_size = tile_size;
    app.tree_width = TREE_WIDTH;
    app.inspector_width = INSPECTOR_WIDTH;
    app.stage_picker = stage_picker;
    app.nodes.allocator = owner;
    app.shown.allocator = owner;
    app.tree.allocator = owner;
    app.tiles.allocator = owner;
    app.table.allocator = owner;
    app.properties.allocator = owner;
    snprintf(app.material.name, sizeof(app.material.name), "Brick wall");
    app.folder = app.project.root_id;
    ui::tree_expand(&app.tree, app.project.root_id, true);
    {
        // the material as a project would have saved it: what its slots refer to is looked up by path, once
        const asset_t *albedo = _find(&app, "textures/brick.png");
        const asset_t *normal = _find(&app, "textures/brick_normals.png");
        const asset_t *start = _find(&app, folder_argument ? folder_argument : "textures");
        app.material.albedo = albedo && !selftest ? albedo->id : 0;
        app.material.normal = normal && !selftest ? normal->id : 0;
        if (selftest)
        {
            start = nullptr; // the selftest opens its folders itself, by the tree
        }
        if (start && start->kind == asset_kind_t::folder)
        {
            app.folder = start->id;
            ui::tree_reveal(&app.tree, start->id);
            const asset_t *selected = select_argument ? _find(&app, string_format(allocator_temporary(), "%s/%s", _relative(app.project, *start), select_argument)) : nullptr;
            if (selected)
            {
                ui::tile_view_select(&app.tiles, selected->id, false);
                ui::tile_view_reveal(&app.tiles, selected->id);
                ui::table_reveal(&app.table, selected->id);
            }
        }
    }
    app.lists_stale = true;

    static loop_t loop = {};
    loop.app = &app;
    loop.software = software;
    loop.selftest = selftest;
    loop.screenshot_path = screenshot_path;
    loop.screenshot_frame = screenshot_frame;
    loop.close_after = close_after;
    loop.rest.active = rest;
    selftest_t &test = loop.test;
    if (selftest)
    {
        bool made = _selftest_ground(owner, selftest_home, &test);
        free(owner, selftest_home); // the selftest keeps its own copies of what stands in it
        if (!made)
        {
            return 1;
        }
        log_add_sink({_count_error, &test.errors});
    }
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

    int32_t result = loop.rest.failed ? 1 : 0;
    if (selftest)
    {
        SDL_SetModState(SDL_KMOD_NONE);
        log_remove_sink(&test.errors);
        printf("assets selftest: %u check(s), %u failure(s), in %llu frame(s) and %.1f s\n", test.checks, test.failures, (unsigned long long)application::frame_index(), now());
        result = test.failures || !test.finished ? 1 : 0;
    }

    ui::destroy(panel);
    jobs::destroy(app.jobs); // every decode in flight lands first: what follows frees what they were given
    _thumbnails_free(&app);
    for (uint32_t index = 0; index < app.commands.length; index++)
    {
        if (app.commands.data[index].ids)
        {
            free(owner, app.commands.data[index].ids);
        }
        if (app.commands.data[index].paths)
        {
            free(owner, app.commands.data[index].paths);
        }
    }
    list_free(&app.commands);
    list_free(&app.nodes);
    list_free(&app.shown);
    ui::clear_tree(&app.tree);
    ui::clear_tile_view(&app.tiles);
    ui::clear_table(&app.table);
    ui::clear_properties(&app.properties);
    _project_free(&app.project);
#if !defined(PYCO_NO_GRAPHICS)
    if (graphics::is_valid(app.gpu))
    {
        graphics::destroy(app.gpu);
    }
#endif
    application::destroy(window);
    application::shutdown();
    if (track_memory)
    {
        tracking_stats_t stats = tracking_stats(&tracking);
        log_info("assets: %llu live block(s), %llu byte(s); peak %llu", (unsigned long long)stats.live_count, (unsigned long long)stats.live_bytes, (unsigned long long)stats.peak_bytes);
        result = (!tracking_check(&tracking) || stats.live_count != 0) ? 1 : result;
        tracking_free(&tracking);
    }
    return result;
}
