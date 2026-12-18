// pyco-svgc - compiles SVG files into pyco base icon data.
//
// Drives libpyco-svg. For now: checks that files parse and, with --png, rasterises them
// so a change to the parser or the rasteriser can be looked at rather than trusted.
//
//   pyco-svgc --header <out.h> [--namespace <name>] [--list <file> [--root <dir>]] <file-or-directory>...
//   pyco-svgc --check <file-or-directory>...
//   pyco-svgc --png <directory> --size N <file-or-directory>...
//
// The generated header carries the figures as constants and needs pyco_base.h for the types
// alone - an app that only draws baked icons never links libpyco-svg.

#include "pyco_svg.h"
#include "../generated_text.h"
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

using namespace pyco;

struct options_t
{
    const char *header_path;      // emit a generated header
    const char *list_path;        // a file of icon names, one per line, # comments
    const char *root;             // what a name in the list is resolved against
    const char *header_namespace; // 0 -> derived from the header's file name
    bool check;
    const char *png_directory;
    const char *sheet_path; // every input tiled into one image, for reviewing a set at a glance
    uint32_t size;
    uint32_t columns;
    bool quiet;
};

// One baked icon on its way into the header: the identifier it gets, the name it is looked
// up by, and its encoded bytes.
struct baked_t
{
    char identifier[128];
    char name[128];
    list_t<uint8_t> bytes;
    const char *source;
};
static list_t<baked_t> g_baked;

// The contact sheet is accumulated as inputs are walked, then written once at the end.
struct sheet_t
{
    list_t<shapes::mask_t> tiles;
    allocator_t *allocator;
    bool refused; // a tile would pass a sheet's side: said once, nothing more drawn, and no sheet written
};
static sheet_t g_sheet;

static uint32_t g_files;
static uint32_t g_failures;

constexpr uint32_t SHEET_PADDING = 8;

// **The side rule**: a sheet of `tiles` icons, both sides in 64 bits - in 32 bits a large --columns
// wrapped the width to a few pixels, and the tiles were written far past the block made for it.
static void _sheet_size(uint32_t tiles, const options_t &options, uint64_t *wide, uint64_t *tall)
{
    uint64_t columns = options.columns ? options.columns : 16;
    uint64_t rows = ((uint64_t)tiles + columns - 1) / columns;
    uint64_t cell = (uint64_t)options.size + SHEET_PADDING;
    *wide = columns * cell + SHEET_PADDING;
    *tall = rows * cell + SHEET_PADDING;
}

// Whether the sheet can take one more tile: a side past a texture's (tools::SHEET_SIDE_MAXIMUM) is refused, said once
// with the sizes, before that tile is drawn.
static bool _sheet_fits(const options_t &options)
{
    uint64_t wide = 0;
    uint64_t tall = 0;
    _sheet_size(g_sheet.tiles.length + 1, options, &wide, &tall);
    if (wide <= tools::SHEET_SIDE_MAXIMUM && tall <= tools::SHEET_SIDE_MAXIMUM)
    {
        return true;
    }
    fprintf(stderr, "pyco-svgc: %s: a %llu x %llu sheet is past a sheet's side of %u - fewer --columns, a smaller --size or fewer icons\n",
            tools::shown(options.sheet_path), (unsigned long long)wide, (unsigned long long)tall, tools::SHEET_SIDE_MAXIMUM);
    g_sheet.refused = true;
    g_failures++;
    return false;
}

