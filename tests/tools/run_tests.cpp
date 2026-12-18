// pyco-tools-tests - what pyco base's tools write from outside bytes.
//
// A file's name, a path or an argument reaches a header a tool generates and an app compiles: pyco-svgc's icon names,
// pyco-shaderc's label, comment and namespace. Each case makes its inputs with the bytes that once broke out - a
// quote, a backslash, a newline, `??=`, bytes from 0x80 up, a planted declaration - runs the built tool on them as a
// child, and reads back what it wrote:
// - a header is compiled with `-fsyntax-only` by the build's own compiler (PYCO_TOOLS_COMPILER, never a name on PATH)
//   beside a check file whose `static_assert`s hold each expected name as bytes, so a name read back unequal - or a
//   declaration planted among them - fails the compile. Nothing generated here is linked or run;
// - a literal the compiler cannot be asked about (a label assigned at run time) is read back by the case's own reading
//   of a C literal, apart from the tools' writer.
// And the refusals: two names that make one identifier, a namespace that is no identifier, an atlas image outside its
// XML's folder; the walk that follows no link. Then the committed generated headers regenerated, byte for byte.
//
//   build/<preset>/bin/pyco-tools-tests   exit 0 on pass

#include "pyco_base.h"
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "../peak_memory.h"             // the line at exit with the run's peak memory
#include "../../tools/generated_text.h" // the tools' rules, asked alone too

using namespace pyco;

static uint64_t g_checks;
static uint64_t g_failures;

#define CHECK(expression)                                                \
    do                                                                   \
    {                                                                    \
        g_checks++;                                                      \
        if (!(expression))                                               \
        {                                                                \
            g_failures++;                                                \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #expression); \
        }                                                                \
    } while (0)

static char g_scratch[PATH_MAX]; // <preferences>/tools-tests-<pid>, its real path
static process::context_t g_processes;

static void _join(char *path, size_t capacity, const char *directory, const char *name) { snprintf(path, capacity, "%s/%s", directory, name); }

// A program run to its end in the scratch directory, its output and error together into `said` (cut at its capacity):
// -> its exit code, -1 when it could not be run or did not end within `seconds`.
static int32_t _run(const char *const *arguments, uint32_t count, char *said, size_t capacity, float64_t seconds = 60.0)
{
    process::spawn_description_t description = {};
    description.arguments = arguments;
    description.argument_count = count;
    description.directory = g_scratch;
    description.output = process::stream_mode_t::pipe;
    description.error = process::stream_mode_t::merged;
    description.timeout = seconds;
    process::process_t child = process::spawn(g_processes, description);
    if (!handle_is_valid(child.handle))
    {
        return -1;
    }
    size_t taken = 0;
    while (!process::at_end(g_processes, child, process::stream_t::output))
    {
        process::wait_output(g_processes, child, 1.0);
        char chunk[4096];
        for (uint32_t got = process::read(g_processes, child, process::stream_t::output, chunk, sizeof(chunk)); got; got = process::read(g_processes, child, process::stream_t::output, chunk, sizeof(chunk)))
        {
            size_t kept = taken + 1 < capacity ? minimum((size_t)got, capacity - 1 - taken) : 0;
            memcpy(said + taken, chunk, kept);
            taken += kept;
        }
    }
    said[taken] = 0;
    process::exit_t ending = {};
    bool ended = process::wait(g_processes, child, seconds, &ending);
    process::release(g_processes, child);
    return ended && !ending.signal && !ending.timed_out ? ending.code : -1;
}

// The build's own compiler with the build's own flags for pyco base's public headers (the response file CMake wrote),
// `-fsyntax-only` on `source`: -> true when it compiles. What it said is printed when it does not.
static bool _compiles(const char *source)
{
    char flags[PATH_MAX + 2];
    snprintf(flags, sizeof(flags), "@%s", PYCO_TOOLS_FLAGS);
    const char *arguments[] = {PYCO_TOOLS_COMPILER, flags, "-std=c++20", "-fsyntax-only", "-Wall", "-Wextra", "-Wshadow", "-Wno-unused-parameter", "-Wno-missing-field-initializers", "-Wtrigraphs", "-Werror", "-I", g_scratch, source};
    static char said[16384];
    int32_t code = _run(arguments, PYCO_COUNT_OF(arguments), said, sizeof(said));
    if (code != 0)
    {
        printf("%s: the compiler said (exit %d):\n%s\n", source, code, said);
    }
    return code == 0;
}

static const char ICON[] = "<svg xmlns=\"http://www.w3.org/2000/svg\" viewBox=\"0 0 24 24\"><path d=\"M2 2L22 22L2 22Z\"/></svg>\n";

static int _compare_names(const void *first, const void *second) { return strcmp(*(const char *const *)first, *(const char *const *)second); }

// The check file's expected names: each as a byte array, no escaping of the case's own, and a static_assert that the
// header's NAMES[index] holds exactly those bytes and its zero.
static void _expect_names(FILE *file, const char *space, const char **names, uint32_t count)
{
    fprintf(file, "constexpr bool same(const char *text, const unsigned char *bytes)\n{\n    for (; *bytes; text++, bytes++)\n    {\n        if ((unsigned char)*text != *bytes)\n        {\n            return false;\n        }\n    }\n    return *text == 0;\n}\n");
    fprintf(file, "static_assert(%s::COUNT == %u, \"the count\");\n", space, count);
    for (uint32_t index = 0; index < count; index++)
    {
        fprintf(file, "constexpr unsigned char expected_%u[] = {", index);
        for (const char *at = names[index]; *at; at++)
        {
            fprintf(file, "0x%02x, ", (unsigned char)*at);
        }
        fprintf(file, "0};\nstatic_assert(same(%s::NAMES[%u], expected_%u), \"name %u\");\n", space, index, index, index);
    }
}

