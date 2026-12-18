// pyco-svg-tests - the SVG front end, headless. Exit 0 on pass.
//
// Two halves. The first parses small documents and checks what came out: geometry by
// rasterised area (which holds whatever the parser did internally), structure by path and
// paint counts, and every diagnostic by the text of its message. The second walks a real
// icon set if one is pointed at, since 6000 files written by other people find things no
// hand-written case does.
//
//   pyco-svg-tests [<directory of .svg to sweep>]

#include "pyco_svg.h"
#include <stdio.h>
#include <string.h>
#include <math.h>
#include "../peak_memory.h"               // the line at exit with the run's peak memory
#include "../refusing_allocator.h"        // an allocator that refuses on cue
#include "../../pyco_base/svg/internal.h" // the reader's error line, asked under a refusal

using namespace pyco;

static uint64_t g_checks; // 64 bits, as a long fuzz makes billions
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

static allocator_t *g_allocator;

// ---- helpers ----------------------------------------------------------------------------

static svg::result_t _parse(const char *source)
{
    svg::description_t description = {};
    description.source = source;
    description.name = "test.svg";
    description.allocator = g_allocator;
    return svg::parse(description);
}

// Coverage summed as whole pixels. Area is the assertion that survives every internal
// choice the rasteriser makes, so it is what the geometry checks are written against.
static float64_t _area(const shapes::figure_t &figure, uint32_t size)
{
    shapes::mask_t mask = {};
    if (!shapes::mask_init(&mask, g_allocator, size, size))
    {
        return -1.0;
    }
    if (!shapes::rasterize(&mask, figure, shapes::fit(figure, size, size), g_allocator))
    {
        shapes::mask_free(&mask);
        return -1.0;
    }
    float64_t total = 0.0;
    for (uint32_t index = 0; index < size * size; ++index)
    {
        total += (float64_t)mask.coverage[index] / 255.0;
    }
    shapes::mask_free(&mask);
    return total;
}

// The whole geometry of a figure, so a shorthand and its longhand can be compared directly
// rather than through what they happen to rasterise to.
static bool _same_geometry(const shapes::figure_t &first, const shapes::figure_t &second, float32_t tolerance)
{
    if (first.paths.length != second.paths.length)
    {
        return false;
    }
    for (uint32_t index = 0; index < first.paths.length; ++index)
    {
        const shapes::path_t &left = first.paths.data[index];
        const shapes::path_t &right = second.paths.data[index];
        if (left.commands.length != right.commands.length || left.points.length != right.points.length)
        {
            return false;
        }
        for (uint32_t command = 0; command < left.commands.length; ++command)
        {
            if (left.commands.data[command] != right.commands.data[command])
            {
                return false;
            }
        }
        for (uint32_t point = 0; point < left.points.length; ++point)
        {
            if (fabsf(left.points.data[point].x - right.points.data[point].x) > tolerance ||
                fabsf(left.points.data[point].y - right.points.data[point].y) > tolerance)
            {
                return false;
            }
        }
    }
    return true;
}

static bool _mentions(const svg::result_t &result, const char *fragment)
{
    return result.messages && strstr(result.messages, fragment) != nullptr;
}

// A document that must fail, and whose message must say why in words the reader can act on.
static void _refuses(const char *source, const char *fragment)
{
    svg::result_t result = _parse(source);
    g_checks++;
    if (result.ok)
    {
        g_failures++;
        printf("FAIL: expected a refusal mentioning '%s', but it parsed:\n%s\n", fragment, source);
    }
    else if (!_mentions(result, fragment))
    {
        g_failures++;
        printf("FAIL: expected a message mentioning '%s', got:\n%s", fragment, result.messages);
    }
    // Whole or not at all: nothing is left behind to be drawn by accident.
    CHECK(result.figure.paths.length == 0);
    svg::free(&result);
}

// ---- the document ------------------------------------------------------------------------