// "arrow-up.svg" -> the name "arrow-up" it is looked up by, and the identifier "arrow_up"
// the enum uses.
static void _derive_names(const char *path, char *name, size_t name_size, char *identifier, size_t identifier_size)
{
    const char *base = strrchr(path, '/');
    base = base ? base + 1 : path;
    snprintf(name, name_size, "%s", base);
    char *extension = strrchr(name, '.');
    if (extension && strcmp(extension, ".svg") == 0)
    {
        *extension = 0;
    }
    uint32_t out = 0;
    for (uint32_t index = 0; name[index] && out + 1 < identifier_size; ++index)
    {
        char character = name[index];
        if (character >= 'A' && character <= 'Z')
        {
            character = (char)(character - 'A' + 'a');
        }
        bool alphanumeric = (character >= 'a' && character <= 'z') || (character >= '0' && character <= '9');
        if (!alphanumeric && out > 0 && identifier[out - 1] == '_')
        {
            continue; // a run of `_` one: `__` is the implementation's ("--func--" would be __func__)
        }
        identifier[out++] = alphanumeric ? character : '_';
    }
    identifier[out] = 0;
    if (identifier[0] >= '0' && identifier[0] <= '9')
    {
        memmove(identifier + 1, identifier, strlen(identifier) + 1);
        identifier[0] = '_';
    }
    if (tools::is_keyword(identifier)) // Tabler alone has three: explicit, switch and template
    {
        size_t length = strlen(identifier);
        if (length + 2 < identifier_size)
        {
            identifier[length] = '_';
            identifier[length + 1] = 0;
        }
    }
}

static void _bake(const shapes::figure_t &figure, const char *path, allocator_t *allocator)
{
    baked_t entry = {};
    _derive_names(path, entry.name, sizeof(entry.name), entry.identifier, sizeof(entry.identifier));
    if (!entry.name[0])
    {
        fprintf(stderr, "pyco-svgc: %s: a file named exactly .svg has no name to look it up by\n", tools::shown(path));
        g_failures++;
        return;
    }
    entry.source = path;
    list_init(&entry.bytes, allocator);
    if (!shapes::encode(&entry.bytes, figure))
    {
        fprintf(stderr, "%s: %s\n", tools::shown(path), tools::shown(error()));
        g_failures++;
        list_free(&entry.bytes);
        return;
    }
    list_push(&g_baked, entry);
}

static int _compare_baked(const void *first, const void *second)
{
    return strcmp(((const baked_t *)first)->name, ((const baked_t *)second)->name);
}

static int _compare_identifiers(const void *first, const void *second)
{
    return strcmp((*(const baked_t *const *)first)->identifier, (*(const baked_t *const *)second)->identifier);
}

// What the header is built from: printf into a growing array. A room refused latches: nothing more is
// appended, and the header is not written.
static bool g_text_refused;
static void _append(list_t<char> *text, const char *format, ...) PYCO_PRINTF_LIKE(2, 3);
static void _append(list_t<char> *text, const char *format, ...)
{
    va_list arguments;
    va_start(arguments, format);
    va_list copy;
    va_copy(copy, arguments);
    int length = vsnprintf(nullptr, 0, format, copy);
    va_end(copy);
    if (length > 0 && !g_text_refused)
    {
        if (list_reserve_more(text, (uint32_t)length + 1))
        {
            vsnprintf(text->data + text->length, (size_t)length + 1, format, arguments);
            text->length += (uint32_t)length;
        }
        else
        {
            g_text_refused = true;
        }
    }
    va_end(arguments);
}