// **Icon names hold any byte but '/' and NUL, and come back exactly**: a quote, a backslash, a newline,
// `??=`, a tab, a backslash at the end, UTF-8 and a C1 control, and a name that would plant a declaration - written
// into NAMES through the tools' literal writer. The header compiles with -Wtrigraphs -Werror beside the check file, and
// every name reads back byte for byte, the count with them: a planted declaration would split the array.
static void test_svgc_names()
{
    char folder[PATH_MAX];
    _join(folder, sizeof(folder), g_scratch, "names");
    filesystem::make_directory(folder);
    const char *names[] = {"q\"", "b\\", "n\nl", "t\?\?=", "tab\tx", "trail\\", "caf\xc3\xa9", "c1\xc2\x9b", "plain", "a\", nullptr}; int planted_by_name = 1; const char *planted_rest[] = {\""};
    char path[PATH_MAX];
    for (uint32_t index = 0; index < PYCO_COUNT_OF(names); index++)
    {
        char file_name[256];
        snprintf(file_name, sizeof(file_name), "%s.svg", names[index]);
        _join(path, sizeof(path), folder, file_name);
        CHECK(filesystem::write_text(path, ICON));
    }
    char header[PATH_MAX];
    _join(header, sizeof(header), g_scratch, "names.h");
    const char *arguments[] = {PYCO_SVGC, "--header", header, "--namespace", "names_icons", folder};
    char said[8192];
    CHECK(_run(arguments, PYCO_COUNT_OF(arguments), said, sizeof(said)) == 0 && strstr(said, "0 failure(s)"));
    qsort(names, PYCO_COUNT_OF(names), sizeof(names[0]), _compare_names); // the header's order: by name
    char check[PATH_MAX];
    _join(check, sizeof(check), g_scratch, "names_check.cpp");
    FILE *file = fopen(check, "w");
    CHECK(file != nullptr);
    if (file)
    {
        fprintf(file, "#include \"names.h\"\n");
        _expect_names(file, "names_icons", names, PYCO_COUNT_OF(names));
        fclose(file);
        CHECK(_compiles(check));
    }
}

// **Two names that make one identifier are refused**: "arrow-up" and "arrow_up" would be two
// enumerators of one name - shown on main to write that header with exit 0. Said with both names, no header written.
// And a namespace that is no identifier is refused, said with the way out.
static void test_svgc_refusals()
{
    char folder[PATH_MAX];
    _join(folder, sizeof(folder), g_scratch, "collide");
    filesystem::make_directory(folder);
    char path[PATH_MAX];
    _join(path, sizeof(path), folder, "arrow-up.svg");
    CHECK(filesystem::write_text(path, ICON));
    _join(path, sizeof(path), folder, "arrow_up.svg");
    CHECK(filesystem::write_text(path, ICON));
    char header[PATH_MAX];
    _join(header, sizeof(header), g_scratch, "collide.h");
    const char *collide[] = {PYCO_SVGC, "--header", header, "--namespace", "collide_icons", folder};
    char said[8192];
    CHECK(_run(collide, PYCO_COUNT_OF(collide), said, sizeof(said)) != 0 && strstr(said, "\"arrow-up\" and \"arrow_up\" both make the identifier arrow_up") && !filesystem::exists(header));

    _join(path, sizeof(path), folder, "arrow_up.svg");
    CHECK(filesystem::remove(path));
    const char *named[] = {PYCO_SVGC, "--header", header, "--namespace", "a{int planted_namespace = 1;}b", folder};
    CHECK(_run(named, PYCO_COUNT_OF(named), said, sizeof(said)) != 0 && strstr(said, "is no C++ namespace") && strstr(said, "--namespace") && !filesystem::exists(header));
    const char *keyword[] = {PYCO_SVGC, "--header", header, "--namespace", "switch", folder};
    CHECK(_run(keyword, PYCO_COUNT_OF(keyword), said, sizeof(said)) != 0 && strstr(said, "is no C++ namespace") && !filesystem::exists(header));
}

// Whether `link`'s target is inside the suite's scratch: the tripwire before a tool is let near a link a case made.
static bool _inside_scratch(const char *link)
{
    char real[PATH_MAX];
    size_t length = strlen(g_scratch);
    return realpath(link, real) && strncmp(real, g_scratch, length) == 0 && real[length] == '/';
}

// **svgc's walk follows no link**: a folder holding an icon, a folder with another, a link to the folder
// itself - which walked as followed branches without end, shown on main to run to its limit - a link to an icon
// outside it, and one to an icon inside it. Each link absolute, inside the suite's scratch, checked first. The walk
// ends, the two real icons are baked, and the three links are said, not followed.
static void test_svgc_links()
{
    char folder[PATH_MAX];
    _join(folder, sizeof(folder), g_scratch, "linked");
    filesystem::make_directory(folder);
    char path[PATH_MAX];
    _join(path, sizeof(path), folder, "real.svg");
    CHECK(filesystem::write_text(path, ICON));
    _join(path, sizeof(path), folder, "sub");
    filesystem::make_directory(path);
    _join(path, sizeof(path), folder, "sub/inner.svg");
    CHECK(filesystem::write_text(path, ICON));
    char elsewhere[PATH_MAX];
    _join(elsewhere, sizeof(elsewhere), g_scratch, "elsewhere");
    filesystem::make_directory(elsewhere);
    char outside[PATH_MAX];
    _join(outside, sizeof(outside), elsewhere, "outside.svg");
    CHECK(filesystem::write_text(outside, ICON));
    char loop[PATH_MAX];
    _join(loop, sizeof(loop), folder, "loop");
    char link[PATH_MAX];
    _join(link, sizeof(link), folder, "outside.svg");
    char alias[PATH_MAX]; // a link to an icon inside the folder: followed, it would be baked as a third
    _join(alias, sizeof(alias), folder, "alias.svg");
    char real[PATH_MAX];
    _join(real, sizeof(real), folder, "real.svg");
    CHECK(symlink(folder, loop) == 0 && symlink(outside, link) == 0 && symlink(real, alias) == 0);
    bool contained = _inside_scratch(loop) && _inside_scratch(link) && _inside_scratch(alias);
    CHECK(contained);
    if (!contained)
    {
        return; // the tripwire: no tool walks a link this case cannot vouch for
    }
    char header[PATH_MAX];
    _join(header, sizeof(header), g_scratch, "linked.h");
    const char *arguments[] = {PYCO_SVGC, "--header", header, "--namespace", "linked_icons", folder};
    char said[8192];
    CHECK(_run(arguments, PYCO_COUNT_OF(arguments), said, sizeof(said), 20.0) == 0 && strstr(said, "3 symbolic link(s) not followed") && strstr(said, "2 file(s), 0 failure(s)"));
    const char *names[] = {"inner", "real"};
    char check[PATH_MAX];
    _join(check, sizeof(check), g_scratch, "linked_check.cpp");
    FILE *file = fopen(check, "w");
    CHECK(file != nullptr);
    if (file)
    {
        fprintf(file, "#include \"linked.h\"\n");
        _expect_names(file, "linked_icons", names, PYCO_COUNT_OF(names));
        fclose(file);
        CHECK(_compiles(check));
    }
}