static void test_document()
{
    // The viewBox is the figure's units, and its origin is folded into the geometry so
    // nothing downstream has to know the box did not start at zero.
    {
        svg::result_t offset = _parse("<svg viewBox='10 20 24 24'><rect x='10' y='20' width='24' height='24'/></svg>");
        CHECK(offset.ok);
        CHECK(offset.figure.size.x == 24.0f && offset.figure.size.y == 24.0f);
        CHECK(offset.figure.paths.length == 1);
        CHECK(offset.figure.paths.data[0].points.data[0].x == 0.0f);
        CHECK(offset.figure.paths.data[0].points.data[0].y == 0.0f);
        svg::free(&offset);
    }

    // width and height stand in for a missing viewBox; neither is a refusal, because a
    // figure with no units is one nothing can size.
    {
        svg::result_t sized = _parse("<svg width='48' height='16'><rect width='4' height='4'/></svg>");
        CHECK(sized.ok);
        CHECK(sized.figure.size.x == 48.0f && sized.figure.size.y == 16.0f);
        svg::free(&sized);
    }
    _refuses("<svg><rect width='4' height='4'/></svg>", "needs a viewBox");
    // A name longer than a message's old bound in front of the words: they still come whole after it.
    {
        char long_name[720];
        int written = 0;
        while (written < 700)
        {
            written += snprintf(long_name + written, sizeof(long_name) - (size_t)written, "/a_directory_named_at_length");
        }
        snprintf(long_name + written, sizeof(long_name) - (size_t)written, "/far.svg");
        svg::description_t description = {};
        description.source = "<svg><rect width='4' height='4'/></svg>";
        description.name = long_name;
        description.allocator = g_allocator;
        svg::result_t far = svg::parse(description);
        const char *at = far.messages ? strstr(far.messages, long_name) : nullptr;
        CHECK(!far.ok && at == far.messages && strstr(at + strlen(long_name), ": error: ") && strstr(at + strlen(long_name), "needs a viewBox") && far.messages[strlen(far.messages) - 1] == '\n');
        svg::free(&far);
    }
    // An error's line where the messages cannot grow: refused, the count says an error was had and the
    // messages are as they were; given, the line is there whole.
    {
        refusing_allocator_t refusing = {.backing = g_allocator}; // the suite's tracker
        allocator_t allocator = refusing_allocator(&refusing);
        svg::parser_t parser = {};
        parser.name = "refused.svg";
        list_init(&parser.messages, &allocator);
        refusing.refusing = true;
        svg::_error(&parser, 3, 4, "needs a %s", "viewBox");
        CHECK(parser.error_count == 1 && parser.messages.length == 0 && parser.messages.data == nullptr);
        refusing.refusing = false;
        svg::_error(&parser, 3, 4, "needs a %s", "viewBox");
        const char line[] = "refused.svg:3:4: error: needs a viewBox\n";
        CHECK(parser.error_count == 2 && parser.messages.length == sizeof(line) - 1 && memcmp(parser.messages.data, line, sizeof(line) - 1) == 0);
        list_free(&parser.messages);
        CHECK(refusing.blocks == 0);
    }

    // Units on a length are absolute ones only: 12pt is 16px at the reference 96 dpi.
    {
        svg::result_t units = _parse("<svg width='12pt' height='1in'><rect width='1' height='1'/></svg>");
        CHECK(units.ok);
        CHECK(fabsf(units.figure.size.x - 16.0f) < 0.001f);
        CHECK(units.figure.size.y == 96.0f);
        svg::free(&units);
    }
    _refuses("<svg width='50%' height='50%'><rect width='1' height='1'/></svg>", "not absolute");

    // The root's own presentation attributes are inherited like any other element's. This
    // is not a detail: a whole outline icon set puts fill, stroke and stroke-width there
    // and nothing on the paths at all, so missing it renders every outline icon solid.
    {
        svg::result_t inherited = _parse("<svg viewBox='0 0 24 24' fill='none' stroke='currentColor' stroke-width='2'>"
                                         "<path d='M4 12h16'/></svg>");
        CHECK(inherited.ok);
        CHECK(inherited.figure.paths.length == 1);
        CHECK(inherited.figure.paints.length == 1);
        CHECK(inherited.figure.paints.data[0].kind == shapes::paint_kind_t::stroke);
        CHECK(inherited.figure.paints.data[0].current_color);
        CHECK(inherited.figure.paints.data[0].stroke.width == 2.0f);
        svg::free(&inherited);
    }

    // Comments, the XML declaration, DOCTYPE, CDATA, title and desc are all skipped.
    {
        svg::result_t noise = _parse("<?xml version='1.0'?><!DOCTYPE svg><!-- a comment -->"
                                     "<svg viewBox='0 0 8 8'><title>x</title><desc>y</desc>"
                                     "<![CDATA[ nonsense ]]><rect width='8' height='8'/></svg>");
        CHECK(noise.ok);
        CHECK(noise.figure.paths.length == 1);
        CHECK(fabs(_area(noise.figure, 16) - 256.0) < 0.5);
        svg::free(&noise);
    }

    // Entities in an attribute value are decoded.
    {
        svg::result_t entity = _parse("<svg viewBox='0 0 8 8' fill='&#35;ff0000'><rect width='8' height='8'/></svg>");
        CHECK(entity.ok);
        CHECK(entity.figure.paints.length == 1);
        CHECK(entity.figure.paints.data[0].color.r == 1.0f && entity.figure.paints.data[0].color.g == 0.0f);
        svg::free(&entity);
    }

    _refuses("", "empty document");
    _refuses("<html><body/></html>", "expected <svg>");
    _refuses("<svg viewBox='0 0 8 8'><rect width='8' height='8'/>", "never closed");
    _refuses("<svg viewBox='0 0 8 8'><g></svg></g>", "closes <g>");
    _refuses("<svg viewBox='0 0 8 8'><!-- unterminated", "unterminated comment");
    _refuses("<svg viewBox='0 0 8 8'><rect width=8 height='8'/></svg>", "must be quoted");
    _refuses("<svg viewBox='0 0 8 8'><svg viewBox='0 0 4 4'/></svg>", "nested <svg>");
    _refuses("<svg viewBox='0 0 8 8'><text>hello</text></svg>", "not in pyco base's SVG subset");
    _refuses("<svg viewBox='0 0 8 8'><rect width='8' height='8' filter='url(#f)'/></svg>", "not in pyco base's SVG subset");
    _refuses("<svg viewBox='0 0 8 8' preserveAspectRatio='none'><rect width='8' height='8'/></svg>", "xMidYMid meet");
    _refuses("<svg viewBox='0 0 0 8'><rect width='8' height='8'/></svg>", "must be positive");
    _refuses("<svg viewBox='0 0 8'><rect width='8' height='8'/></svg>", "four numbers");
}