static void _write_header(const options_t &options)
{
    if (g_baked.length == 0)
    {
        fprintf(stderr, "pyco-svgc: nothing to write to %s\n", tools::shown(options.header_path));
        g_failures++;
        return;
    }
    // Sorted by name, so the set's own binary search works and the enum reads in order.
    qsort(g_baked.data, g_baked.length, sizeof(baked_t), _compare_baked);
    for (uint32_t index = 1; index < g_baked.length; ++index)
    {
        if (strcmp(g_baked.data[index - 1].name, g_baked.data[index].name) == 0)
        {
            fprintf(stderr, "pyco-svgc: two inputs are both called \"%s\":\n  %s\n  %s\n", tools::shown(g_baked.data[index].name),
                    tools::shown(g_baked.data[index - 1].source), tools::shown(g_baked.data[index].source));
            g_failures++;
            return;
        }
    }
    // **Two names that make one identifier are refused**: "arrow-up" and "arrow_up", or "Arrow" and
    // "arrow", would be two enumerators of one name - a header that does not compile in the app. Said with both names.
    const baked_t **by_identifier = allocate_array<const baked_t *>(allocator_default(), g_baked.length);
    if (!by_identifier)
    {
        fprintf(stderr, "pyco-svgc: the room to check the identifiers was refused: %s is not written\n", tools::shown(options.header_path));
        g_failures++;
        return;
    }
    for (uint32_t index = 0; index < g_baked.length; ++index)
    {
        by_identifier[index] = &g_baked.data[index];
    }
    qsort(by_identifier, g_baked.length, sizeof(const baked_t *), _compare_identifiers);
    bool collided = false;
    for (uint32_t index = 1; index < g_baked.length; ++index)
    {
        if (strcmp(by_identifier[index - 1]->identifier, by_identifier[index]->identifier) == 0)
        {
            fprintf(stderr, "pyco-svgc: \"%s\" and \"%s\" both make the identifier %s: rename one\n", tools::shown(by_identifier[index - 1]->name),
                    tools::shown(by_identifier[index]->name), tools::shown(by_identifier[index]->identifier));
            collided = true;
        }
    }
    free(allocator_default(), by_identifier, sizeof(const baked_t *) * g_baked.length);
    if (collided)
    {
        g_failures++;
        return;
    }

    char space[128];
    if (options.header_namespace)
    {
        // **The namespace is an identifier as given, or refused**: written into the header, anything else
        // is code there. Never mapped: the app writes the name it uses.
        if (!tools::namespace_valid(options.header_namespace) || strlen(options.header_namespace) >= sizeof(space))
        {
            fprintf(stderr, "pyco-svgc: the namespace \"%s\" is no C++ namespace (identifiers of [A-Za-z_][A-Za-z0-9_]*, none a keyword or holding __, joined by ::, under %u bytes): give one with --namespace\n",
                    tools::shown(options.header_namespace), (uint32_t)sizeof(space));
            g_failures++;
            return;
        }
        snprintf(space, sizeof(space), "%s", options.header_namespace);
    }
    else
    {
        char identifier[128];
        char name[128];
        _derive_names(options.header_path, name, sizeof(name), identifier, sizeof(identifier));
        char *dot = strrchr(identifier, '_');
        PYCO_UNUSED(dot);
        snprintf(space, sizeof(space), "%s", identifier);
    }

    // Built in memory and written as one save, so a failed run leaves the header it had - the way
    // pyco-shaderc writes its own.
    list_t<char> text = {};
    list_init(&text, allocator_default());

    _append(&text, "// generated by pyco-svgc from %u SVG file(s). Do not edit.\n", g_baked.length);
    _append(&text, "#pragma once\n");
    _append(&text, "#include \"pyco_base.h\" // types only; no link against libpyco-svg needed\n\n");
    _append(&text, "namespace %s\n{\n", space);
    _append(&text, "    // The value of an icon is its index in the set, so it indexes DATA through\n");
    _append(&text, "    // OFFSETS and names it through NAMES with no lookup at all.\n");
    _append(&text, "    enum class icon_t : uint32_t\n    {\n");
    for (uint32_t index = 0; index < g_baked.length; ++index)
    {
        _append(&text, "        %s = %u,\n", g_baked.data[index].identifier, index);
    }
    _append(&text, "    };\n\n");
    _append(&text, "    constexpr uint32_t COUNT = %u;\n\n", g_baked.length);

    // inline constexpr, so several translation units may include this header and the data
    // still exists once in the binary.
    _append(&text, "    inline constexpr uint8_t DATA[] = {\n       ");
    uint32_t column = 0;
    uint32_t total = 0;
    for (uint32_t index = 0; index < g_baked.length; ++index)
    {
        const list_t<uint8_t> &bytes = g_baked.data[index].bytes;
        for (uint32_t byte = 0; byte < bytes.length; ++byte)
        {
            _append(&text, " %u,", bytes.data[byte]);
            total++;
            if (++column == 20)
            {
                _append(&text, "\n       ");
                column = 0;
            }
        }
    }
    _append(&text, "\n    };\n\n");

    _append(&text, "    inline constexpr uint32_t OFFSETS[] = {\n       ");
    uint32_t offset = 0;
    column = 0;
    for (uint32_t index = 0; index < g_baked.length; ++index)
    {
        _append(&text, " %u,", offset);
        offset += g_baked.data[index].bytes.length;
        if (++column == 12)
        {
            _append(&text, "\n       ");
            column = 0;
        }
    }
    _append(&text, " %u,\n    };\n\n", offset);

    _append(&text, "    inline constexpr const char *NAMES[] = {\n");
    // Each name a literal through the tools' one writer: a file's name holds any byte but '/' and NUL.
    for (uint32_t index = 0; index < g_baked.length; ++index)
    {
        _append(&text, "        \"");
        g_text_refused = g_text_refused || !tools::literal_append(&text, g_baked.data[index].name, strlen(g_baked.data[index].name));
        _append(&text, "\",\n");
    }
    _append(&text, "    };\n\n");

    _append(&text, "    inline pyco::shapes::figure_set_t set()\n    {\n");
    _append(&text, "        return {DATA, sizeof(DATA), OFFSETS, NAMES, COUNT};\n    }\n");
    _append(&text, "}\n");
    if (g_text_refused)
    {
        list_free(&text);
        fprintf(stderr, "pyco-svgc: the room to build %s was refused: it is not written\n", tools::shown(options.header_path));
        g_failures++;
        return;
    }
    bool written = filesystem::write(options.header_path, text.data ? text.data : "", text.length);
    list_free(&text);
    if (!written)
    {
        fprintf(stderr, "pyco-svgc: cannot write %s: %s\n", tools::shown(options.header_path), tools::shown(error()));
        g_failures++;
        return;
    }

    printf("pyco-svgc: %s, namespace %s, %u icon(s), %u bytes of figure data\n",
           tools::shown(options.header_path), tools::shown(space), g_baked.length, total);
}

