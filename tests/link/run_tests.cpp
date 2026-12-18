// run_tests.cpp - the subject of the link check, and a smoke test in its own right.
//
// pyco base ships as one static library, so what an app pays for is decided by the linker rather
// than by the build: it starts at main, follows every call, and copies in only the object files it
// can reach. A sheets app calls `grid_view` and carries the data grid; it never calls
// `code_editor`, so the editor stays in the archive and never enters the binary. Measured
// on the release preset: the editor is 84 KB of machine code and the grid 64 KB, and
// `examples/ui` and `examples/files` carry **neither**, while `code_editor` carries no grid and
// `workbook` carries no editor. Nobody declared any of that and there is no configuration switch
// for it, which is the right answer - a flag per component would buy what the linker already does,
// and would cost a build matrix, `#if` blocks around public types, and a header that means
// different things in different builds.
//
// **It holds only while nothing in the always-linked core reaches those components.** One call
// from a place every app goes through - the inspector's property pane drawn with the data grid is
// the plausible one - makes every app reachable from the grid, and every game would then ship a
// spreadsheet it never draws. That would compile, pass every existing test, and look like nothing
// at all: the binaries would simply grow, and somebody would work out why a year later.
//
// So this program is a ui app that uses a broad spread of the component library and touches
// neither of those two - nor the diagram, which a node graph, a schematic and a flowchart
// carry and nothing else should - and `check.cmake` reads the symbol table of the binary it links to and
// fails the build if any of them is in it. The property is enforced rather than lucky. It cannot catch
// somebody copying twenty lines of the grid into the core by hand - only a whole component being
// dragged in, which is the failure that costs anything.
//
// Run on its own it declares its page headlessly through the software backend and exits 0, so a
// break in what it calls is a failure here rather than an obscure link error.

#include "pyco_base.h"
#include <stdio.h>
#include "../peak_memory.h" // the line at exit with the run's peak memory

using namespace pyco;

static uint32_t g_failures = 0;

#define CHECK(expression)                                                \
    do                                                                   \
    {                                                                    \
        if (!(expression))                                               \
        {                                                                \
            g_failures++;                                                \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #expression); \
        }                                                                \
    } while (0)

struct page_t // what the controls read and write: a page drawn twice must not be drawn from stack
{
    ui::tree_t catalog;
    ui::table_t listing;
    float32_t sidebar;
    char name[64];
    float32_t amount;
    color_t tint;
    date_time_t when;
    uint32_t choice;
    bool wrap;
    float64_t x[8], y[8];
};

static void _cell(void *user_data, uint32_t row_index, uint64_t row_id, uint64_t column_id, ui::table_cell_t *out)
{
    PYCO_UNUSED(user_data);
    PYCO_UNUSED(row_id);
    PYCO_UNUSED(column_id);
    out->text = row_index % 2 ? "value" : "name";
}

// A spread wide enough that the check is about the core rather than about one control: the chrome
// strips, a split pane, a tree, a table, the fields, the pickers, a dropdown, a chart and the game
// family. Everything here is something an app with no use for a code editor or a spreadsheet might
// still reasonably draw - which is the point, since those are the apps that must not pay for them.
static void _declare(ui::builder_t frame, page_t *page)
{
    using namespace ui;
    begin_box(frame, {.id = "page", .width = grow(), .height = grow(), .direction = direction_t::column});

    begin_titlebar(frame);
    ui::text(frame, "link check");
    end_titlebar(frame);

    begin_toolbar(frame);
    button(frame, "Open");
    separator(frame);
    checkbox(frame, "Wrap", &page->wrap);
    end_toolbar(frame);

    const pane_options_t split = {.split = split_axis_t::columns, .size = &page->sidebar, .minimum_first = 180.0f, .minimum_second = 240.0f};
    begin_pane(frame, "workspace", split);
    tree_node_t nodes[3] = {
        {.id = 1, .depth = 0, .label = "assets", .has_children = true},
        {.id = 2, .depth = 1, .label = "sprite.png"},
        {.id = 3, .depth = 1, .label = "theme.pdoc"},
    };
    tree_view(frame, &page->catalog, nodes, PYCO_COUNT_OF(nodes));
    split_next(frame, split);

    static const table_column_t COLUMNS[] = {
        {.id = 1, .label = "name"},
        {.id = 2, .label = "value", .width = 120.0f, .right_aligned = true},
    };
    uint64_t rows[4] = {1, 2, 3, 4};
    table_view(frame, &page->listing, COLUMNS, PYCO_COUNT_OF(COLUMNS), rows, PYCO_COUNT_OF(rows),
               {.height = 160.0f, .striped = true, .gridlines = true, .cell = _cell});

    // the fields, the pickers and a menu: what a settings pane is made of
    text_field(frame, "Name", page->name, sizeof(page->name));
    slider(frame, "Amount", &page->amount);
    color_field(frame, "Tint", &page->tint);
    date_field(frame, "When", &page->when);
    static const char *const CHOICES[] = {"one", "two"};
    dropdown(frame, "Choice", CHOICES, PYCO_COUNT_OF(CHOICES), &page->choice);

    // a chart, and one control of the game family
    chart_t chart = {};
    if (begin_chart(frame, &chart, {.crosshair = true}))
    {
        series_t line = {.x = channel(page->x), .y = channel(page->y), .count = PYCO_COUNT_OF(page->x), .ordered = true};
        chart_line(frame, &chart, line, {.style = {.label = "series"}});
        end_chart(frame, &chart);
    }
    game::label(frame, "Play");

    end_pane(frame);

    begin_statusbar(frame);
    ui::text(frame, "ready");
    end_statusbar(frame);

    end_box(frame); // page
}

int main(int argument_count, char **arguments)
{
    PYCO_UNUSED(argument_count);
    PYCO_UNUSED(arguments);
    if (!application::init({}))
    {
        printf("pyco-link-tests: application::init failed\n");
        return 1;
    }
    ui::context_t context = ui::create({.backend = ui::backend_t::software, .size = {900.0f, 600.0f}, .scale = 1.0f});
    CHECK(ui::is_valid(context));
    page_t page = {};
    page.sidebar = 220.0f;
    page.amount = 0.5f;
    page.tint = {1.0f, 0.5f, 0.25f, 1.0f};
    snprintf(page.name, sizeof(page.name), "pyco base");
    for (uint32_t index = 0; index < PYCO_COUNT_OF(page.x); index++)
    {
        page.x[index] = (float64_t)index;
        page.y[index] = (float64_t)((index * 7) % 5);
    }
    // Two frames: input is resolved against the previous one, so a single frame never runs the
    // resolve at all.
    for (uint32_t index = 0; index < 2 && ui::is_valid(context); index++)
    {
        ui::builder_t frame = ui::begin(context);
        _declare(frame, &page);
        ui::end(frame);
    }
    ui::destroy(context);
    application::shutdown();
    printf("pyco-link-tests: %u failure(s)\n", g_failures);
    test_peak_memory_print("pyco-link-tests");
    return g_failures ? 1 : 0;
}