// ---- shapes ------------------------------------------------------------------------------

static void test_shapes()
{
    // Each shorthand element is the path it stands for. Comparing geometry rather than
    // pixels is what makes these catch an off-by-one in the shorthand itself.
    {
        svg::result_t element = _parse("<svg viewBox='0 0 32 32'><circle cx='16' cy='16' r='8'/></svg>");
        svg::result_t written = _parse("<svg viewBox='0 0 32 32'><path d='M8 16A8 8 0 0 1 24 16A8 8 0 0 1 8 16Z'/></svg>");
        CHECK(element.ok && written.ok);
        CHECK(_same_geometry(element.figure, written.figure, 0.001f));
        svg::free(&element);
        svg::free(&written);
    }
    {
        svg::result_t element = _parse("<svg viewBox='0 0 32 32'><polygon points='4,4 28,4 28,28'/></svg>");
        svg::result_t written = _parse("<svg viewBox='0 0 32 32'><path d='M4 4L28 4L28 28Z'/></svg>");
        CHECK(element.ok && written.ok);
        CHECK(_same_geometry(element.figure, written.figure, 0.001f));
        svg::free(&element);
        svg::free(&written);
    }

    // A polyline is not closed, so filled it is a triangle but stroked it is two sides.
    {
        svg::result_t open = _parse("<svg viewBox='0 0 32 32'><polyline points='4 4 28 4 28 28'/></svg>");
        svg::result_t closed = _parse("<svg viewBox='0 0 32 32'><polygon points='4 4 28 4 28 28'/></svg>");
        CHECK(open.ok && closed.ok);
        CHECK(!_same_geometry(open.figure, closed.figure, 0.001f));
        CHECK(fabs(_area(open.figure, 32) - _area(closed.figure, 32)) < 1.0); // filling closes either way
        svg::free(&open);
        svg::free(&closed);
    }

    // A rect covers exactly its own area, and rx alone gives circular corners.
    {
        svg::result_t plain = _parse("<svg viewBox='0 0 32 32'><rect x='8' y='8' width='16' height='16'/></svg>");
        CHECK(plain.ok);
        CHECK(fabs(_area(plain.figure, 32) - 256.0) < 0.5);
        svg::free(&plain);

        svg::result_t rounded = _parse("<svg viewBox='0 0 32 32'><rect x='8' y='8' width='16' height='16' rx='4'/></svg>");
        CHECK(rounded.ok);
        // Four quarter-circles instead of four square corners: 4 * (16 - pi*4) less.
        CHECK(fabs(_area(rounded.figure, 32) - (256.0 - 4.0 * (16.0 - 3.14159265358979 * 4.0))) < 1.5);
        svg::free(&rounded);
    }

    // An ellipse's corners are elliptical when rx and ry differ.
    {
        svg::result_t ellipse = _parse("<svg viewBox='0 0 64 64'><ellipse cx='32' cy='32' rx='24' ry='12'/></svg>");
        CHECK(ellipse.ok);
        CHECK(fabs(_area(ellipse.figure, 64) - 3.14159265358979 * 24.0 * 12.0) < 900.0 * 0.01);
        svg::free(&ellipse);
    }

    // A line encloses no area, so SVG's default black fill can never draw and is not
    // stored: the figure holds the stroke and nothing else.
    {
        svg::result_t line = _parse("<svg viewBox='0 0 32 32' stroke='#000' stroke-width='4'><line x1='4' y1='16' x2='28' y2='16'/></svg>");
        CHECK(line.ok);
        CHECK(line.figure.paths.length == 1);
        CHECK(line.figure.paints.data[0].kind == shapes::paint_kind_t::stroke);
        CHECK(fabs(_area(line.figure, 32) - 24.0 * 4.0) < 1.0);
        svg::free(&line);
    }

    _refuses("<svg viewBox='0 0 8 8'><rect height='8'/></svg>", "needs a width");
    _refuses("<svg viewBox='0 0 8 8'><circle cx='4' cy='4'/></svg>", "needs an r");
    _refuses("<svg viewBox='0 0 8 8'><polygon points='1 2 3'/></svg>", "pairs");
}