static void _write_png(const shapes::figure_t &figure, const char *name, const options_t &options, allocator_t *allocator)
{
    // **Every failure is said and counted**: a save that failed - a folder that is not there, a path
    // the system refuses - once went unsaid, and the run answered 0 with no PNG written.
    shapes::mask_t mask = {};
    image_t image = {};
    image.width = options.size;
    image.height = options.size;
    image.allocator = allocator;
    if (!shapes::mask_init(&mask, allocator, options.size, options.size) || !shapes::rasterize(&mask, figure, shapes::fit(figure, options.size, options.size), allocator) ||
        !(image.pixels = (uint8_t *)allocate(allocator, (size_t)options.size * options.size * 4, DEFAULT_ALIGNMENT)))
    {
        fprintf(stderr, "pyco-svgc: %s: %s\n", tools::shown(name), tools::shown(error()));
        g_failures++;
        shapes::mask_free(&mask);
        return;
    }
    for (uint32_t index = 0; index < options.size * options.size; ++index) // SIZE_MAXIMUM squared, times four, is far inside 32 bits
    {
        uint8_t coverage = mask.coverage[index];
        image.pixels[index * 4 + 0] = (uint8_t)(24 + (232 - 24) * coverage / 255);
        image.pixels[index * 4 + 1] = (uint8_t)(24 + (232 - 24) * coverage / 255);
        image.pixels[index * 4 + 2] = (uint8_t)(28 + (236 - 28) * coverage / 255);
        image.pixels[index * 4 + 3] = 255;
    }
    // `<png directory>/<stem>.png`, joined whole by the path helpers: the platform's separator, never a
    // fixed buffer that cut a long path.
    string_t stem = filesystem::path_stem(string(name));
    char *file = string_format(allocator, "%.*s.png", (int)stem.length, stem.data);
    char *path = file ? filesystem::path_join(allocator, string(options.png_directory), string(file)) : nullptr;
    if (!path || !image_save_png(image, path))
    {
        fprintf(stderr, "pyco-svgc: %s: %s\n", tools::shown(path ? path : name), tools::shown(error()));
        g_failures++;
    }
    if (file)
    {
        free(allocator, file, strlen(file) + 1);
    }
    if (path)
    {
        free(allocator, path, strlen(path) + 1);
    }
    free(allocator, image.pixels, (size_t)options.size * options.size * 4);
    shapes::mask_free(&mask);
}