// **sheetc reads its atlas image from beside the XML alone**: an `imagePath` beside it is read and the
// sheet written - shown able to succeed - and one that climbs out with `..`, or is absolute, is refused, said, and no
// sheet written, though the image is there to read.
static void test_sheetc_image_beside()
{
    char folder[PATH_MAX];
    _join(folder, sizeof(folder), g_scratch, "atlas");
    filesystem::make_directory(folder);
    image_t image = {};
    image.width = 4;
    image.height = 4;
    image.allocator = allocator_default();
    uint8_t pixels[4 * 4 * 4] = {};
    image.pixels = pixels;
    char path[PATH_MAX];
    _join(path, sizeof(path), folder, "inside.png");
    CHECK(image_save_png(image, path));
    char outside[PATH_MAX];
    _join(outside, sizeof(outside), g_scratch, "outside.png");
    CHECK(image_save_png(image, outside));
    const char *paths[] = {"inside.png", "../outside.png", outside, "sub/../../outside.png"};
    for (uint32_t index = 0; index < PYCO_COUNT_OF(paths); index++)
    {
        char xml[PATH_MAX];
        _join(xml, sizeof(xml), folder, "atlas.xml");
        char text[PATH_MAX + 256];
        snprintf(text, sizeof(text), "<TextureAtlas imagePath=\"%s\">\n<SubTexture name=\"a\" x=\"0\" y=\"0\" width=\"2\" height=\"2\"/>\n</TextureAtlas>\n", paths[index]);
        CHECK(filesystem::write_text(xml, text));
        char out[PATH_MAX];
        _join(out, sizeof(out), g_scratch, "atlas.pdoc");
        filesystem::remove(out);
        const char *arguments[] = {PYCO_SHEETC, "--import", "kenney", xml, "--out", out};
        char said[4096];
        int32_t code = _run(arguments, PYCO_COUNT_OF(arguments), said, sizeof(said));
        if (index == 0)
        {
            CHECK(code == 0 && filesystem::exists(out));
        }
        else
        {
            CHECK(code != 0 && strstr(said, "is not beside it") && !filesystem::exists(out));
        }
    }
}

// **svgc reads a folder's icon from the folder**: a valid `\x.svg` in the folder, and a decoy of the same
// name in the suite's working directory that is no SVG. svgc bakes the folder's - shown on main to read the decoy, its
// join taking `\x` for an absolute path.
static void test_svgc_backslash_name()
{
    char folder[PATH_MAX];
    _join(folder, sizeof(folder), g_scratch, "backslashed");
    filesystem::make_directory(folder);
    char path[PATH_MAX];
    _join(path, sizeof(path), folder, "\\x.svg");
    CHECK(filesystem::write_text(path, ICON));
    char decoy[PATH_MAX];
    _join(decoy, sizeof(decoy), g_scratch, "\\x.svg");
    CHECK(filesystem::write_text(decoy, "not an svg\n"));
    char header[PATH_MAX];
    _join(header, sizeof(header), g_scratch, "backslashed.h");
    const char *arguments[] = {PYCO_SVGC, "--header", header, "--namespace", "backslashed_icons", folder};
    char said[4096];
    CHECK(_run(arguments, PYCO_COUNT_OF(arguments), said, sizeof(said)) == 0 && strstr(said, "1 file(s), 0 failure(s)"));
}

static bool _text_append(list_t<char> *text, const char *bytes)
{
    for (const char *at = bytes; *at; at++)
    {
        if (!list_push(text, *at))
        {
            return false;
        }
    }
    return true;
}

// A folder `name` in the scratch holding `one.svg` (ICON), and `list.txt` beside it naming `one` `count` times after
// `lines` - the list's own folder its root, as no --root is given.
static void _icon_list(const char *name, const char *const *lines, uint32_t line_count, uint32_t count, char *folder, char *list)
{
    _join(folder, PATH_MAX, g_scratch, name);
    filesystem::make_directory(folder);
    char icon[PATH_MAX];
    _join(icon, sizeof(icon), folder, "one.svg");
    CHECK(filesystem::write_text(icon, ICON));
    list_t<char> text = {};
    list_init(&text, allocator_default());
    bool made = true;
    for (uint32_t index = 0; index < line_count; index++)
    {
        made = made && _text_append(&text, lines[index]) && _text_append(&text, "\n");
    }
    for (uint32_t index = 0; index < count; index++)
    {
        made = made && _text_append(&text, "one\n");
    }
    CHECK(made && list_push(&text, '\0'));
    _join(list, PATH_MAX, folder, "list.txt");
    CHECK(filesystem::write_text(list, text.data));
    list_free(&text);
}

// **A sheet past a texture's side is refused, never written past its block** (6.3): ten icons in
// --columns 59652324 at --size 64 - a width of 4,294,967,336 that 32 bits wrapped to 40, a 12,800-byte block the tiles
// were then written far past (asan's report in the tile loop, with the width's 32-bit arithmetic put back). Now refused with the side's words, and no sheet written - the words are this case's catch in
// every build.
static void test_svgc_sheet_wide()
{
    char folder[PATH_MAX];
    char list[PATH_MAX];
    _icon_list("sheet-wide", nullptr, 0, 10, folder, list);
    char sheet[PATH_MAX];
    _join(sheet, sizeof(sheet), g_scratch, "wide.png");
    filesystem::remove(sheet);
    const char *arguments[] = {PYCO_SVGC, "--list", list, "--sheet", sheet, "--columns", "59652324", "--size", "64"};
    char said[8192];
    int32_t code = _run(arguments, PYCO_COUNT_OF(arguments), said, sizeof(said));
    CHECK(code == 1 && strstr(said, "past a sheet's side of 16384") && !filesystem::exists(sheet));
    if (!strstr(said, "past a sheet's side"))
    {
        printf("  svgc_sheet_wide: %d\n%s\n", code, said);
    }
}