// ---- path data ---------------------------------------------------------------------------

static void test_path_data()
{
    struct case_t
    {
        const char *shorthand;
        const char *longhand;
    };
    // Each pair must produce identical geometry: the left is the compact form real files
    // are written in, the right is what it means spelled out.
    const case_t cases[] = {
        // Relative commands against their absolute equivalents.
        {"M4 4l8 0l0 8z", "M4 4L12 4L12 12Z"},
        {"M4 4h8v8h-8z", "M4 4L12 4L12 12L4 12Z"},
        // A moveto's extra coordinate pairs are implicit linetos, and keep the moveto's
        // relative or absolute sense.
        {"M4 4 12 4 12 12", "M4 4L12 4L12 12"},
        {"m4 4 8 0 0 8", "M4 4L12 4L12 12"},
        // Smooth continuations reflect the previous control point.
        {"M4 4C6 2 10 2 12 4S18 8 20 4", "M4 4C6 2 10 2 12 4C14 6 18 8 20 4"},
        {"M4 4Q8 0 12 4T20 4", "M4 4Q8 0 12 4Q16 8 20 4"},
        // A smooth command with nothing to reflect uses the current point.
        {"M4 4S8 8 12 4", "M4 4C4 4 8 8 12 4"},
        // SVG's number syntax: no separator is needed before a sign or a second point.
        {"M.5.5L1.5-2.5", "M0.5 0.5L1.5 -2.5"},
        {"M4 4l8-8", "M4 4L12 -4"},
        // Arc flags are single characters and need no separator at all.
        {"M4 12a8 8 0 0116 0", "M4 12a8 8 0 0 1 16 0"},
        // A closepath returns the current point to where the subpath began.
        {"M4 4L12 4ZL20 20", "M4 4L12 4ZM4 4L20 20"},
    };
    for (uint32_t index = 0; index < PYCO_COUNT_OF(cases); ++index)
    {
        char left[256];
        char right[256];
        snprintf(left, sizeof(left), "<svg viewBox='0 0 24 24'><path d='%s'/></svg>", cases[index].shorthand);
        snprintf(right, sizeof(right), "<svg viewBox='0 0 24 24'><path d='%s'/></svg>", cases[index].longhand);
        svg::result_t shorthand = _parse(left);
        svg::result_t longhand = _parse(right);
        g_checks++;
        if (!shorthand.ok || !longhand.ok || !_same_geometry(shorthand.figure, longhand.figure, 0.002f))
        {
            g_failures++;
            printf("FAIL path data: '%s' is not '%s'\n%s%s", cases[index].shorthand, cases[index].longhand,
                   shorthand.messages, longhand.messages);
        }
        svg::free(&shorthand);
        svg::free(&longhand);
    }

    // A path with no d draws nothing rather than failing: it is legal SVG.
    {
        svg::result_t empty = _parse("<svg viewBox='0 0 8 8'><path/></svg>");
        CHECK(empty.ok);
        CHECK(empty.figure.paths.length == 0);
        svg::free(&empty);
    }

    _refuses("<svg viewBox='0 0 8 8'><path d='L4 4'/></svg>", "before any moveto");
    _refuses("<svg viewBox='0 0 8 8'><path d='M4 4 X 8'/></svg>", "unknown command");
    _refuses("<svg viewBox='0 0 8 8'><path d='M4'/></svg>", "takes 2 number");
    _refuses("<svg viewBox='0 0 8 8'><path d='M4 4A8 8 0 5 1 8 8'/></svg>", "flags must be 0 or 1");
    _refuses("<svg viewBox='0 0 8 8'><path d='4 4'/></svg>", "expected a command letter");
}

// ---- paint --------------------------------------------------------------------------------

