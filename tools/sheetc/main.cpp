// pyco-sheetc - sprite sheet documents: import one, check one, look at one.
//
//   pyco-sheetc --import kenney <spritesheet.xml> --out <sheet.pdoc> [--name <name>] [--image <path>] [--pixel-scale N]
//   pyco-sheetc --import grid <tilemap.png> --out <sheet.pdoc> --tile W[xH] [--spacing N] [--margin N] [--prefix <name>] [--name <name>] [--image <path>]
//   pyco-sheetc --check <sheet.pdoc>...
//   pyco-sheetc --sheet <out.png> [--size N] [--columns N] <sheet.pdoc>
//
// The import runs **once**: Kenney (and anything else TexturePacker wrote) names regions and
// nothing else - and a **grid** (`tilemap_packed.png` beside a `Tilesheet.txt`, which is how the
// packs without a manifest ship) names nothing at all, so `--import grid` numbers every cell
// `<prefix>_<index>` and the names are authored into the document afterwards - and a nine-slice's insets are ours - so the document it writes is from then on the
// source of truth, edited by hand or by a future editor. `--check` is what says an edit is sound
// and `--sheet` is what says it looks right, the same pair pyco-svgc has, and for the same
// reason: a region that parses and draws wrong is invisible to everything else.
//
// Links `pyco base` alone - the image loader, `document` and `shapes::blit` are all it needs, and
// there is no cycle to avoid the way pyco-svgc and pyco-shaderc have one.

#include "pyco_base.h"
#include "../generated_text.h"
#include <stdio.h>
#include <string.h>

using namespace pyco;

struct options_t
{
    const char *import_path; // the TexturePacker XML
    const char *import_kind; // "kenney": TexturePacker XML; "grid": a packed tilemap with a tile size and a spacing
    uint32_t tile_width;     // --tile: a grid's cell, in source pixels
    uint32_t tile_height;
    uint32_t spacing;         // --spacing: pixels between cells (Kenney's packed sheets use 1)
    uint32_t margin;          // --margin: pixels before the first cell
    const char *prefix;       // --prefix: a grid's names are <prefix>_<index>; 0 -> "tile"
    const char *output_path;  // --out: where the document goes
    const char *sheet_name;   // --name: the `sheet` record's name; 0 -> the output's stem
    const char *image_path;   // --image: what the document says the image is; 0 -> what the XML said
    float32_t pixel_scale;    // --pixel-scale: source pixels per point (a -double sheet is 2)
    const char *preview_path; // --sheet: every sprite with its slice lines, into one PNG
    uint32_t size;            // --size: the cell a sprite is magnified into
    uint32_t columns;         // --columns
    bool check;
};

// ---- the TexturePacker XML ---------------------------------------------------------------
// A hand-written scanner over one element shape, which is the whole of what this format is:
// `<SubTexture name="x.png" x="0" y="0" width="0" height="0"/>` under a `<TextureAtlas
// imagePath="...">`. pyco base's own XML subset lives in libpyco-svg, and linking that here to
// read five attributes would buy a dependency rather than a parser.

struct attribute_t
{
    string_t name;
    string_t value;
};

static const char *_skip_space(const char *cursor, const char *end)
{
    while (cursor < end && (*cursor == ' ' || *cursor == '\t' || *cursor == '\r' || *cursor == '\n'))
    {
        cursor++;
    }
    return cursor;
}