// **A sheet's height is held by the same rule**: one column of 8-pixel icons, 1,024 of them - a
// 24 x 16,392 sheet, past 16,384 by its last tile. Refused before that tile is drawn, said, and no sheet written.
static void test_svgc_sheet_tall()
{
    char folder[PATH_MAX];
    char list[PATH_MAX];
    _icon_list("sheet-tall", nullptr, 0, 1024, folder, list);
    char sheet[PATH_MAX];
    _join(sheet, sizeof(sheet), g_scratch, "tall.png");
    filesystem::remove(sheet);
    const char *arguments[] = {PYCO_SVGC, "--list", list, "--sheet", sheet, "--columns", "1", "--size", "8"};
    char said[8192];
    CHECK(_run(arguments, PYCO_COUNT_OF(arguments), said, sizeof(said)) == 1 && strstr(said, "a 24 x 16392 sheet is past a sheet's side of 16384") && !filesystem::exists(sheet));
    // ... and one tile fewer fits: 1,023 icons make a 24 x 16,376 sheet, written.
    _icon_list("sheet-tall-fits", nullptr, 0, 1023, folder, list);
    const char *fits[] = {PYCO_SVGC, "--list", list, "--sheet", sheet, "--columns", "1", "--size", "8"};
    CHECK(_run(fits, PYCO_COUNT_OF(fits), said, sizeof(said)) == 0 && filesystem::exists(sheet));
}

// **A number an option takes is a whole number in its range**: `atoi` took `-1` for UINT32_MAX and
// `12abc` for 12. svgc's --size is 1 to 4096 (4097, the bound's edge, refused), its --columns at least 1; sheetc's
// --size the same, and its --tile, --spacing and --margin up to a texture's side. Each refused with its words.
static void test_tools_numbers_refused()
{
    char folder[PATH_MAX];
    char list[PATH_MAX];
    _icon_list("numbers", nullptr, 0, 1, folder, list);
    char out[PATH_MAX];
    _join(out, sizeof(out), g_scratch, "numbers-png");
    filesystem::make_directory(out);
    struct
    {
        const char *option;
        const char *value;
        const char *words;
    } svgc[] = {
        {"--size", "4097", "--size '4097' is not a whole number from 1 to 4096"},
        {"--size", "0", "--size '0' is not a whole number from 1 to 4096"},
        {"--size", "-1", "--size '-1' is not a whole number from 1 to 4096"},
        {"--size", "12abc", "--size '12abc' is not a whole number from 1 to 4096"},
        {"--columns", "0", "--columns '0' is not a whole number of at least 1"},
        {"--columns", "4294967296", "--columns '4294967296' is not a whole number of at least 1"},
    };
    for (uint32_t index = 0; index < PYCO_COUNT_OF(svgc); index++)
    {
        const char *arguments[] = {PYCO_SVGC, "--png", out, svgc[index].option, svgc[index].value, "--list", list};
        char said[4096];
        int32_t code = _run(arguments, PYCO_COUNT_OF(arguments), said, sizeof(said));
        CHECK(code == 2 && strstr(said, svgc[index].words));
        if (code != 2 || !strstr(said, svgc[index].words))
        {
            printf("  tools_numbers_refused: svgc %s %s: %d\n%s\n", svgc[index].option, svgc[index].value, code, said);
        }
    }
    // At the edge, 4096, a PNG is written: the bound refuses past it and no further.
    const char *edge[] = {PYCO_SVGC, "--png", out, "--size", "4096", "--list", list};
    char said[4096];
    CHECK(_run(edge, PYCO_COUNT_OF(edge), said, sizeof(said)) == 0);
    char written[PATH_MAX];
    _join(written, sizeof(written), out, "one.png");
    CHECK(filesystem::exists(written));
    struct
    {
        const char *const arguments[6];
        const char *words;
    } sheetc[] = {
        {{PYCO_SHEETC, "--import", "grid", written, "--tile", "2147483648x8"}, "--tile '2147483648' is not a whole number from 1 to 16384"},
        {{PYCO_SHEETC, "--import", "grid", written, "--tile", "12345678901234567x8"}, "--tile '12345678901234567' is not a whole number from 1 to 16384"}, // a width of 16 bytes and more: said too (the second read's L2)
        {{PYCO_SHEETC, "--import", "grid", written, "--spacing", "-1"}, "--spacing '-1' is not a whole number from 0 to 16384"},
        {{PYCO_SHEETC, "--import", "grid", written, "--margin", "16385"}, "--margin '16385' is not a whole number from 0 to 16384"},
        {{PYCO_SHEETC, "--sheet", written, "--size", "4097", "x.pdoc"}, "--size '4097' is not a whole number from 1 to 4096"},
        {{PYCO_SHEETC, "--sheet", written, "--columns", "0", "x.pdoc"}, "--columns '0' is not a whole number of at least 1"},
    };
    for (uint32_t index = 0; index < PYCO_COUNT_OF(sheetc); index++)
    {
        int32_t code = _run(sheetc[index].arguments, PYCO_COUNT_OF(sheetc[index].arguments), said, sizeof(said));
        CHECK(code == 1 && strstr(said, sheetc[index].words));
        if (code != 1 || !strstr(said, sheetc[index].words))
        {
            printf("  tools_numbers_refused: sheetc %u: %d\n%s\n", index, code, said);
        }
    }
}

// **A PNG that could not be written is said and counted**: --png names a folder that is not there.
// The run answers 1 and names the PNG's path - shown on main to answer 0 and say nothing, `image_save_png`'s answer
// thrown away.
static void test_svgc_png_save_said()
{
    char folder[PATH_MAX];
    char list[PATH_MAX];
    _icon_list("png-said", nullptr, 0, 1, folder, list);
    char missing[PATH_MAX];
    _join(missing, sizeof(missing), g_scratch, "no-such-folder/deeper");
    const char *arguments[] = {PYCO_SVGC, "--png", missing, "--size", "16", "--list", list};
    char said[4096];
    CHECK(_run(arguments, PYCO_COUNT_OF(arguments), said, sizeof(said)) == 1 && strstr(said, "no-such-folder/deeper/one.png") && strstr(said, "1 file(s), 1 failure(s)"));
}

// **A list line is a name lexically inside the root**: `../outside` (a valid icon beside the list's
// folder, which main baked), `/abs/x` (taken as given on main), `a//b` and `a/` are each refused, said with their line
// numbers, and nothing is read for them; `one`, the one name inside, is read alone - "1 file(s)".
static void test_svgc_list_inside_root()
{
    char outside[PATH_MAX];
    _join(outside, sizeof(outside), g_scratch, "outside.svg");
    CHECK(filesystem::write_text(outside, ICON));
    const char *lines[] = {"../outside", "/abs/x", "a//b", "a/"};
    char folder[PATH_MAX];
    char list[PATH_MAX];
    _icon_list("list-inside", lines, PYCO_COUNT_OF(lines), 1, folder, list);
    const char *arguments[] = {PYCO_SVGC, "--check", "--list", list};
    char said[8192];
    int32_t code = _run(arguments, PYCO_COUNT_OF(arguments), said, sizeof(said));
    CHECK(code == 1 && strstr(said, "list.txt:1: '../outside' is not a name inside the root") && strstr(said, "list.txt:2: '/abs/x' is not a name inside the root") &&
          strstr(said, "list.txt:3: 'a//b' is not a name inside the root") && strstr(said, "list.txt:4: 'a/' is not a name inside the root") && strstr(said, "1 file(s), 4 failure(s)"));
    if (!strstr(said, "1 file(s), 4 failure(s)"))
    {
        printf("  svgc_list_inside_root: %d\n%s\n", code, said);
    }
}