static void test_paint()
{
    struct color_case_t
    {
        const char *text;
        float32_t red, green, blue, alpha;
    };
    const color_case_t colors[] = {
        {"#f00", 1, 0, 0, 1},
        {"#ff0000", 1, 0, 0, 1},
        {"#f008", 1, 0, 0, 8.0f / 15.0f},
        {"#ff000080", 1, 0, 0, 128.0f / 255.0f},
        {"red", 1, 0, 0, 1},
        {"rebeccapurple", 0.4f, 0.2f, 0.6f, 1},
        {"white", 1, 1, 1, 1},
        {"rgb(255, 0, 0)", 1, 0, 0, 1},
        {"rgb(100%, 0%, 0%)", 1, 0, 0, 1},
        {"rgba(255, 0, 0, 0.5)", 1, 0, 0, 0.5f},
    };
    for (uint32_t index = 0; index < PYCO_COUNT_OF(colors); ++index)
    {
        char source[256];
        snprintf(source, sizeof(source), "<svg viewBox='0 0 8 8'><rect width='8' height='8' fill='%s'/></svg>", colors[index].text);
        svg::result_t result = _parse(source);
        g_checks++;
        if (!result.ok || result.figure.paints.length != 1 ||
            fabsf(result.figure.paints.data[0].color.r - colors[index].red) > 0.01f ||
            fabsf(result.figure.paints.data[0].color.g - colors[index].green) > 0.01f ||
            fabsf(result.figure.paints.data[0].color.b - colors[index].blue) > 0.01f ||
            fabsf(result.figure.paints.data[0].color.a - colors[index].alpha) > 0.01f)
        {
            g_failures++;
            printf("FAIL color '%s'\n%s", colors[index].text, result.messages);
        }
        svg::free(&result);
    }

    // fill and stroke on one element are two paths, fill first, which is SVG's paint order.
    {
        svg::result_t both = _parse("<svg viewBox='0 0 32 32'><rect x='8' y='8' width='16' height='16' fill='#fff' stroke='#000' stroke-width='2'/></svg>");
        CHECK(both.ok);
        CHECK(both.figure.paths.length == 2);
        CHECK(both.figure.paints.data[both.figure.path_paints.data[0]].kind == shapes::paint_kind_t::fill);
        CHECK(both.figure.paints.data[both.figure.path_paints.data[1]].kind == shapes::paint_kind_t::stroke);
        svg::free(&both);
    }

    // fill='none' emits nothing at all, rather than a transparent path nothing draws.
    {
        svg::result_t none = _parse("<svg viewBox='0 0 32 32'><rect width='8' height='8' fill='none'/></svg>");
        CHECK(none.ok);
        CHECK(none.figure.paths.length == 0);
        svg::free(&none);
    }

    // currentColor is a flag, not a color, so it survives an opacity that would otherwise
    // be indistinguishable from "transparent".
    {
        svg::result_t tinted = _parse("<svg viewBox='0 0 32 32'><rect width='8' height='8' fill='currentColor' fill-opacity='0.5'/></svg>");
        CHECK(tinted.ok);
        CHECK(tinted.figure.paints.length == 1);
        CHECK(tinted.figure.paints.data[0].current_color);
        CHECK(fabsf(tinted.figure.paints.data[0].color.a - 0.5f) < 0.01f);
        svg::free(&tinted);
    }

    // opacity multiplies through, and a fully transparent paint never reaches the figure.
    {
        svg::result_t faded = _parse("<svg viewBox='0 0 32 32'><rect width='8' height='8' fill='#f00' opacity='0.5' fill-opacity='0.5'/></svg>");
        CHECK(faded.ok);
        CHECK(fabsf(faded.figure.paints.data[0].color.a - 0.25f) < 0.01f);
        svg::free(&faded);

        svg::result_t invisible = _parse("<svg viewBox='0 0 32 32'><rect width='8' height='8' fill='#f00' opacity='0'/></svg>");
        CHECK(invisible.ok);
        CHECK(invisible.figure.paths.length == 0);
        svg::free(&invisible);
    }

    // display:none removes the element.
    {
        svg::result_t hidden = _parse("<svg viewBox='0 0 32 32'><rect width='8' height='8' display='none'/></svg>");
        CHECK(hidden.ok);
        CHECK(hidden.figure.paths.length == 0);
        svg::free(&hidden);
    }

    // The style attribute and the presentation attributes go through one handler, so a
    // property means the same thing written either way.
    {
        svg::result_t styled = _parse("<svg viewBox='0 0 32 32'><rect width='8' height='8' style='fill:#00ff00;fill-rule:evenodd'/></svg>");
        CHECK(styled.ok);
        CHECK(styled.figure.paints.data[0].color.g == 1.0f);
        CHECK(styled.figure.paints.data[0].rule == shapes::fill_rule_t::even_odd);
        svg::free(&styled);
    }

    // Identical paint on several elements is one entry in the table, not one per path.
    {
        svg::result_t shared = _parse("<svg viewBox='0 0 32 32' fill='#f00'>"
                                      "<rect width='4' height='4'/><rect x='8' width='4' height='4'/><rect x='16' width='4' height='4'/></svg>");
        CHECK(shared.ok);
        CHECK(shared.figure.paths.length == 3);
        CHECK(shared.figure.paints.length == 1);
        svg::free(&shared);
    }

    _refuses("<svg viewBox='0 0 8 8'><rect width='8' height='8' fill='chartreuze'/></svg>", "unknown color");
    _refuses("<svg viewBox='0 0 8 8'><rect width='8' height='8' fill='#gg0000'/></svg>", "not a hex color");
    _refuses("<svg viewBox='0 0 8 8'><rect width='8' height='8' fill='url(#gradient)'/></svg>", "paint servers");
    _refuses("<svg viewBox='0 0 8 8'><rect width='8' height='8' fill-rule='oddeven'/></svg>", "nonzero or evenodd");
    _refuses("<svg viewBox='0 0 8 8'><rect width='8' height='8' stroke='#000' stroke-linecap='flat'/></svg>", "butt, round or square");
    _refuses("<svg viewBox='0 0 8 8'><rect width='8' height='8' style='fill:#f00;stroke-dasharray:2'/></svg>", "not in pyco base's SVG subset");
}