// The attributes of the element starting at `cursor` (just past its name), up to '>' - which is
// where `cursor` is left. Values are spans into the text: nothing is copied and nothing escapes.
static uint32_t _read_attributes(const char **cursor, const char *end, attribute_t *attributes, uint32_t maximum)
{
    uint32_t count = 0;
    const char *at = *cursor;
    while (at < end && *at != '>')
    {
        at = _skip_space(at, end);
        if (at >= end || *at == '>' || *at == '/')
        {
            break;
        }
        const char *name = at;
        while (at < end && *at != '=' && *at != '>' && *at != ' ')
        {
            at++;
        }
        string_t key = {name, (uint32_t)(at - name)};
        at = _skip_space(at, end);
        if (at >= end || *at != '=')
        {
            continue;
        }
        at = _skip_space(at + 1, end);
        if (at >= end || (*at != '"' && *at != '\''))
        {
            continue;
        }
        char quote = *at++;
        const char *value = at;
        while (at < end && *at != quote)
        {
            at++;
        }
        if (count < maximum)
        {
            attributes[count++] = {key, {value, (uint32_t)(at - value)}};
        }
        if (at < end)
        {
            at++;
        }
    }
    *cursor = at;
    return count;
}

static string_t _attribute(const attribute_t *attributes, uint32_t count, const char *name)
{
    for (uint32_t index = 0; index < count; index++)
    {
        if (string_equals(attributes[index].name, string(name)))
        {
            return attributes[index].value;
        }
    }
    return {};
}

static bool _number(string_t text, float32_t *value)
{
    char buffer[32];
    if (!text.length || text.length + 1 > sizeof(buffer))
    {
        return false;
    }
    memcpy(buffer, text.data, text.length);
    buffer[text.length] = 0;
    return string_to_float32(buffer, value);
}

// TexturePacker names a region after the file it came from, and Kenney's packer appends the
// extension to the stem without a separator: `button_brownimg.png`. Both go, so a sprite is named
// what the artist named the drawing.
static void _sprite_name(string_t source, char *name, size_t size)
{
    uint32_t length = source.length;
    const char *dot = nullptr;
    for (uint32_t index = 0; index < length; index++)
    {
        if (source.data[index] == '.')
        {
            dot = source.data + index;
        }
    }
    if (dot)
    {
        length = (uint32_t)(dot - source.data);
    }
    const char *suffix = "img";
    size_t suffix_length = strlen(suffix);
    if (length > suffix_length && memcmp(source.data + length - suffix_length, suffix, suffix_length) == 0)
    {
        length -= (uint32_t)suffix_length;
    }
    if (length + 1 > size)
    {
        length = (uint32_t)size - 1;
    }
    memcpy(name, source.data, length);
    name[length] = 0;
}