// One figure loaded or parsed, `path` its name in every message: baked, tiled, written as a PNG or described.
static void _process_result(svg::result_t &result, const char *path, const options_t &options, allocator_t *allocator)
{
    if (!result.ok)
    {
        g_failures++;
        tools::print_lines(stderr, result.messages);
    }
    else if (options.header_path)
    {
        _bake(result.figure, path, allocator);
    }
    else if (options.sheet_path)
    {
        shapes::mask_t mask = {};
        if (g_sheet.refused || !_sheet_fits(options))
        {
            // past a sheet's side: said once by `_sheet_fits`, nothing more drawn
        }
        else if (shapes::mask_init(&mask, allocator, options.size, options.size) &&
                 shapes::rasterize(&mask, result.figure, shapes::fit(result.figure, options.size, options.size), allocator) && list_push(&g_sheet.tiles, mask))
        {
            // kept for the sheet, freed with it
        }
        else
        {
            fprintf(stderr, "pyco-svgc: %s: %s\n", tools::shown(path), tools::shown(error()));
            g_failures++;
            shapes::mask_free(&mask);
        }
    }
    else if (options.png_directory)
    {
        _write_png(result.figure, path, options, allocator);
    }
    else if (!options.quiet)
    {
        printf("%s: %u path(s), %u paint(s), %g x %g\n", tools::shown(path), result.figure.paths.length, result.figure.paints.length,
               (float64_t)result.figure.size.x, (float64_t)result.figure.size.y);
    }
}

// A file named on the command line, or walked in a folder named there: the developer's own word, read as given.
static void _process_file(const char *path, const options_t &options, allocator_t *allocator)
{
    g_files++;
    svg::result_t result = svg::load(path, allocator);
    _process_result(result, path, options, allocator);
    svg::free(&result);
}

// A list line's file (`<line>.svg` under the root): **read beneath the root through no link** (
// filesystem::read_beneath) - a link on the way, a FIFO or a folder is refused, said with the line's number, and nothing
// is read for it; a list line is never walked.
struct listed_t
{
    char *name; // `<line>.svg`, owned
    uint32_t line_number;
};

static void _list_line_refused(const char *list_path, uint32_t line_number, const char *line, const char *why);

static void _process_listed(const char *list_path, const char *root, const listed_t &listed, const options_t &options, allocator_t *allocator)
{
    void *bytes = nullptr;
    size_t size = 0;
    if (!filesystem::read_beneath(allocator, root, listed.name, &bytes, &size, UINT32_MAX - 1)) // svg::load's own maximum
    {
        _list_line_refused(list_path, listed.line_number, listed.name, error());
        return;
    }
    g_files++;
    char *path = filesystem::path_join(allocator, string(root), string(listed.name)); // its name in messages, as svg::load gave it
    svg::result_t result = svg::parse({.source = (const char *)bytes, .length = size, .name = path ? path : listed.name, .allocator = allocator});
    _process_result(result, path ? path : listed.name, options, allocator);
    svg::free(&result);
    if (path)
    {
        free(allocator, path, strlen(path) + 1);
    }
    free(allocator, bytes, size + 1);
}

static uint32_t g_links; // symbolic links met in a folder and not followed: said once a run