// ---- inheritance and transforms --------------------------------------------------------------

static void test_transforms()
{
    // A group's presentation state is inherited and overridden per child.
    {
        svg::result_t grouped = _parse("<svg viewBox='0 0 32 32'><g fill='#f00'>"
                                       "<rect width='4' height='4'/><rect x='8' width='4' height='4' fill='#00f'/></g></svg>");
        CHECK(grouped.ok);
        CHECK(grouped.figure.paints.length == 2);
        CHECK(grouped.figure.paints.data[0].color.r == 1.0f);
        CHECK(grouped.figure.paints.data[1].color.b == 1.0f);
        svg::free(&grouped);
    }

    // A transform is folded into the points, so a transformed shape and the same shape
    // written out at its final position are the same geometry.
    {
        svg::result_t moved = _parse("<svg viewBox='0 0 32 32'><rect width='8' height='8' transform='translate(8, 8)'/></svg>");
        svg::result_t placed = _parse("<svg viewBox='0 0 32 32'><rect x='8' y='8' width='8' height='8'/></svg>");
        CHECK(moved.ok && placed.ok);
        CHECK(_same_geometry(moved.figure, placed.figure, 0.001f));
        svg::free(&moved);
        svg::free(&placed);
    }

    // Leftmost is outermost: translate then scale means the scale happens first.
    {
        svg::result_t composed = _parse("<svg viewBox='0 0 32 32'><rect width='4' height='4' transform='translate(8,8) scale(2)'/></svg>");
        svg::result_t placed = _parse("<svg viewBox='0 0 32 32'><rect x='8' y='8' width='8' height='8'/></svg>");
        CHECK(composed.ok && placed.ok);
        CHECK(_same_geometry(composed.figure, placed.figure, 0.001f));
        svg::free(&composed);
        svg::free(&placed);
    }

    // A group's transform composes with the child's, outermost last.
    {
        svg::result_t nested = _parse("<svg viewBox='0 0 32 32'><g transform='translate(8,0)'>"
                                      "<rect width='4' height='4' transform='translate(0,8)'/></g></svg>");
        svg::result_t placed = _parse("<svg viewBox='0 0 32 32'><rect x='8' y='8' width='4' height='4'/></svg>");
        CHECK(nested.ok && placed.ok);
        CHECK(_same_geometry(nested.figure, placed.figure, 0.001f));
        svg::free(&nested);
        svg::free(&placed);
    }

    // rotate(a cx cy) turns about a point.
    {
        svg::result_t turned = _parse("<svg viewBox='0 0 32 32'><rect x='12' y='12' width='8' height='8' transform='rotate(90 16 16)'/></svg>");
        CHECK(turned.ok);
        CHECK(fabs(_area(turned.figure, 32) - 64.0) < 1.0); // a square turned about its own centre
        svg::free(&turned);
    }

    // A scaled stroke keeps up with the geometry.
    {
        svg::result_t scaled = _parse("<svg viewBox='0 0 32 32'><g transform='scale(2)'>"
                                      "<line x1='2' y1='8' x2='14' y2='8' stroke='#000' stroke-width='2'/></g></svg>");
        CHECK(scaled.ok);
        CHECK(scaled.figure.paints.data[0].stroke.width == 4.0f);
        CHECK(fabs(_area(scaled.figure, 32) - 24.0 * 4.0) < 1.0);
        svg::free(&scaled);
    }

    // A shear would need a stroke whose width varies with direction, which a figure cannot
    // carry - so it is refused rather than drawn at some average width.
    _refuses("<svg viewBox='0 0 32 32'><line x1='0' y1='0' x2='8' y2='8' stroke='#000' transform='skewX(30)'/></svg>", "vary in width");
    // The same transform on a fill is perfectly representable.
    {
        svg::result_t sheared = _parse("<svg viewBox='0 0 32 32'><rect width='8' height='8' transform='skewX(30)'/></svg>");
        CHECK(sheared.ok);
        CHECK(fabs(_area(sheared.figure, 32) - 64.0) < 1.5); // a shear preserves area
        svg::free(&sheared);
    }

    _refuses("<svg viewBox='0 0 8 8'><rect width='8' height='8' transform='wobble(2)'/></svg>", "is not one of matrix");
    _refuses("<svg viewBox='0 0 8 8'><rect width='8' height='8' transform='translate(1 2 3)'/></svg>", "is not one of matrix");
}