// ---- --import grid --------------------------------------------------------------------------
// A packed tilemap is a grid and a rule: cells of one size, a spacing between them and perhaps a
// margin before the first. The image says how many fit, and a cell is named by its index in
// reading order - the number a pack's own Tilesheet.txt counts by - so that a person can look at
// the sheet, count to the tile they want and rename it in the document.
static bool _import_grid(const options_t &options, allocator_t *allocator)
{
    if (!options.output_path)
    {
        printf("pyco-sheetc: --import needs --out <sheet.pdoc>\n");
        return false;
    }
    if (options.tile_width == 0 || options.tile_height == 0)
    {
        printf("pyco-sheetc: --import grid needs --tile W[xH]\n");
        return false;
    }
    image_t image = {};
    if (!image_load(&image, allocator, options.import_path))
    {
        printf("pyco-sheetc: %s\n", tools::shown(error()));
        return false;
    }
    uint32_t step_x = options.tile_width + options.spacing;
    uint32_t step_y = options.tile_height + options.spacing;
    uint32_t columns = image.width >= options.margin + options.tile_width ? (image.width - options.margin + options.spacing) / step_x : 0;
    uint32_t rows = image.height >= options.margin + options.tile_height ? (image.height - options.margin + options.spacing) / step_y : 0;
    ui::sheet_t sheet = {};
    ui::sheet_init(&sheet, allocator, image.width, image.height, options.pixel_scale > 0.0f ? options.pixel_scale : 1.0f);
    bool ok = columns > 0 && rows > 0;
    if (!ok)
    {
        printf("pyco-sheetc: %s: no %u x %u cell fits a %u x %u image\n", tools::shown(options.import_path), options.tile_width, options.tile_height, image.width, image.height);
    }
    const char *prefix = options.prefix ? options.prefix : "tile";
    for (uint32_t row = 0; row < rows && ok; row++)
    {
        for (uint32_t column = 0; column < columns && ok; column++)
        {
            char sprite_name[128];
            snprintf(sprite_name, sizeof(sprite_name), "%s_%u", prefix, row * columns + column);
            ui::sprite_t sprite = {};
            sprite.name = sprite_name;
            sprite.region = {(float32_t)(options.margin + column * step_x), (float32_t)(options.margin + row * step_y), (float32_t)options.tile_width, (float32_t)options.tile_height};
            ok = ui::sheet_add(&sheet, sprite);
            if (!ok)
            {
                printf("pyco-sheetc: %s\n", tools::shown(error()));
            }
        }
    }
    if (ok)
    {
        string_t stem = filesystem::path_stem(string(options.output_path));
        char derived[128] = {};
        if (stem.length + 1 <= sizeof(derived))
        {
            memcpy(derived, stem.data, stem.length);
        }
        string_t file = filesystem::path_file_name(string(options.import_path));
        char image_name[filesystem::MAXIMUM_PATH] = {};
        if (file.length + 1 <= sizeof(image_name))
        {
            memcpy(image_name, file.data, file.length);
        }
        ui::sheet_set_source(&sheet, options.sheet_name ? options.sheet_name : derived, options.image_path ? options.image_path : image_name);
        ok = ui::sheet_save(sheet, options.output_path);
        if (!ok)
        {
            printf("pyco-sheetc: %s\n", tools::shown(error()));
        }
        else
        {
            printf("pyco-sheetc: %s, %u x %u cells of %u x %u from a %u x %u image, named %s_0 .. %s_%u - rename the ones you use\n",
                   tools::shown(options.output_path), columns, rows, options.tile_width, options.tile_height, image.width, image.height, tools::shown(prefix), tools::shown(prefix), columns * rows - 1);
        }
    }
    ui::sheet_free(&sheet);
    image_free(&image);
    return ok;
}