// **Every list line is kept**: 5,000 lines naming one icon are 5,000 files - main kept 4,096 and
// dropped the rest without a word.
static void test_svgc_list_beyond_4096()
{
    char folder[PATH_MAX];
    char list[PATH_MAX];
    _icon_list("list-many", nullptr, 0, 5000, folder, list);
    const char *arguments[] = {PYCO_SVGC, "--check", "--list", list};
    char said[4096];
    CHECK(_run(arguments, PYCO_COUNT_OF(arguments), said, sizeof(said)) == 0 && strstr(said, "5000 file(s), 0 failure(s)"));
}

// **A list line is read beneath its root through no link** (filesystem::read_beneath): the root holds
// `link.svg` (a link to a valid icon beside the root), `pack.svg` (a link to a folder beside it holding `tripwire.svg`),
// `sub` (a link to that folder) and `fifo.svg` (a FIFO). The lines `link`, `pack`, `sub/tripwire` and `fifo` are each
// refused and said with their line numbers, nothing of theirs is read - "0 file(s)" - no header is written, and the
// tripwire's name is in no output. Shown on main to read `link` and `sub/tripwire`, walk `pack`, and hang on `fifo`.
// Every link is absolute and leads inside the suite's scratch, checked before the run.
static void test_svgc_list_no_link()
{
    char outside[PATH_MAX];
    _join(outside, sizeof(outside), g_scratch, "no-link-outside.svg");
    CHECK(filesystem::write_text(outside, ICON));
    char pack[PATH_MAX];
    _join(pack, sizeof(pack), g_scratch, "no-link-pack");
    filesystem::make_directory(pack);
    char tripwire[PATH_MAX];
    _join(tripwire, sizeof(tripwire), pack, "tripwire.svg");
    CHECK(filesystem::write_text(tripwire, ICON));
    char folder[PATH_MAX];
    _join(folder, sizeof(folder), g_scratch, "no-link-root");
    filesystem::make_directory(folder);
    char link[PATH_MAX];
    _join(link, sizeof(link), folder, "link.svg");
    char packed[PATH_MAX];
    _join(packed, sizeof(packed), folder, "pack.svg");
    char sub[PATH_MAX];
    _join(sub, sizeof(sub), folder, "sub");
    char fifo[PATH_MAX];
    _join(fifo, sizeof(fifo), folder, "fifo.svg");
    CHECK(symlink(outside, link) == 0 && symlink(pack, packed) == 0 && symlink(pack, sub) == 0 && mkfifo(fifo, 0644) == 0);
    CHECK(_inside_scratch(link) && _inside_scratch(packed) && _inside_scratch(sub));
    char list[PATH_MAX];
    _join(list, sizeof(list), folder, "list.txt");
    CHECK(filesystem::write_text(list, "link\npack\nsub/tripwire\nfifo\n"));
    char header[PATH_MAX];
    _join(header, sizeof(header), g_scratch, "no_link.h");
    filesystem::remove(header);
    const char *arguments[] = {PYCO_SVGC, "--header", header, "--namespace", "no_link_icons", "--list", list};
    char said[8192];
    int32_t code = _run(arguments, PYCO_COUNT_OF(arguments), said, sizeof(said), 30.0);
    CHECK(code == 1 && strstr(said, "list.txt:1: 'link.svg'") && strstr(said, "list.txt:2: 'pack.svg'") && strstr(said, "list.txt:3: 'sub/tripwire.svg'") &&
          strstr(said, "list.txt:4: 'fifo.svg'") && strstr(said, "a symbolic link on the way, not followed") && strstr(said, "is not a regular file") &&
          strstr(said, "0 file(s), 4 failure(s)") && !strstr(said, "tripwire'") && !filesystem::exists(header));
    if (code != 1 || !strstr(said, "0 file(s), 4 failure(s)"))
    {
        printf("  svgc_list_no_link: %d\n%s\n", code, said);
    }
}

// **sheetc reads an atlas's image beneath the XML's folder through no link**: an imagePath naming a
// link to a valid image beside the folder is refused and said, and no .pdoc is written - shown on main to read it.
static void test_sheetc_image_no_link()
{
    char folder[PATH_MAX];
    _join(folder, sizeof(folder), g_scratch, "atlas-no-link");
    filesystem::make_directory(folder);
    image_t image = {};
    image.width = 4;
    image.height = 4;
    image.allocator = allocator_default();
    uint8_t pixels[4 * 4 * 4] = {};
    image.pixels = pixels;
    char outside[PATH_MAX];
    _join(outside, sizeof(outside), g_scratch, "atlas-no-link-outside.png");
    CHECK(image_save_png(image, outside));
    char link[PATH_MAX];
    _join(link, sizeof(link), folder, "inside.png");
    CHECK(symlink(outside, link) == 0 && _inside_scratch(link));
    char xml[PATH_MAX];
    _join(xml, sizeof(xml), folder, "atlas.xml");
    CHECK(filesystem::write_text(xml, "<TextureAtlas imagePath=\"inside.png\">\n<SubTexture name=\"a\" x=\"0\" y=\"0\" width=\"2\" height=\"2\"/>\n</TextureAtlas>\n"));
    char out[PATH_MAX];
    _join(out, sizeof(out), g_scratch, "atlas-no-link.pdoc");
    filesystem::remove(out);
    const char *arguments[] = {PYCO_SHEETC, "--import", "kenney", xml, "--out", out};
    char said[4096];
    CHECK(_run(arguments, PYCO_COUNT_OF(arguments), said, sizeof(said)) != 0 && strstr(said, "a symbolic link on the way, not followed") && !filesystem::exists(out));
}