// ---- a real icon set ---------------------------------------------------------------------------

static void _sweep(const char *directory, allocator_t *allocator, uint32_t *files, uint32_t *failures)
{
    list_t<filesystem::entry_t> entries = {};
    list_init(&entries, allocator);
    if (!filesystem::list(allocator, directory, &entries))
    {
        return;
    }
    for (uint32_t index = 0; index < entries.length; ++index)
    {
        char child[filesystem::MAXIMUM_PATH];
        snprintf(child, sizeof(child), "%s/%.*s", directory, (int)entries.data[index].name.length, entries.data[index].name.data);
        if (entries.data[index].kind == filesystem::path_kind_t::directory)
        {
            _sweep(child, allocator, files, failures);
            continue;
        }
        size_t length = strlen(child);
        if (length <= 4 || strcmp(child + length - 4, ".svg") != 0)
        {
            continue;
        }
        (*files)++;
        svg::result_t result = svg::load(child, allocator);
        if (!result.ok)
        {
            (*failures)++;
            if (*failures <= 10)
            {
                fputs(result.messages, stdout);
            }
        }
        else
        {
            // Rasterised as well as parsed: a figure that parses and then divides by zero
            // somewhere is not a pass.
            shapes::mask_t mask = {};
            if (shapes::mask_init(&mask, allocator, 32, 32))
            {
                shapes::rasterize(&mask, result.figure, shapes::fit(result.figure, 32, 32), allocator);
                shapes::mask_free(&mask);
            }
        }
        svg::free(&result);
    }
    filesystem::free_entries(allocator, &entries);
}

// ---- refusals ---------------------------------------------------------------------------

// The messages as the header promises them under a refusal: never null, and 0-terminated where their room ends - read
// here by strlen, which the sanitizers' build sees go past a block.
static bool _messages_whole(const svg::result_t &result)
{
    if (!result.messages)
    {
        return false;
    }
    size_t length = strlen(result.messages);
    return length == 0 || result.messages[length - 1] == '\n';
}