static bool _import(const options_t &options, allocator_t *allocator)
{
    if (options.import_kind && strcmp(options.import_kind, "grid") == 0)
    {
        return _import_grid(options, allocator);
    }
    if (!options.import_kind || strcmp(options.import_kind, "kenney") != 0)
    {
        printf("pyco-sheetc: --import takes a flavour: 'kenney' (TexturePacker XML) or 'grid' (a packed tilemap)\n");
        return false;
    }
    if (!options.output_path)
    {
        printf("pyco-sheetc: --import needs --out <sheet.pdoc>\n");
        return false;
    }
    size_t length = 0;
    char *text = filesystem::read_text(allocator, options.import_path, &length, UINT32_MAX - 1); // the XML's values are string_t, 32 bits
    if (!text)
    {
        printf("pyco-sheetc: %s\n", tools::shown(error()));
        return false;
    }
    const char *cursor = text;
    const char *end = text + length;
    char image_name[filesystem::MAXIMUM_PATH] = {};
    ui::sheet_t sheet = {};
    ui::sheet_init(&sheet, allocator, 0, 0, options.pixel_scale > 0.0f ? options.pixel_scale : 1.0f);
    uint32_t imported = 0;
    bool ok = true;
    while (cursor < end && ok)
    {
        const char *open = (const char *)memchr(cursor, '<', (size_t)(end - cursor));
        if (!open)
        {
            break;
        }
        cursor = open + 1;
        const char *name = cursor;
        while (cursor < end && *cursor != ' ' && *cursor != '>' && *cursor != '/')
        {
            cursor++;
        }
        string_t element = {name, (uint32_t)(cursor - name)};
        attribute_t attributes[16];
        uint32_t count = _read_attributes(&cursor, end, attributes, (uint32_t)PYCO_COUNT_OF(attributes));
        if (string_equals(element, string("TextureAtlas")))
        {
            string_t image = _attribute(attributes, count, "imagePath");
            if (image.length && image.length + 1 <= sizeof(image_name))
            {
                memcpy(image_name, image.data, image.length);
                image_name[image.length] = 0;
            }
            continue;
        }
        if (!string_equals(element, string("SubTexture")))
        {
            continue;
        }
        ui::sprite_t sprite = {};
        char sprite_name[128];
        _sprite_name(_attribute(attributes, count, "name"), sprite_name, sizeof(sprite_name));
        sprite.name = sprite_name;
        ok = _number(_attribute(attributes, count, "x"), &sprite.region.x) &&
             _number(_attribute(attributes, count, "y"), &sprite.region.y) &&
             _number(_attribute(attributes, count, "width"), &sprite.region.width) &&
             _number(_attribute(attributes, count, "height"), &sprite.region.height);
        if (!ok)
        {
            printf("pyco-sheetc: %s: a SubTexture without x, y, width and height\n", tools::shown(options.import_path));
            break;
        }
        ok = ui::sheet_add(&sheet, sprite);
        if (!ok)
        {
            printf("pyco-sheetc: %s\n", tools::shown(error()));
            break;
        }
        imported++;
    }
    // **The image is beside the XML**: an `imagePath` that is absolute, or climbs out of the XML's folder
    // through a `..`, names a file the atlas has no business reading - refused, said, nothing read. The tools' one rule
    // (generated_text.h's `name_inside`), which svgc's list lines ask too.
    if (ok && image_name[0] && !tools::name_inside(image_name))
    {
        printf("pyco-sheetc: %s: the atlas image '%s' is not beside it: an imagePath is a path inside the XML's folder\n", tools::shown(options.import_path), tools::shown(image_name));
        ok = false;
    }
    // The image is what says how big the sheet is: the XML names it and never measures it, and a
    // region outside the image is exactly what --check is for, so the size cannot be left at 0.
    if (ok)
    {
        // **Read beneath the XML's folder through no link** (filesystem::read_beneath): a link on the
        // way, a FIFO or a folder is refused and said, and nothing else is read; the bytes decoded as they were read.
        string_t folder = filesystem::path_directory(string(options.import_path));
        char *root = folder.length ? string_format(allocator, "%.*s", (int)folder.length, folder.data) : string_format(allocator, "."); // an XML in the cwd: its folder is "."
        void *bytes = nullptr;
        size_t size = 0;
        image_t image = {};
        if (!root) // its room refused: said, and nothing opened
        {
            printf("pyco-sheetc: %s: %s\n", tools::shown(options.import_path), tools::shown(error()));
            ok = false;
        }
        else if (!image_name[0] || !filesystem::read_beneath(allocator, root, image_name, &bytes, &size) || !image_decode(&image, allocator, bytes, size))
        {
            printf("pyco-sheetc: %s: the atlas image '%s' could not be read: %s\n", tools::shown(options.import_path), tools::shown(image_name), tools::shown(error()));
            ok = false;
        }
        else
        {
            sheet.width = image.width;
            sheet.height = image.height;
            image_free(&image);
        }
        if (bytes)
        {
            free(allocator, bytes, size + 1);
        }
        if (root)
        {
            free(allocator, root, strlen(root) + 1);
        }
    }
    if (ok)
    {
        string_t stem = filesystem::path_stem(string(options.output_path));
        char derived[128] = {};
        if (stem.length + 1 <= sizeof(derived))
        {
            memcpy(derived, stem.data, stem.length);
        }
        ui::sheet_set_source(&sheet, options.sheet_name ? options.sheet_name : derived, options.image_path ? options.image_path : image_name);
        // Every region is checked against the image it was imported beside, which is the one thing
        // the XML cannot be wrong about and a hand edit can.
        for (uint32_t index = 0; index < sheet.sprites.length && ok; index++)
        {
            const ui::sprite_t &sprite = sheet.sprites.data[index];
            if (sprite.region.x + sprite.region.width > (float32_t)sheet.width || sprite.region.y + sprite.region.height > (float32_t)sheet.height)
            {
                printf("pyco-sheetc: %s: '%s' is outside the %u x %u image\n", tools::shown(options.import_path), tools::shown(sprite.name), sheet.width, sheet.height);
                ok = false;
            }
        }
    }
    if (ok)
    {
        ok = ui::sheet_save(sheet, options.output_path);
        if (!ok)
        {
            printf("pyco-sheetc: %s\n", tools::shown(error()));
        }
        else
        {
            printf("pyco-sheetc: %s, %u sprite(s) from a %u x %u image, no insets - author them by hand\n",
                   tools::shown(options.output_path), imported, sheet.width, sheet.height);
        }
    }
    ui::sheet_free(&sheet);
    free(allocator, text, length + 1);
    return ok;
}