// **What a terminal shows as text alone**: no control byte but the newline, no 0x7f, and every byte from 0x80 up part
// of a well-formed UTF-8 sequence that is no C1 control. The case's own reading, apart from the tools' escaper.
static bool _printed_clean(const char *said)
{
    const uint8_t *at = (const uint8_t *)said;
    while (*at)
    {
        uint8_t lead = *at;
        uint32_t length = lead < 0x80 ? 1 : lead >= 0xc2 && lead <= 0xdf ? 2
                                        : lead >= 0xe0 && lead <= 0xef   ? 3
                                        : lead >= 0xf0 && lead <= 0xf4   ? 4
                                                                         : 0;
        if (length == 0 || (lead < 0x20 && lead != '\n') || lead == 0x7f || (lead == 0xc2 && at[1] < 0xa0))
        {
            return false;
        }
        for (uint32_t index = 1; index < length; index++)
        {
            if (at[index] < 0x80 || at[index] > 0xbf)
            {
                return false;
            }
        }
        at += length;
    }
    return true;
}

// **A tool's messages name an input's bytes printable** (the second read's M1): names holding an ESC
// sequence and a C1 control (C2 9B, a CSI) - in svgc's collision words and in its reader's own messages, and in
// sheetc's refusal of an imagePath - come out escaped (`\x1b`, `\xc2\x9b`), and nothing the tools print holds a raw
// control byte but its own newlines.
static void test_tools_print_printable()
{
    char folder[PATH_MAX];
    _join(folder, sizeof(folder), g_scratch, "printed");
    filesystem::make_directory(folder);
    const char *names[] = {"e\x1b[31m-x.svg", "e\x1b[31m_x.svg", "c\xc2\x9b.svg", "c\xc2\x9c.svg"};
    char path[PATH_MAX];
    for (uint32_t index = 0; index < PYCO_COUNT_OF(names); index++)
    {
        _join(path, sizeof(path), folder, names[index]);
        CHECK(filesystem::write_text(path, ICON));
    }
    char header[PATH_MAX];
    _join(header, sizeof(header), g_scratch, "printed.h");
    const char *collide[] = {PYCO_SVGC, "--header", header, "--namespace", "printed_icons", folder};
    char said[8192];
    CHECK(_run(collide, PYCO_COUNT_OF(collide), said, sizeof(said)) != 0 && strstr(said, "e\\x1b[31m-x") && strstr(said, "c\\xc2\\x9b") && _printed_clean(said));

    char broken[PATH_MAX];
    _join(broken, sizeof(broken), g_scratch, "broken");
    filesystem::make_directory(broken);
    _join(path, sizeof(path), broken, "bad\x1b[2J\xc2\x9b.svg");
    CHECK(filesystem::write_text(path, "<svg><path d=\"M\"/>\n"));
    const char *read[] = {PYCO_SVGC, "--check", broken};
    CHECK(_run(read, PYCO_COUNT_OF(read), said, sizeof(said)) != 0 && strstr(said, "bad\\x1b[2J\\xc2\\x9b") && _printed_clean(said));

    char atlas[PATH_MAX];
    _join(atlas, sizeof(atlas), g_scratch, "printed-atlas");
    filesystem::make_directory(atlas);
    char xml[PATH_MAX];
    _join(xml, sizeof(xml), atlas, "atlas.xml");
    CHECK(filesystem::write_text(xml, "<TextureAtlas imagePath=\"../\x1b]0;title\x07\xc2\x9b.png\">\n<SubTexture name=\"a\" x=\"0\" y=\"0\" width=\"2\" height=\"2\"/>\n</TextureAtlas>\n"));
    char out[PATH_MAX];
    _join(out, sizeof(out), g_scratch, "printed.pdoc");
    const char *imported[] = {PYCO_SHEETC, "--import", "kenney", xml, "--out", out};
    CHECK(_run(imported, PYCO_COUNT_OF(imported), said, sizeof(said)) != 0 && strstr(said, "\\x1b]0;title\\x07\\xc2\\x9b") && _printed_clean(said));
}

// **The comment and identifier rules, asked alone** (the second read's M2 and L2): a comment's text
// holds no backslash and no `??` whatever it was given - a backslash before spaces and the line's end is a splice, and
// `??/` one under trigraphs; an identifier refuses `__` anywhere and `_` and an uppercase letter first. And svgc maps
// "--func--" to `_func_`, never the implementation's `__func__`, and refuses a file named exactly ".svg".
static void test_comment_and_identifier_rules()
{
    const char *texts[] = {"a\\  ", "x?\?/", "\\\\", "?\\/", "?\?", "a\\"};
    for (uint32_t index = 0; index < PYCO_COUNT_OF(texts); index++)
    {
        list_t<char> out = {};
        list_init(&out, allocator_default());
        CHECK(tools::comment_append(&out, texts[index], strlen(texts[index])) && !strchr(out.data, '\\') && !strstr(out.data, "??"));
        list_free(&out);
    }
    CHECK(!tools::identifier_valid("__x") && !tools::identifier_valid("a__b") && !tools::identifier_valid("_Upper") && !tools::identifier_valid("switch"));
    CHECK(tools::namespace_valid("pyco::_builtin_icons") && tools::namespace_valid("a") && !tools::namespace_valid("a::") && !tools::namespace_valid("::a") && !tools::namespace_valid("a:::b") &&
          !tools::namespace_valid("a::__b") && !tools::namespace_valid("a{b"));
    CHECK(tools::identifier_valid("_lower") && tools::identifier_valid("ok_1") && tools::identifier_valid("A_b"));

    char folder[PATH_MAX];
    _join(folder, sizeof(folder), g_scratch, "reserved");
    filesystem::make_directory(folder);
    char path[PATH_MAX];
    _join(path, sizeof(path), folder, "--func--.svg");
    CHECK(filesystem::write_text(path, ICON));
    char header[PATH_MAX];
    _join(header, sizeof(header), g_scratch, "reserved.h");
    const char *arguments[] = {PYCO_SVGC, "--header", header, "--namespace", "reserved_icons", folder};
    char said[4096];
    CHECK(_run(arguments, PYCO_COUNT_OF(arguments), said, sizeof(said)) == 0);
    char check[PATH_MAX];
    _join(check, sizeof(check), g_scratch, "reserved_check.cpp");
    CHECK(filesystem::write_text(check, "#include \"reserved.h\"\nstatic_assert((unsigned)reserved_icons::icon_t::_func_ == 0, \"--func-- is _func_\");\n"));
    CHECK(_compiles(check));

    _join(folder, sizeof(folder), g_scratch, "nameless");
    filesystem::make_directory(folder);
    _join(path, sizeof(path), folder, ".svg");
    CHECK(filesystem::write_text(path, ICON));
    _join(header, sizeof(header), g_scratch, "nameless.h");
    const char *nameless[] = {PYCO_SVGC, "--header", header, "--namespace", "nameless_icons", folder};
    CHECK(_run(nameless, PYCO_COUNT_OF(nameless), said, sizeof(said)) != 0 && strstr(said, "a file named exactly .svg") && !filesystem::exists(header));
}