// A path named on the command line: a file, or a folder walked for its .svg files. **The folder is walked by pyco base's
// own walk**, so its rule is the library's, in one place: a symbolic link in it - to a folder or to a
// file - is handed back and never followed, so no folder loops and no file outside it is read; each path is the
// walk's, relative to the folder, joined to it whole. The folder named is the developer's own word, opened as given.
static void _process(const char *path, const options_t &options, allocator_t *allocator)
{
    filesystem::path_info_t info = {};
    if (!filesystem::info(path, &info))
    {
        // A path that is not there is a miss, not a failure, so filesystem leaves error()
        // alone - saying so here beats printing an empty reason.
        fprintf(stderr, "pyco-svgc: %s: no such file or directory\n", tools::shown(path));
        g_failures++;
        return;
    }
    if (info.kind != filesystem::path_kind_t::directory)
    {
        _process_file(path, options, allocator);
        return;
    }
    filesystem::walk_t walk = {};
    if (!filesystem::open(allocator, {.root = path}, &walk))
    {
        fprintf(stderr, "%s: %s\n", tools::shown(path), tools::shown(error()));
        g_failures++;
        return;
    }
    filesystem::walk_entry_t entry = {};
    for (filesystem::walk_state_t state = filesystem::next(&walk, &entry); state != filesystem::walk_state_t::done; state = filesystem::next(&walk, &entry))
    {
        if (state == filesystem::walk_state_t::failed)
        {
            fprintf(stderr, "%s: %s\n", tools::shown(path), tools::shown(error()));
            g_failures++;
            break;
        }
        // Counted to be said; whether it is followed is the walk's rule alone (follow_links off): one it does not follow
        // comes back `other`, and the kind below passes it over.
        g_links += entry.is_link ? 1 : 0;
        if (entry.unreadable)
        {
            fprintf(stderr, "pyco-svgc: %s: a folder in it could not be read\n", tools::shown(path));
            g_failures++;
            continue;
        }
        // The name's last four bytes, `.svg` as written: svgc's rule has always been case-sensitive, where
        // path_has_extension's is not.
        if (entry.kind != filesystem::path_kind_t::file || entry.path.length < 4 || memcmp(entry.path.data + entry.path.length - 4, ".svg", 4) != 0)
        {
            continue;
        }
        char *child = filesystem::path_join(allocator, string(path), entry.path);
        if (!child)
        {
            fprintf(stderr, "pyco-svgc: %s\n", tools::shown(error()));
            g_failures++;
            break;
        }
        _process_file(child, options, allocator);
        free(allocator, child, strlen(child) + 1);
    }
    filesystem::close(&walk);
}

static void _write_sheet(const options_t &options, allocator_t *allocator)
{
    if (g_sheet.tiles.length == 0 || g_sheet.refused) // refused: said once already, and no sheet of part of the icons is written
    {
        return;
    }
    // Both sides by the side rule's own arithmetic (`_sheet_size`), each at most a texture's side - so every tile
    // below lands inside the block.
    uint64_t wide = 0;
    uint64_t tall = 0;
    _sheet_size(g_sheet.tiles.length, options, &wide, &tall);
    uint32_t columns = options.columns ? options.columns : 16;
    uint32_t cell = options.size + SHEET_PADDING;
    image_t image = {};
    image.width = (uint32_t)wide;
    image.height = (uint32_t)tall;
    image.allocator = allocator;
    size_t bytes = (size_t)image.width * image.height * 4;
    image.pixels = (uint8_t *)allocate(allocator, bytes, DEFAULT_ALIGNMENT);
    if (!image.pixels)
    {
        fprintf(stderr, "pyco-svgc: %s: %s\n", tools::shown(options.sheet_path), tools::shown(error()));
        g_failures++;
        return;
    }
    for (size_t index = 0; index < (size_t)image.width * image.height; ++index)
    {
        image.pixels[index * 4 + 0] = 24;
        image.pixels[index * 4 + 1] = 24;
        image.pixels[index * 4 + 2] = 28;
        image.pixels[index * 4 + 3] = 255;
    }
    for (uint32_t index = 0; index < g_sheet.tiles.length; ++index)
    {
        const shapes::mask_t &mask = g_sheet.tiles.data[index];
        uint32_t origin_x = SHEET_PADDING + (index % columns) * cell;
        uint32_t origin_y = SHEET_PADDING + (index / columns) * cell;
        for (uint32_t row = 0; row < mask.height; ++row)
        {
            for (uint32_t column = 0; column < mask.width; ++column)
            {
                uint8_t coverage = mask.coverage[row * mask.width + column];
                size_t destination = ((size_t)(origin_y + row) * image.width + origin_x + column) * 4;
                image.pixels[destination + 0] = (uint8_t)(24 + (232 - 24) * coverage / 255);
                image.pixels[destination + 1] = (uint8_t)(24 + (232 - 24) * coverage / 255);
                image.pixels[destination + 2] = (uint8_t)(28 + (236 - 28) * coverage / 255);
            }
        }
    }
    if (!image_save_png(image, options.sheet_path))
    {
        fprintf(stderr, "pyco-svgc: %s: %s\n", tools::shown(options.sheet_path), tools::shown(error()));
        g_failures++;
    }
    free(allocator, image.pixels, bytes);
}