// ---- --check -------------------------------------------------------------------------------

static bool _check(const char *path, allocator_t *allocator)
{
    ui::sheet_t sheet = {};
    if (!ui::sheet_load(path, &sheet, allocator))
    {
        printf("pyco-sheetc: %s\n", tools::shown(error()));
        return false;
    }
    image_t image = {};
    bool ok = true;
    if (!sheet.image_path || !image_load(&image, allocator, sheet.image_path))
    {
        printf("pyco-sheetc: %s: the image '%s' could not be read: %s\n", tools::shown(path), tools::shown(sheet.image_path ? sheet.image_path : ""), tools::shown(error()));
        ok = false;
    }
    else
    {
        if (image.width != sheet.width || image.height != sheet.height)
        {
            printf("pyco-sheetc: %s: the document says %u x %u and the image is %u x %u\n", tools::shown(path), sheet.width, sheet.height, image.width, image.height);
            ok = false;
        }
        image_free(&image);
    }
    // The geometry is already checked by sheet_load - a region outside the image and an inset
    // outside its region are both refusals there - so what is left to say is what is in it.
    uint32_t sliced_count = 0;
    for (uint32_t index = 0; index < sheet.sprites.length; index++)
    {
        const ui::sprite_t &sprite = sheet.sprites.data[index];
        if (sprite.slices.left.set || sprite.slices.top.set || sprite.slices.right.set || sprite.slices.bottom.set)
        {
            sliced_count++;
        }
    }
    printf("pyco-sheetc: %s: %u sprite(s), %u sliced, %u x %u at pixel scale %g%s\n", tools::shown(path), sheet.sprites.length, sliced_count,
           sheet.width, sheet.height, sheet.pixel_scale > 0.0f ? sheet.pixel_scale : 1.0f, tools::shown(ok ? "" : "  PROBLEMS ABOVE"));
    ui::sheet_free(&sheet);
    return ok;
}

// ---- --sheet -------------------------------------------------------------------------------
// Every sprite magnified into a cell with its slice lines drawn over it. Insets are the one part
// of a sheet document nothing else can check: a region that is wrong shows up as a drawing of the
// sprite next door, and an inset that is wrong shows up as a line through the middle of a corner.

static void _fill(shapes::surface_t *surface, int32_t x, int32_t y, int32_t width, int32_t height, color_t color)
{
    for (int32_t row = maximum(y, 0); row < minimum(y + height, (int32_t)surface->height); row++)
    {
        for (int32_t column = maximum(x, 0); column < minimum(x + width, (int32_t)surface->width); column++)
        {
            uint8_t *pixel = surface->pixels + ((size_t)row * surface->width + (size_t)column) * 4;
            pixel[0] = (uint8_t)(color.r * 255.0f);
            pixel[1] = (uint8_t)(color.g * 255.0f);
            pixel[2] = (uint8_t)(color.b * 255.0f);
            pixel[3] = 255;
        }
    }
}