// **pyco base's own built-in icons, regenerated, byte for byte**: `pyco-builtin-icons`' own arguments -
// the list, its root, and the nested namespace `pyco::_builtin_icons` - and the header equals the committed one. The
// rules changed nothing an existing name makes, and a nested namespace is a namespace.
static void test_builtin_icons_unchanged()
{
    char header[PATH_MAX];
    _join(header, sizeof(header), g_scratch, "builtin_icons.h");
    const char *arguments[] = {PYCO_SVGC, "--header", header, "--namespace", "pyco::_builtin_icons", "--list", PYCO_TOOLS_SOURCE "/pyco_base/icons/list.txt", "--root", PYCO_TOOLS_SOURCE "/thirdparty/tabler-icons-main/icons/outline"};
    static char said[16384];
    CHECK(_run(arguments, PYCO_COUNT_OF(arguments), said, sizeof(said)) == 0);
    size_t made_length = 0;
    size_t committed_length = 0;
    char *made = filesystem::read_text(allocator_default(), header, &made_length);
    char *committed = filesystem::read_text(allocator_default(), PYCO_TOOLS_SOURCE "/pyco_base/src/builtin_icons.h", &committed_length);
    CHECK(made && committed && made_length == committed_length && memcmp(made, committed, made_length) == 0);
    if (made)
    {
        free(allocator_default(), made, made_length + 1);
    }
    if (committed)
    {
        free(allocator_default(), committed, committed_length + 1);
    }
}

#if !defined(PYCO_NO_GRAPHICS)
// A C string literal's contents read back - octal escapes, `\"`, `\\`, `\?`, `\n`, `\t` - the case's own reading,
// apart from the tools' writer. -> false for anything else.
static bool _unliteral(const char *text, size_t length, char *out, size_t capacity)
{
    size_t written = 0;
    for (size_t index = 0; index < length; index++)
    {
        char value = text[index];
        if (value == '\\' && index + 1 < length)
        {
            char next = text[++index];
            if (next >= '0' && next <= '7' && index + 2 < length)
            {
                value = (char)(((next - '0') << 6) | ((text[index + 1] - '0') << 3) | (text[index + 2] - '0'));
                index += 2;
            }
            else if (next == '"' || next == '\\' || next == '?')
            {
                value = next;
            }
            else if (next == 'n' || next == 't')
            {
                value = next == 'n' ? '\n' : '\t';
            }
            else
            {
                return false;
            }
        }
        if (written + 1 >= capacity)
        {
            return false;
        }
        out[written++] = value;
    }
    out[written] = 0;
    return true;
}

// **shaderc's label, comment and namespace**: a .psl in a folder whose name holds a quote and a planted
// declaration - shown on main to plant it - gives a header that compiles and a label that reads back the path exactly;
// one whose file name holds newlines gives a comment of one line; a namespace that is no identifier - as
// pyco_add_shaders makes it from a file `a{b.psl` - is refused, said with the way out, no header written.
static void test_shaderc_outside_bytes()
{
    size_t length = 0;
    char *shader = filesystem::read_text(allocator_default(), PYCO_TOOLS_PSL, &length);
    CHECK(shader != nullptr);
    if (!shader)
    {
        return;
    }
    char folder[PATH_MAX];
    _join(folder, sizeof(folder), g_scratch, "x\"; int planted_label = 1; char z_[] = \"");
    filesystem::make_directory(folder);
    char input[PATH_MAX];
    _join(input, sizeof(input), folder, "a\?\?=.psl");
    CHECK(filesystem::write_text(input, shader));
    char header[PATH_MAX];
    _join(header, sizeof(header), g_scratch, "label_shader.h");
    const char *labelled[] = {PYCO_SHADERC, input, "--header", header, "--namespace", "label_shader"};
    char said[8192];
    CHECK(_run(labelled, PYCO_COUNT_OF(labelled), said, sizeof(said)) == 0);
    char *text = filesystem::read_text(allocator_default(), header, &length);
    CHECK(text != nullptr);
    if (text)
    {
        const char *opening = "description.label = \"";
        const char *found = strstr(text, opening);
        char label[PATH_MAX * 2];
        bool read = false;
        if (found)
        {
            const char *start = found + strlen(opening);
            const char *end = start;
            while (*end && *end != '\n' && !(*end == '"' && end[-1] != '\\'))
            {
                end++;
            }
            read = *end == '"' && _unliteral(start, (size_t)(end - start), label, sizeof(label));
        }
        CHECK(read && strcmp(label, input) == 0);
        free(allocator_default(), text, length + 1);
    }
    char check[PATH_MAX];
    _join(check, sizeof(check), g_scratch, "label_check.cpp");
    CHECK(filesystem::write_text(check, "#include \"label_shader.h\"\nstatic_assert(sizeof(label_shader::VERTEX_ENTRY_POINT) > 1, \"an entry point\");\n"));
    CHECK(_compiles(check));
    // ... and a --label of bytes no file name on this disk can hold - a lone 0xff, a control byte - as an argument
    // carries them: escaped, it compiles (raw, 0xff is no UTF-8 and the compiler refuses it) and reads back exactly
    const char *odd_label = "l\xff\x01z";
    _join(header, sizeof(header), g_scratch, "odd_shader.h");
    const char *odd[] = {PYCO_SHADERC, PYCO_TOOLS_PSL, "--header", header, "--namespace", "odd_shader", "--label", odd_label};
    CHECK(_run(odd, PYCO_COUNT_OF(odd), said, sizeof(said)) == 0);
    text = filesystem::read_text(allocator_default(), header, &length);
    CHECK(text != nullptr);
    if (text)
    {
        const char *opening = "description.label = \"";
        const char *found = strstr(text, opening);
        const char *start = found ? found + strlen(opening) : nullptr;
        const char *end = start ? strstr(start, "\";\n") : nullptr;
        char label[64];
        CHECK(end && _unliteral(start, (size_t)(end - start), label, sizeof(label)) && strcmp(label, odd_label) == 0);
        free(allocator_default(), text, length + 1);
    }
    CHECK(filesystem::write_text(check, "#include \"odd_shader.h\"\nstatic_assert(sizeof(odd_shader::VERTEX_ENTRY_POINT) > 1, \"an entry point\");\n"));
    CHECK(_compiles(check));

    char named[PATH_MAX];
    _join(named, sizeof(named), g_scratch, "c\nint planted_by_comment = 1;\n.psl");
    CHECK(filesystem::write_text(named, shader));
    _join(header, sizeof(header), g_scratch, "comment_shader.h");
    const char *commented[] = {PYCO_SHADERC, named, "--header", header, "--namespace", "comment_shader", "--label", "comment"};
    CHECK(_run(commented, PYCO_COUNT_OF(commented), said, sizeof(said)) == 0);
    text = filesystem::read_text(allocator_default(), header, &length);
    CHECK(text != nullptr);
    if (text)
    {
        const char *first = "// generated by pyco-shaderc from c?int planted_by_comment = 1;?.psl. Do not edit.\n";
        CHECK(strncmp(text, first, strlen(first)) == 0);
        free(allocator_default(), text, length + 1);
    }

    _join(header, sizeof(header), g_scratch, "refused_shader.h");
    const char *refused[] = {PYCO_SHADERC, PYCO_TOOLS_PSL, "--header", header, "--namespace", "a{int planted_namespace = 1;}b_shader", "--label", "a"};
    CHECK(_run(refused, PYCO_COUNT_OF(refused), said, sizeof(said)) != 0 && strstr(said, "is no C++ namespace") && strstr(said, "--namespace") && !filesystem::exists(header));
    free(allocator_default(), shader, strlen(shader) + 1);
}