// **A parse and a load whose rooms are refused are refused whole, their messages whole**: from each call
// of the allocator on, every room refused - an attribute's decoded text, the messages, the figure - and each answer is
// not ok, its messages never null and 0-terminated, nothing left. Main let every push's answer go: a refused decode was
// a view of 4 GiB at null, and a refused terminator left the messages to be read past their room. With room, the same
// document whole: a path whose separators are `&#9;`, the shortest entity a character decodes from.
static void test_refusals()
{
    // a load that cannot read its file: its message, the path's, past the arena's first block
    char path[700];
    memset(path, 'p', sizeof(path) - 1);
    memcpy(path, "/nonexistent/", 13);
    memcpy(path + sizeof(path) - 5, ".svg", 5);
    uint32_t load_refusals = 0;
    bool load_held = false;
    bool load_whole = true;
    for (uint64_t call = 1; call <= 64 && !load_held; call++)
    {
        refusing_allocator_t refusing = {.backing = g_allocator};
        allocator_t refused = refusing_allocator(&refusing);
        refusing.refuse_from = call;
        svg::result_t result = svg::load(path, &refused);
        if (!refusing.refused)
        {
            load_held = !result.ok && _mentions(result, "/nonexistent/ppp");
        }
        else
        {
            load_refusals++;
            load_whole = load_whole && !result.ok && _messages_whole(result);
        }
        svg::free(&result);
        load_whole = load_whole && refusing.blocks == 0;
    }
    printf("svg's load: %u call(s) refused from on; with room the line held %d; each refused not ok, its messages whole and nothing left %d\n", load_refusals, load_held, load_whole);
    CHECK(load_held && load_refusals > 0 && load_whole);

    // Errors past the parse arena's first block (4096 bytes): 120 unknown entities, a line of about 46 bytes each, so the
    // messages' own growth is a call of the backing, refused in turn.
    char errors[1024];
    uint32_t at = (uint32_t)snprintf(errors, sizeof(errors), "<svg viewBox='0 0 8 8' fill='");
    for (uint32_t entity = 0; entity < 120; entity++)
    {
        memcpy(errors + at, "&q;", 3);
        at += 3;
    }
    snprintf(errors + at, sizeof(errors) - at, "'><rect width='8' height='8'/></svg>");
    const char *const SOURCES[] = {
        errors,
        "<svg viewBox='0 0 8 8' fill='&#35;ff0000'><path d='M0&#9;0L8&#9;0L8&#9;8L0&#9;8Z'/></svg>",
    };
    for (uint32_t source_index = 0; source_index < PYCO_COUNT_OF(SOURCES); source_index++)
    {
        uint32_t refusals = 0;
        bool held = false;
        bool each_whole = true;
        size_t held_length = 0;
        size_t shortest_cut = 0; // the shortest refused answer's messages that held some lines: the growth refused mid-way
        for (uint64_t call = 1; call <= 64 && !held; call++)
        {
            refusing_allocator_t refusing = {.backing = g_allocator};
            allocator_t refused = refusing_allocator(&refusing);
            refusing.refuse_from = call;
            svg::description_t description = {};
            description.source = SOURCES[source_index];
            description.name = "refused.svg";
            description.allocator = &refused;
            svg::result_t result = svg::parse(description);
            if (!refusing.refused)
            {
                held = source_index == 1 ? result.ok && fabs(_area(result.figure, 8) - 64.0) < 0.5 && result.figure.paints.data[0].color.r == 1.0f
                                         : !result.ok && _mentions(result, "unknown entity '&q;'");
                held_length = result.messages ? strlen(result.messages) : 0;
            }
            else
            {
                refusals++;
                each_whole = each_whole && !result.ok && _messages_whole(result);
                size_t length = result.messages ? strlen(result.messages) : 0;
                if (length > 0 && (shortest_cut == 0 || length < shortest_cut))
                {
                    shortest_cut = length;
                }
            }
            if (refusing.refused && (result.ok || !_messages_whole(result)))
            {
                printf("svg's parse, document %u, refused from call %llu: ok %d, messages whole %d: \"%s\"\n", source_index, (unsigned long long)call, result.ok, _messages_whole(result), result.messages ? result.messages : "(null)");
            }
            svg::free(&result);
            if (refusing.blocks)
            {
                printf("svg's parse, document %u, refused from call %llu: %lld block(s) left\n", source_index, (unsigned long long)call, (long long)refusing.blocks);
            }
            each_whole = each_whole && refusing.blocks == 0;
        }
        printf("svg's parse, document %u: %u call(s) refused from on; with room as it should be %d; each refused not ok, its messages whole and nothing left %d\n", source_index, refusals, held, each_whole);
        CHECK(held && refusals > 0 && each_whole);
        if (source_index == 0)
        {
            // reached: a refused growth left the messages whole with some of their lines - fewer than with room
            printf("svg's parse, document 0: the messages with room %zu byte(s), the shortest cut by a refused growth %zu\n", held_length, shortest_cut);
            CHECK(held_length > 4096 && shortest_cut > 0 && shortest_cut < held_length);
        }
    }
}

int main(int argument_count, char **arguments)
{
    tracking_allocator_t tracking = {};
    tracking_init(&tracking, {});
    allocator_t allocator = tracking_allocator(&tracking);
    tracking_set_scope(&tracking, "svg-tests");
    g_allocator = &allocator;

    test_document();
    test_shapes();
    test_path_data();
    test_paint();
    test_transforms();
    test_refusals();

    // An icon set, when one is pointed at. Thousands of files written by other people are
    // the part of this suite that finds what hand-written cases do not.
    if (argument_count > 1)
    {
        uint32_t files = 0;
        uint32_t failures = 0;
        _sweep(arguments[1], &allocator, &files, &failures);
        printf("sweep %s: %u file(s), %u failure(s)\n", arguments[1], files, failures);
        g_checks++;
        if (failures || files == 0)
        {
            g_failures++;
            printf("FAIL: the sweep found %u failure(s) in %u file(s)\n", failures, files);
        }
    }

    CHECK(tracking_check(&tracking));
    tracking_stats_t stats = tracking_stats(&tracking);
    CHECK(stats.live_count == 0);
    CHECK(stats.canary_failures == 0 && stats.unknown_frees == 0); // a block freed written past its end, or a free of one never given
    if (stats.live_count)
    {
        tracking_report(&tracking, log_level_t::error);
    }
    tracking_free(&tracking);

    printf("pyco-svg-tests: %llu check(s), %llu failure(s)\n", (unsigned long long)g_checks, (unsigned long long)g_failures);
    test_peak_memory_print("pyco-svg-tests");
    return g_failures ? 1 : 0;
}