static bool _preview(const options_t &options, const char *path, allocator_t *allocator)
{
    ui::sheet_t sheet = {};
    if (!ui::sheet_load(path, &sheet, allocator))
    {
        printf("pyco-sheetc: %s\n", tools::shown(error()));
        return false;
    }
    image_t image = {};
    if (!sheet.image_path || !image_load(&image, allocator, sheet.image_path))
    {
        printf("pyco-sheetc: %s\n", tools::shown(error()));
        ui::sheet_free(&sheet);
        return false;
    }
    shapes::surface_t atlas = {.width = image.width, .height = image.height, .pixels = image.pixels};
    uint32_t cell = options.size ? options.size : 96;
    uint32_t columns = options.columns ? options.columns : 8;
    constexpr uint32_t PADDING = 6;
    // **The side rule**: both sides in 64 bits, a side past a texture's refused and said before
    // anything is drawn - in 32 bits a large --columns wrapped the width, and the picture with it.
    uint64_t rows = ((uint64_t)sheet.sprites.length + columns - 1) / columns;
    uint64_t wide = (uint64_t)columns * (cell + PADDING) + PADDING;
    uint64_t tall = maximum(rows, (uint64_t)1) * (cell + PADDING) + PADDING;
    shapes::surface_t out = {};
    if (wide > tools::SHEET_SIDE_MAXIMUM || tall > tools::SHEET_SIDE_MAXIMUM)
    {
        printf("pyco-sheetc: %s: a %llu x %llu preview is past a sheet's side of %u - fewer --columns or a smaller --size\n", tools::shown(options.preview_path),
               (unsigned long long)wide, (unsigned long long)tall, tools::SHEET_SIDE_MAXIMUM);
        image_free(&image);
        ui::sheet_free(&sheet);
        return false;
    }
    if (!shapes::surface_init(&out, allocator, (uint32_t)wide, (uint32_t)tall))
    {
        printf("pyco-sheetc: %s: %s\n", tools::shown(options.preview_path), tools::shown(error()));
        image_free(&image);
        ui::sheet_free(&sheet);
        return false;
    }
    shapes::surface_clear(&out, {0.11f, 0.11f, 0.12f, 1.0f});
    const color_t slice_color = {1.0f, 0.25f, 0.35f, 1.0f};
    for (uint32_t index = 0; index < sheet.sprites.length; index++)
    {
        const ui::sprite_t &sprite = sheet.sprites.data[index];
        uint32_t column = index % columns;
        uint32_t row = index / columns;
        float32_t origin_x = (float32_t)(PADDING + column * (cell + PADDING));
        float32_t origin_y = (float32_t)(PADDING + row * (cell + PADDING));
        // A whole-number magnification, so the art is looked at the way it is drawn rather than
        // through a resample - the same reason a sheet's pixel scale is a whole number. A sprite
        // **larger** than the cell is the exception and is scaled down to fit: a 256-wide banner
        // drawn at 1 would run across its neighbours, which is a preview of nothing.
        float32_t fit = minimum((float32_t)cell / sprite.region.width, (float32_t)cell / sprite.region.height);
        float32_t magnification = fit < 1.0f ? fit : floorf(fit);
        float32_t width = sprite.region.width * magnification;
        float32_t height = sprite.region.height * magnification;
        float32_t x = origin_x + ((float32_t)cell - width) * 0.5f;
        float32_t y = origin_y + ((float32_t)cell - height) * 0.5f;
        // a checkerboard under it, so a transparent sprite is not a hole in the page
        for (uint32_t square_y = 0; square_y * 8 < (uint32_t)height; square_y++)
        {
            for (uint32_t square_x = 0; square_x * 8 < (uint32_t)width; square_x++)
            {
                float32_t value = ((square_x + square_y) & 1) ? 0.22f : 0.28f;
                _fill(&out, (int32_t)x + (int32_t)square_x * 8, (int32_t)y + (int32_t)square_y * 8,
                      minimum(8, (int32_t)width - (int32_t)square_x * 8), minimum(8, (int32_t)height - (int32_t)square_y * 8), {value, value, value, 1.0f});
            }
        }
        shapes::blit_options_t blit = {};
        blit.nearest = true;
        shapes::blit(&out, atlas, sprite.region, {x, y, width, height}, blit);
        const ui::length_t insets[4] = {sprite.slices.left, sprite.slices.top, sprite.slices.right, sprite.slices.bottom};
        for (uint32_t edge = 0; edge < 4; edge++)
        {
            if (!insets[edge].set || insets[edge].value <= 0.0f)
            {
                continue;
            }
            float32_t offset = insets[edge].value * magnification;
            if (edge == 0)
            {
                _fill(&out, (int32_t)(x + offset), (int32_t)y, 1, (int32_t)height, slice_color);
            }
            else if (edge == 1)
            {
                _fill(&out, (int32_t)x, (int32_t)(y + offset), (int32_t)width, 1, slice_color);
            }
            else if (edge == 2)
            {
                _fill(&out, (int32_t)(x + width - offset) - 1, (int32_t)y, 1, (int32_t)height, slice_color);
            }
            else
            {
                _fill(&out, (int32_t)x, (int32_t)(y + height - offset) - 1, (int32_t)width, 1, slice_color);
            }
        }
        printf("  %2u,%2u  %-40s %gx%g%s\n", row, column, tools::shown(sprite.name), sprite.region.width, sprite.region.height,
               tools::shown((sprite.slices.left.set || sprite.slices.top.set || sprite.slices.right.set || sprite.slices.bottom.set) ? "  sliced" : ""));
    }
    image_t picture = {.width = out.width, .height = out.height, .pixels = out.pixels};
    bool ok = image_save_png(picture, options.preview_path);
    if (!ok)
    {
        printf("pyco-sheetc: %s\n", tools::shown(error()));
    }
    else
    {
        printf("pyco-sheetc: %s, %u sprite(s) in %u column(s)\n", tools::shown(options.preview_path), sheet.sprites.length, columns);
    }
    shapes::surface_free(&out);
    image_free(&image);
    ui::sheet_free(&sheet);
    return ok;
}