// A list line refused: said with its line number, counted, and nothing read for it.
static void _list_line_refused(const char *list_path, uint32_t line_number, const char *line, const char *why)
{
    fprintf(stderr, "pyco-svgc: %s:%u: '%s' %s\n", tools::shown(list_path), line_number, tools::shown(line), why);
    g_failures++;
}

int main(int argument_count, char **arguments)
{
    options_t options = {};
    options.size = 64;
    allocator_t *allocator = allocator_default();
    // **Every input is kept**: a fixed 4,096 dropped the names past it without a word, and a header
    // then lacked icons its list named. The arguments' own strings, and the list's joined paths, owned below.
    list_t<const char *> inputs = {};
    list_init(&inputs, allocator);
    list_t<listed_t> listed = {}; // the list's lines, each read beneath `list_root` after the arguments
    list_init(&listed, allocator);
    char *list_root = nullptr;

    for (int index = 1; index < argument_count; ++index)
    {
        const char *argument = arguments[index];
        if (strcmp(argument, "--check") == 0)
        {
            options.check = true;
            options.quiet = true;
        }
        else if (strcmp(argument, "--png") == 0 && index + 1 < argument_count)
        {
            options.png_directory = arguments[++index];
        }
        else if (strcmp(argument, "--header") == 0 && index + 1 < argument_count)
        {
            options.header_path = arguments[++index];
            options.quiet = true;
        }
        else if (strcmp(argument, "--list") == 0 && index + 1 < argument_count)
        {
            options.list_path = arguments[++index];
            options.quiet = true;
        }
        else if (strcmp(argument, "--root") == 0 && index + 1 < argument_count)
        {
            options.root = arguments[++index];
        }
        else if (strcmp(argument, "--namespace") == 0 && index + 1 < argument_count)
        {
            options.header_namespace = arguments[++index];
        }
        else if (strcmp(argument, "--sheet") == 0 && index + 1 < argument_count)
        {
            options.sheet_path = arguments[++index];
            options.quiet = true;
        }
        else if (strcmp(argument, "--columns") == 0 && index + 1 < argument_count)
        {
            // A whole number of at least 1; how many a sheet can hold is the side rule's (`_sheet_fits`).
            if (!tools::whole_number(arguments[++index], 1, UINT32_MAX, &options.columns))
            {
                fprintf(stderr, "pyco-svgc: --columns '%s' is not a whole number of at least 1\n", tools::shown(arguments[index]));
                return 2;
            }
        }
        else if (strcmp(argument, "--size") == 0 && index + 1 < argument_count)
        {
            if (!tools::whole_number(arguments[++index], 1, tools::SIZE_MAXIMUM, &options.size))
            {
                fprintf(stderr, "pyco-svgc: --size '%s' is not a whole number from 1 to %u\n", tools::shown(arguments[index]), tools::SIZE_MAXIMUM);
                return 2;
            }
        }
        else if (argument[0] == '-')
        {
            fprintf(stderr, "pyco-svgc: unknown option '%s'\n", tools::shown(argument));
            return 2;
        }
        else if (!list_push(&inputs, (const char *)argument))
        {
            fprintf(stderr, "pyco-svgc: %s\n", tools::shown(error()));
            return 1;
        }
    }
    if (inputs.length == 0 && !options.list_path)
    {
        fprintf(stderr, "usage: pyco-svgc [--header <out.h>] [--namespace <name>] [--check] [--png <directory>] [--sheet <file.png>] [--size N] [--columns N] <file-or-directory>...\n");
        return 2;
    }

    list_init(&g_sheet.tiles, allocator);
    list_init(&g_baked, allocator);

    // A list file is read here rather than expanded by whoever invokes the tool: a build
    // system that expands it does so when it configures, so editing the list would quietly
    // bake the old one until the next reconfigure.
    //
    // **A line is a name inside the root**: the tools' one lexical rule (`name_inside`) - relative,
    // no `..` and no empty component - or it is refused, said with its line number, and nothing is read for it. The
    // root is `--root`, or the list's own folder; the name gets `.svg` and is read beneath the root **through no link**
    // after the arguments (`_process_listed`). An absolute line, one with a `..`, or one through a
    // link named a file the list's author never meant the build to read.
    if (options.list_path)
    {
        char *text = filesystem::read_text(allocator, options.list_path, nullptr, UINT32_MAX - 1); // a list a person writes; its names are string_t, 32 bits
        if (!text)
        {
            fprintf(stderr, "pyco-svgc: %s: %s\n", tools::shown(options.list_path), tools::shown(error()));
            return 1;
        }
        string_t root = options.root ? string(options.root) : filesystem::path_directory(string(options.list_path));
        list_root = root.length ? string_format(allocator, "%.*s", (int)root.length, root.data) : string_format(allocator, "."); // a list in the cwd: its folder is "."
        if (!list_root)
        {
            fprintf(stderr, "pyco-svgc: %s: %s\n", tools::shown(options.list_path), tools::shown(error()));
            free(allocator, text, strlen(text) + 1);
            return 1;
        }
        uint32_t line_number = 0;
        char *cursor = text;
        while (*cursor)
        {
            line_number++;
            char *line = cursor;
            while (*cursor && *cursor != '\n')
            {
                cursor++;
            }
            if (*cursor)
            {
                *cursor++ = 0;
            }
            while (*line == ' ' || *line == '\t' || *line == '\r')
            {
                line++;
            }
            size_t length = strlen(line);
            while (length > 0 && (line[length - 1] == ' ' || line[length - 1] == '\t' || line[length - 1] == '\r'))
            {
                line[--length] = 0;
            }
            if (length == 0 || line[0] == '#')
            {
                continue;
            }
            if (!tools::name_inside(line))
            {
                _list_line_refused(options.list_path, line_number, line, "is not a name inside the root: relative, with no `..` and no empty part");
                continue;
            }
            // Read beneath the root later, whole, never cut: a path past what the system opens is refused by it whole,
            // and said with the line's number - no shorter name is ever read in its place.
            char *named = string_format(allocator, "%s.svg", line);
            if (!named || !list_push(&listed, listed_t{named, line_number}))
            {
                if (named)
                {
                    free(allocator, named, strlen(named) + 1);
                }
                fprintf(stderr, "pyco-svgc: %s: %s\n", tools::shown(options.list_path), tools::shown(error()));
                g_failures++;
                break;
            }
        }
        free(allocator, text, strlen(text) + 1);
    }
    for (uint32_t index = 0; index < inputs.length && !g_sheet.refused; ++index)
    {
        _process(inputs.data[index], options, allocator);
    }
    for (uint32_t index = 0; index < listed.length && !g_sheet.refused; ++index)
    {
        _process_listed(options.list_path, list_root, listed.data[index], options, allocator);
    }
    if (options.sheet_path)
    {
        _write_sheet(options, allocator);
    }
    if (options.header_path && g_failures == 0)
    {
        _write_header(options);
    }
    if (g_links)
    {
        printf("pyco-svgc: %u symbolic link(s) not followed - a folder's links are not icons of its own\n", g_links);
    }
    printf("pyco-svgc: %u file(s), %u failure(s)\n", g_files, g_failures);
    for (uint32_t index = 0; index < listed.length; ++index)
    {
        free(allocator, listed.data[index].name, strlen(listed.data[index].name) + 1);
    }
    list_free(&listed);
    if (list_root)
    {
        free(allocator, list_root, strlen(list_root) + 1);
    }
    list_free(&inputs);
    return g_failures ? 1 : 0;
}