// **shaderc names its input by the platform's separator**: `a\b.psl` is one name on macOS and Linux,
// written into the header's first comment with its backslash as `?` - shown on main to name `b.psl`.
static void test_shaderc_input_name()
{
    size_t length = 0;
    char *shader = filesystem::read_text(allocator_default(), PYCO_TOOLS_PSL, &length);
    CHECK(shader != nullptr);
    if (!shader)
    {
        return;
    }
    char input[PATH_MAX];
    _join(input, sizeof(input), g_scratch, "a\\b.psl");
    CHECK(filesystem::write_text(input, shader));
    char header[PATH_MAX];
    _join(header, sizeof(header), g_scratch, "input_name_shader.h");
    const char *arguments[] = {PYCO_SHADERC, input, "--header", header, "--namespace", "input_name_shader", "--label", "input"};
    char said[4096];
    CHECK(_run(arguments, PYCO_COUNT_OF(arguments), said, sizeof(said)) == 0);
    char *text = filesystem::read_text(allocator_default(), header, &length);
    CHECK(text != nullptr);
    if (text)
    {
        const char *first = "// generated by pyco-shaderc from a?b.psl. Do not edit.\n";
        CHECK(strncmp(text, first, strlen(first)) == 0);
        free(allocator_default(), text, length + 1);
    }
    free(allocator_default(), shader, strlen(shader) + 1);
}

// The committed generated headers, regenerated into scratch, byte for byte: the writer changed nothing they hold.
static bool _same_file(const char *one, const char *other)
{
    size_t one_length = 0;
    size_t other_length = 0;
    char *first = filesystem::read_text(allocator_default(), one, &one_length);
    char *second = filesystem::read_text(allocator_default(), other, &other_length);
    bool same = first && second && one_length == other_length && memcmp(first, second, one_length) == 0;
    if (first)
    {
        free(allocator_default(), first, one_length + 1);
    }
    if (second)
    {
        free(allocator_default(), second, other_length + 1);
    }
    return same;
}

static void test_committed_headers_unchanged()
{
    char header[PATH_MAX];
    _join(header, sizeof(header), g_scratch, "ui_shader.h");
    const char *ui[] = {PYCO_SHADERC, PYCO_TOOLS_SOURCE "/pyco_base/src/ui/shaders/ui.psl", "--header", header, "--namespace", "ui_shader", "--label", "ui"};
    char said[8192];
    CHECK(_run(ui, PYCO_COUNT_OF(ui), said, sizeof(said)) == 0 && _same_file(header, PYCO_TOOLS_SOURCE "/pyco_base/src/ui/ui_shader.h"));
    _join(header, sizeof(header), g_scratch, "psl_keywords.h");
    const char *keywords[] = {PYCO_SHADERC, "--keywords", header};
    CHECK(_run(keywords, PYCO_COUNT_OF(keywords), said, sizeof(said)) == 0 && _same_file(header, PYCO_TOOLS_SOURCE "/pyco_base/src/text/psl_keywords.h"));
}
#endif

int main()
{
    char application[64];
    snprintf(application, sizeof(application), "tools-tests-%u", (uint32_t)getpid());
    char *directory = filesystem::preferences_path(allocator_default(), "pyco", application);
    CHECK(directory && realpath(directory, g_scratch));
    size_t scratch_length = strlen(g_scratch);
    if (scratch_length && g_scratch[scratch_length - 1] == '/')
    {
        g_scratch[scratch_length - 1] = 0;
    }
    g_processes = process::create({.allocator = allocator_default(), .name = "tools"});

    test_svgc_names();
    test_svgc_refusals();
    test_svgc_links();
    test_sheetc_image_beside();
    test_tools_print_printable();
    test_comment_and_identifier_rules();
    test_builtin_icons_unchanged();
    test_svgc_backslash_name();
    test_svgc_sheet_wide();
    test_svgc_sheet_tall();
    test_tools_numbers_refused();
    test_svgc_png_save_said();
    test_svgc_list_inside_root();
    test_svgc_list_beyond_4096();
    test_svgc_list_no_link();
    test_sheetc_image_no_link();
#if !defined(PYCO_NO_GRAPHICS)
    test_shaderc_outside_bytes();
    test_shaderc_input_name();
    test_committed_headers_unchanged();
#endif

    process::destroy(g_processes);
    if (directory)
    {
        filesystem::remove_recursive(directory);
        free(allocator_default(), directory, strlen(directory) + 1);
    }
    printf("pyco-tools-tests: %llu check(s), %llu failure(s)\n", (unsigned long long)g_checks, (unsigned long long)g_failures);
    test_peak_memory_print("pyco-tools-tests");
    return g_failures ? 1 : 0;
}