// A numeric option that is a length in an image's pixels: a whole number from `minimum` to a texture's side
// (tools::SHEET_SIDE_MAXIMUM), or refused and said - so no sum of two of them wraps.
static bool _side_option(const char *option, const char *text, size_t length, uint32_t minimum, uint32_t *out)
{
    if (tools::whole_number(text, length, minimum, tools::SHEET_SIDE_MAXIMUM, out))
    {
        return true;
    }
    printf("pyco-sheetc: %s '%s' is not a whole number from %u to %u\n", option, tools::shown_bytes(text, length), minimum, tools::SHEET_SIDE_MAXIMUM);
    return false;
}

int main(int argument_count, char **arguments)
{
    options_t options = {};
    const char *inputs[64];
    uint32_t input_count = 0;
    for (int index = 1; index < argument_count; index++)
    {
        const char *argument = arguments[index];
        if (strcmp(argument, "--import") == 0 && index + 2 < argument_count)
        {
            options.import_kind = arguments[++index];
            options.import_path = arguments[++index];
        }
        else if (strcmp(argument, "--out") == 0 && index + 1 < argument_count)
        {
            options.output_path = arguments[++index];
        }
        else if (strcmp(argument, "--name") == 0 && index + 1 < argument_count)
        {
            options.sheet_name = arguments[++index];
        }
        else if (strcmp(argument, "--image") == 0 && index + 1 < argument_count)
        {
            options.image_path = arguments[++index];
        }
        else if (strcmp(argument, "--pixel-scale") == 0 && index + 1 < argument_count)
        {
            string_to_float32(arguments[++index], &options.pixel_scale);
        }
        else if (strcmp(argument, "--tile") == 0 && index + 1 < argument_count)
        {
            // W or WxH, each a side: a cell larger than a texture's side cuts nothing a sheet could hold. Each part is
            // read in place, whatever its length, so a refusal always says which (its second read's L2).
            const char *tile = arguments[++index];
            const char *by = strchr(tile, 'x');
            size_t width_length = by ? (size_t)(by - tile) : strlen(tile);
            const char *height = by ? by + 1 : tile;
            size_t height_length = by ? strlen(by + 1) : width_length;
            if (!_side_option("--tile", tile, width_length, 1, &options.tile_width) || !_side_option("--tile", height, height_length, 1, &options.tile_height))
            {
                return 1;
            }
        }
        else if (strcmp(argument, "--spacing") == 0 && index + 1 < argument_count)
        {
            index++;
            if (!_side_option("--spacing", arguments[index], strlen(arguments[index]), 0, &options.spacing))
            {
                return 1;
            }
        }
        else if (strcmp(argument, "--margin") == 0 && index + 1 < argument_count)
        {
            index++;
            if (!_side_option("--margin", arguments[index], strlen(arguments[index]), 0, &options.margin))
            {
                return 1;
            }
        }
        else if (strcmp(argument, "--prefix") == 0 && index + 1 < argument_count)
        {
            options.prefix = arguments[++index];
        }
        else if (strcmp(argument, "--check") == 0)
        {
            options.check = true;
        }
        else if (strcmp(argument, "--sheet") == 0 && index + 1 < argument_count)
        {
            options.preview_path = arguments[++index];
        }
        else if (strcmp(argument, "--size") == 0 && index + 1 < argument_count)
        {
            if (!tools::whole_number(arguments[++index], 1, tools::SIZE_MAXIMUM, &options.size))
            {
                printf("pyco-sheetc: --size '%s' is not a whole number from 1 to %u\n", tools::shown(arguments[index]), tools::SIZE_MAXIMUM);
                return 1;
            }
        }
        else if (strcmp(argument, "--columns") == 0 && index + 1 < argument_count)
        {
            // A whole number of at least 1; how many a preview can hold is the side rule's (`_preview`).
            if (!tools::whole_number(arguments[++index], 1, UINT32_MAX, &options.columns))
            {
                printf("pyco-sheetc: --columns '%s' is not a whole number of at least 1\n", tools::shown(arguments[index]));
                return 1;
            }
        }
        else if (argument[0] != '-' && input_count < PYCO_COUNT_OF(inputs))
        {
            inputs[input_count++] = argument;
        }
        else
        {
            printf("pyco-sheetc: unknown option '%s'\n", tools::shown(argument));
            return 1;
        }
    }
    if (!options.import_path && !options.check && !options.preview_path)
    {
        printf("pyco-sheetc - sprite sheet documents\n"
               "  pyco-sheetc --import kenney <spritesheet.xml> --out <sheet.pdoc> [--name <name>] [--image <path>] [--pixel-scale N]\n"
               "  pyco-sheetc --import grid <tilemap.png> --out <sheet.pdoc> --tile W[xH] [--spacing N] [--margin N] [--prefix <name>] [--name <name>] [--image <path>]\n"
               "  pyco-sheetc --check <sheet.pdoc>...\n"
               "  pyco-sheetc --sheet <out.png> [--size N] [--columns N] <sheet.pdoc>\n");
        return 1;
    }
    application::init();
    allocator_t *allocator = allocator_default();
    bool ok = true;
    if (options.import_path)
    {
        ok = _import(options, allocator);
    }
    if (ok && options.check)
    {
        for (uint32_t index = 0; index < input_count; index++)
        {
            ok = _check(inputs[index], allocator) && ok;
        }
    }
    if (ok && options.preview_path)
    {
        if (!input_count)
        {
            printf("pyco-sheetc: --sheet needs a document to draw\n");
            ok = false;
        }
        else
        {
            ok = _preview(options, inputs[0], allocator);
        }
    }
    application::shutdown();
    return ok ? 0 : 1;
}
