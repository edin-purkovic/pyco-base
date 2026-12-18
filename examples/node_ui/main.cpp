// node_ui - a node tree and a state machine over `ui::game`, to stop theorising.
//
// The question this example exists to answer is not "does the family work" - the family's cases and
// its three golden pages answer that - but **is the family declarable from data**. Three rules of
// the family claim it is: every options struct is plain values with no callback, every
// control takes an `id` the caller may choose, and every value is the caller's with an event
// record coming back. This is those rules cashed in: a Godot-flavoured tree of plain nodes, one
// walker that turns a node into a control, and a three-state machine whose transitions read the
// events the walker wrote down. The frame is `_declare_node(frame, &walk, machine.root[state])`
// and nothing else - no show, no hide, no sync.
//
// Deliberately primitive: no editor, no file, the tree built in code. What matters is the *shape*
// of what an editor would load - a flat array with parent links, a kind per control, the library's
// own options struct held verbatim, and values that live in the game's state and are pointed at by
// index. If the walker had needed a callback, an id it could not choose, or an event the record
// did not carry, that would have been a defect in the family and fixed there. What it did need is in
// the report at the bottom of this comment.
//
//   node_ui                                        the adventure skin, gpu backend
//   node_ui --flat                                 the family's flat defaults instead
//   node_ui --software                             the shapes rasteriser; the only backend in the nographics build
//   node_ui --state title|playing|paused           the screen to open on
//   node_ui --screenshot out.png [--frames N]      save the window after N frames (default 8) and quit
//   node_ui --theme <file.pdoc>                     a theme document over the preset
//   node_ui --inspect                              the core's inspector over it
//   node_ui --track-memory --close-after N         exit 1 on a leak
//   node_ui --selftest                             drive the machine headlessly; exit 0 on pass
//
// On `application::run`, at rest until there is a reason to draw: a key or a pad's button moves the
// machine, and what animates on a screen asks for its own frames. It keeps the gamepads - it is a
// pad's screen.
//
// **What the walker needed that a node could not already say**:
//
//  - nothing that would have been a family change. No callback appears in any options struct (the
//    static_assert below is the compiler's word for it), every control took the id the walker gave
//    it, every value the machine wanted to own was already a pointer, and every transition the
//    machine needed was already a field of `event_t` or `list_event_t`.
//  - three things a node carries *beside* the options struct, none of them a defect: a control's
//    **label** is its first argument rather than an option (it is the control's identity, as it is
//    everywhere in this library), a slider's **range** is two arguments, and a sprite's **size** is
//    one. A tree editor holds them in the node, which is what `node_t::text`, `minimum` /
//    `maximum` and `layout.width` / `height` are.
//  - **a slot** asked nothing new either, and it is the kind most likely to
//    have: what is carried from it is a format and bytes, what it takes is a list of formats, and
//    all of it is plain values in the options struct - no provider, no callback. What a slot
//    *holds* is the game's, pointed at by index like every other value, and a put-down is the
//    game changing two of its values on the slot's `dropped` - read off the event slot, as every
//    transition here is.
//  - the one thing the tree genuinely cannot say is **"east pauses the game"**, and that is right:
//    while the HUD is up nothing has the keyboard, so there is no control for the chord to route
//    to. A pause button belongs to the game loop and not to a component - this example reads it
//    with `application::key_pressed` and `application::gamepad_button`, gated on
//    `ui::wants_keyboard`, which is what every game does and what `examples/game_ui` will do.

#include "pyco_base.h"
#include "pyco_sdl.h" // --selftest pushes real key events, so the whole chain is exercised: SDL -> application -> the ui's hook -> the resolve
#include <string.h>
#include <stdlib.h>

using namespace pyco;

constexpr uint32_t MAXIMUM_NODES = 96;
constexpr uint32_t PATH_CAPACITY = 96;
constexpr uint32_t VALUE_SLOTS = 6;
constexpr const char *SHEET_NAME = "adventure";

// ---- the tree -------------------------------------------------------------------------------

enum class node_kind_t : uint32_t
{
    panel = 0, // a container; every kind below may be a child of one
    label,
    banner, // a title plate over the panel it heads: absolute, out of the flow, so a tree says it as an ordinary child
    button,
    toggle,
    slider,
    progress,
    bar,
    counter,
    sprite,
    list, // a container too, and the only one whose children are a different kind
    row,
    tabs,
    spacer,
    slot, // a place a thing lies in, and both ends of a carry: picked up from it, put down on it
};

// A size an editor can hold: `extent_t` itself would do, but it carries a device-pixel flag and
// two bounds that mean nothing in a tree, and a node file should say the four things it means.
enum class size_kind_t : uint32_t
{
    fit = 0,
    fixed,
    grow,
    percent,
};
struct extent_spec_t
{
    size_kind_t kind;
    float32_t value;
};

// The `box_t` subset a node carries. The family's own options already hold `width` and `height`
// for the controls that have them, so the walker writes these *into* the options rather than
// beside them - which is the test: a layout an editor states has to reach the library through the
// options struct and nowhere else.
struct layout_t
{
    extent_spec_t width, height;
    float32_t gap, padding;
    ui::alignment_t align_x, align_y;
    bool row; // a panel's direction
};

// The node's options are the **library's own struct**, held verbatim. That is the strongest form
// rule 1 can take: not a parallel description of a control, the control's own record, copied.
union options_t
{
    ui::game::panel_options_t panel;
    ui::game::label_options_t label;
    ui::game::banner_options_t banner;
    ui::game::button_options_t button;
    ui::game::toggle_options_t toggle;
    ui::game::slider_options_t slider;
    ui::game::progress_options_t progress;
    ui::game::bar_options_t bar;
    ui::game::counter_options_t counter;
    ui::game::list_options_t list;
    ui::game::row_options_t row;
    ui::game::tabs_options_t tabs;
    ui::game::slot_options_t slot;
};

struct node_t
{
    node_kind_t kind;
    const char *name;   // the node's own name; the path is what its id is built from
    int32_t parent;     // -1 = a root
    const char *text;   // what the control is *called*: its first argument, never an option
    int32_t value;      // an index into the game's values, or -1 - the tree never holds a value
    float32_t minimum;  // a slider's range, which is two arguments rather than options
    float32_t maximum;  //
    float32_t constant; // a progress bar's fraction when nothing drives it; a sprite's square size
    const char *sprite; // a qualified sprite name for the kinds that draw one
    layout_t layout;
    options_t options;
};

// "No callback, plain values" said to the compiler - for the node's own records and for every one
// of the library's the union holds, which is what makes a node file possible at all.
static_assert(__is_trivially_copyable(node_t), "a node must be a record an editor can hold and copy");
static_assert(__is_trivially_copyable(options_t), "every control's options must be plain values");
static_assert(__is_trivially_copyable(layout_t), "a layout record must be plain values");
static_assert(__is_trivially_copyable(ui::game::event_t), "the event record must be plain values");
static_assert(__is_trivially_copyable(ui::game::list_event_t), "the list's event record must be plain values");
static_assert(__is_trivially_copyable(ui::game::slot_event_t), "the slot's event record must be plain values");

struct tree_t
{
    node_t nodes[MAXIMUM_NODES];
    char paths[MAXIMUM_NODES][PATH_CAPACITY]; // "title/menu/start": the id the walker gives the control
    uint32_t count;
};

// Appended with its parent's index, which is the only thing a flat tree needs - the dock tree and
// the property grid are the same shape. The path is built once here rather than per frame.
static uint32_t _add(tree_t *tree, int32_t parent, const node_t &node)
{
    if (tree->count >= MAXIMUM_NODES)
    {
        return MAXIMUM_NODES - 1;
    }
    uint32_t index = tree->count++;
    tree->nodes[index] = node;
    tree->nodes[index].parent = parent;
    if (parent >= 0)
    {
        snprintf(tree->paths[index], PATH_CAPACITY, "%s/%s", tree->paths[parent], node.name ? node.name : "node");
    }
    else
    {
        snprintf(tree->paths[index], PATH_CAPACITY, "%s", node.name ? node.name : "node");
    }
    return index;
}

// ---- the game's values ------------------------------------------------------------------------
// Never in the tree. A node points at one by index, which is what lets the same subtree be
// declared against a different save file without touching a node.

struct game_state_t
{
    bool flags[VALUE_SLOTS];
    float32_t numbers[VALUE_SLOTS];
    uint32_t indices[VALUE_SLOTS]; // a tab strip's selection - and what a slot holds: a thing's number, 0 = nothing
    float32_t health;
    int64_t score;
};

// What a slot may hold, by number: the game's table, not the tree's. A slot node points at a
// value and the value names one of these, so the same belt is drawn over another save file
// without touching a node.
struct thing_t
{
    const char *name;
    const char *sprite; // qualified, for a skinned screen
    const char *figure; // a built-in figure's name, for one that is not
};
static const thing_t THINGS[] = {{nullptr, nullptr, nullptr}, {"Star", "adventure/minimap_icon_star_yellow", "pin"}, {"Jewel", "adventure/minimap_icon_jewel_red", "lock"}};
// What is carried from a slot: **where the thing lies** - the index of the value - in a format
// of the game's own. A put-down is then two values changing places.
static constexpr application::format_name_t THING_FORMAT = application::own_format("node-ui-value");
static const char *const THING_TAKES[1] = {THING_FORMAT.text};

// ---- the state machine --------------------------------------------------------------------

enum class screen_t : uint32_t
{
    title = 0,
    playing,
    paused,
};
constexpr uint32_t SCREEN_COUNT = 3;
static const char *const SCREEN_NAMES[SCREEN_COUNT] = {"title", "playing", "paused"};

struct machine_t
{
    screen_t screen;
    uint32_t root[SCREEN_COUNT];      // the node each state declares, and the whole of what a state is
    uint32_t first_row[SCREEN_COUNT]; // where the cursor goes when the screen arrives; MAXIMUM_NODES = nowhere
    uint32_t start_row, resume_row, quit_title, quit_paused, paused_menu;
    uint32_t belt_first, belt_second; // two of the paused screen's slots, for --selftest
    bool arrived;                     // the screen changed last frame: put the cursor on its first row
    bool quit;
};

// ---- the walker -------------------------------------------------------------------------------

struct walk_t
{
    const tree_t *tree;
    game_state_t *values;
    ui::game::event_t events[MAXIMUM_NODES];     // one slot per node: what the control reported this frame
    ui::game::list_event_t lists[MAXIMUM_NODES]; // ... and the list's own record, for the list nodes
    ui::game::slot_event_t slots[MAXIMUM_NODES]; // ... and the slot's, for the slot nodes
    uint64_t ids[MAXIMUM_NODES];                 // the element the node became, so the machine can put the cursor on one
    bool skinned;
};

static ui::extent_t _extent(const extent_spec_t &spec)
{
    switch (spec.kind)
    {
    case size_kind_t::fixed:
        return ui::fixed(spec.value);
    case size_kind_t::grow:
        return ui::grow(spec.value > 0.0f ? spec.value : 1.0f);
    case size_kind_t::percent:
        return ui::percent(spec.value);
    case size_kind_t::fit:
    default:
        return ui::fit();
    }
}

static bool _states_value(const walk_t *walk, int32_t slot)
{
    return slot >= 0 && slot < (int32_t)VALUE_SLOTS && walk->values;
}

static void _declare_node(ui::builder_t frame, walk_t *walk, uint32_t index, ui::game::list_t *list);

static void _declare_children(ui::builder_t frame, walk_t *walk, uint32_t parent, ui::game::list_t *list)
{
    const tree_t *tree = walk->tree;
    for (uint32_t index = 0; index < tree->count; index++)
    {
        if (tree->nodes[index].parent == (int32_t)parent)
        {
            _declare_node(frame, walk, index, list);
        }
    }
}

// One node into one control. Everything it needs is in the node: the kind picks the call, the
// options struct goes through untouched but for the layout fields, the path is the id, the value
// is an index into the game's state, and what comes back goes into the node's own slot.
static void _declare_node(ui::builder_t frame, walk_t *walk, uint32_t index, ui::game::list_t *list)
{
    using namespace ui;
    const node_t &node = walk->tree->nodes[index];
    const char *path = walk->tree->paths[index];
    game_state_t *values = walk->values;
    walk->events[index] = {};
    switch (node.kind)
    {
    case node_kind_t::panel:
    {
        game::panel_options_t options = node.options.panel;
        options.id = path;
        options.width = _extent(node.layout.width);
        options.height = _extent(node.layout.height);
        options.direction = node.layout.row ? direction_t::row : direction_t::column;
        options.gap = node.layout.gap > 0.0f ? points(node.layout.gap) : length_t{};
        options.padding = node.layout.padding > 0.0f ? edges(node.layout.padding) : edges_t{};
        options.align_x = node.layout.align_x;
        options.align_y = node.layout.align_y;
        game::begin_panel(frame, options);
        walk->ids[index] = element_id(frame, last(frame));
        _declare_children(frame, walk, index, nullptr);
        game::end_panel(frame);
        break;
    }
    case node_kind_t::banner:
    {
        // A banner is an ordinary child in the tree and an absolute one on the screen: the family
        // places it, so a tree that wants a title plate over a panel says one node and no layout.
        game::banner_options_t options = node.options.banner;
        options.id = path;
        options.width = _extent(node.layout.width);
        game::banner(frame, node.text ? node.text : "", options);
        walk->ids[index] = element_id(frame, last(frame));
        break;
    }
    case node_kind_t::label:
    {
        game::label_options_t options = node.options.label;
        options.id = path;
        options.width = _extent(node.layout.width);
        game::label(frame, node.text ? node.text : "", options);
        walk->ids[index] = element_id(frame, last(frame));
        break;
    }
    case node_kind_t::button:
    {
        game::button_options_t options = node.options.button;
        options.id = path;
        options.width = _extent(node.layout.width);
        options.height = _extent(node.layout.height);
        options.sprite = node.sprite;
        walk->events[index] = game::button(frame, node.text ? node.text : "", options);
        walk->ids[index] = element_id(frame, last(frame));
        break;
    }
    case node_kind_t::toggle:
    {
        game::toggle_options_t options = node.options.toggle;
        options.id = path;
        bool *flag = _states_value(walk, node.value) ? &values->flags[node.value] : nullptr;
        bool scratch = false;
        walk->events[index] = game::toggle(frame, node.text ? node.text : "", flag ? flag : &scratch, options);
        walk->ids[index] = element_id(frame, last(frame));
        break;
    }
    case node_kind_t::slider:
    {
        game::slider_options_t options = node.options.slider;
        options.id = path;
        options.width = _extent(node.layout.width);
        float32_t scratch = 0.0f;
        float32_t *number = _states_value(walk, node.value) ? &values->numbers[node.value] : &scratch;
        walk->events[index] = game::slider(frame, node.text ? node.text : "", number, node.minimum, node.maximum, options);
        walk->ids[index] = element_id(frame, last(frame));
        break;
    }
    case node_kind_t::progress:
    {
        game::progress_options_t options = node.options.progress;
        options.id = path;
        options.width = _extent(node.layout.width);
        float32_t fraction = _states_value(walk, node.value) ? values->numbers[node.value] : node.constant;
        game::progress(frame, fraction, options);
        walk->ids[index] = element_id(frame, last(frame));
        break;
    }
    case node_kind_t::bar:
    {
        game::bar_options_t options = node.options.bar;
        options.id = path;
        options.width = _extent(node.layout.width);
        float32_t fraction = node.value >= 0 ? values->health : node.constant;
        game::bar(frame, fraction, options);
        walk->ids[index] = element_id(frame, last(frame));
        break;
    }
    case node_kind_t::counter:
    {
        game::counter_options_t options = node.options.counter;
        options.id = path;
        game::counter(frame, node.value >= 0 ? values->score : (int64_t)node.constant, options);
        walk->ids[index] = element_id(frame, last(frame));
        break;
    }
    case node_kind_t::sprite:
    {
        float32_t size = node.constant > 0.0f ? node.constant : 24.0f;
        game::sprite(frame, walk->skinned && node.sprite ? node.sprite : "", {size, size});
        walk->ids[index] = element_id(frame, last(frame));
        break;
    }
    case node_kind_t::list:
    {
        game::list_options_t options = node.options.list;
        options.id = path;
        options.width = _extent(node.layout.width);
        options.height = _extent(node.layout.height);
        options.gap = node.layout.gap > 0.0f ? points(node.layout.gap) : length_t{};
        game::list_t record = game::begin_list(frame, options);
        walk->ids[index] = element_id(frame, last(frame));
        _declare_children(frame, walk, index, &record);
        walk->lists[index] = game::end_list(frame, &record);
        break;
    }
    case node_kind_t::row:
    {
        if (!list)
        {
            break; // a row outside a list: the one coupling in the family, and the walker states it
        }
        game::row_options_t options = node.options.row;
        options.id = path;
        options.sprite = node.sprite;
        walk->events[index] = game::row(frame, list, node.text ? node.text : "", options);
        walk->ids[index] = element_id(frame, last(frame));
        break;
    }
    case node_kind_t::tabs:
    {
        game::tabs_options_t options = node.options.tabs;
        options.id = path;
        options.width = _extent(node.layout.width);
        // A tab strip's labels are a run of child nodes, read as data exactly as the rows are.
        const char *labels[8];
        uint32_t count = 0;
        for (uint32_t child = 0; child < walk->tree->count && count < PYCO_COUNT_OF(labels); child++)
        {
            if (walk->tree->nodes[child].parent == (int32_t)index)
            {
                labels[count++] = walk->tree->nodes[child].text ? walk->tree->nodes[child].text : "";
            }
        }
        uint32_t scratch = 0;
        uint32_t *selected = _states_value(walk, node.value) ? &values->indices[node.value] : &scratch;
        walk->events[index] = game::tabs(frame, labels, count, selected, options);
        walk->ids[index] = element_id(frame, last(frame));
        break;
    }
    case node_kind_t::slot:
    {
        // A slot from data: the options struct verbatim, like every kind here - what it takes is
        // a list of formats the node holds - and what it *holds* is the game's, read by index.
        // The picture is the game's table's, and what is carried from it is the index itself:
        // bytes the family copies as the slot is declared, so nothing here outlives the call.
        game::slot_options_t options = node.options.slot;
        options.id = path;
        options.width = _extent(node.layout.width);
        options.height = _extent(node.layout.height);
        uint32_t held = _states_value(walk, node.value) ? values->indices[node.value] : 0;
        if (held > 0 && held < PYCO_COUNT_OF(THINGS))
        {
            uint32_t figure = 0;
            if (walk->skinned)
            {
                options.sprite = THINGS[held].sprite;
            }
            else if (icon_index(builtin_icons(), THINGS[held].figure, &figure))
            {
                options.figures = &builtin_icons();
                options.figure = figure;
            }
            options.tooltip = THINGS[held].name;
            options.format = THING_FORMAT.text;
            options.data = &node.value;
            options.size = sizeof(node.value);
        }
        walk->slots[index] = game::slot(frame, node.text ? node.text : "", options);
        walk->events[index] = walk->slots[index].event;
        walk->ids[index] = element_id(frame, last(frame));
        break;
    }
    case node_kind_t::spacer:
    {
        if (node.layout.height.kind == size_kind_t::fixed)
        {
            spacer(frame, node.layout.height.value);
        }
        else
        {
            spacer(frame);
        }
        break;
    }
    default:
        break;
    }
}

// ---- the three screens ------------------------------------------------------------------------
// Written by hand, which is the point: this is the shape an editor's loader would produce, and
// nothing here is a call into the library. Every value is an index into `game_state_t`.

static void _build_screens(tree_t *tree, machine_t *machine)
{
    using namespace ui;
    constexpr float32_t MENU_WIDTH = 280.0f;

    // ---- title: a banner and a menu -----------------------------------------------------------
    uint32_t title = _add(tree, -1, {.kind = node_kind_t::panel, .name = "title", .layout = {.width = {size_kind_t::fixed, MENU_WIDTH}, .gap = 10.0f, .padding = 16.0f}});
    _add(tree, (int32_t)title, {.kind = node_kind_t::banner, .name = "banner", .text = "Deep Hollow"});
    _add(tree, (int32_t)title, {.kind = node_kind_t::label, .name = "subtitle", .text = "A node tree declaring ui::game"});
    uint32_t title_menu = _add(tree, (int32_t)title,
                               {.kind = node_kind_t::list,
                                .name = "menu",
                                .layout = {.width = {size_kind_t::grow, 1.0f}},
                                .options = {.list = {.wrap = true}}});
    machine->start_row = _add(tree, (int32_t)title_menu, {.kind = node_kind_t::row, .name = "start", .text = "Start"});
    _add(tree, (int32_t)title_menu, {.kind = node_kind_t::row, .name = "load", .text = "Continue", .options = {.row = {.detail = "3 saves"}}});
    machine->quit_title = _add(tree, (int32_t)title_menu, {.kind = node_kind_t::row, .name = "quit", .text = "Quit"});

    // ---- playing: the screen that is only layout ----------------------------------------------
    // No control at all - two columns of panels, labels, a live bar and a counter - which is the
    // case that asks: whether a screen the family did not anticipate needs anything the
    // nodes cannot say. It does not.
    uint32_t hud = _add(tree, -1, {.kind = node_kind_t::panel, .name = "hud", .layout = {.gap = 12.0f, .padding = 12.0f, .align_y = alignment_t::stretch, .row = true}});
    uint32_t left = _add(tree, (int32_t)hud, {.kind = node_kind_t::panel, .name = "vitals", .layout = {.width = {size_kind_t::fixed, 240.0f}, .gap = 6.0f, .padding = 12.0f}});
    _add(tree, (int32_t)left, {.kind = node_kind_t::label, .name = "name", .text = "Torchbearer", .options = {.label = {.style = "game.text.title"}}});
    _add(tree, (int32_t)left, {.kind = node_kind_t::label, .name = "health caption", .text = "Health"});
    _add(tree, (int32_t)left, {.kind = node_kind_t::bar, .name = "health", .value = 0, .layout = {.width = {size_kind_t::grow, 1.0f}}, .options = {.bar = {.pulse_below = 0.3f}}});
    _add(tree, (int32_t)left, {.kind = node_kind_t::label, .name = "stamina caption", .text = "Stamina"});
    _add(tree, (int32_t)left, {.kind = node_kind_t::progress, .name = "stamina", .value = 1, .layout = {.width = {size_kind_t::grow, 1.0f}}, .options = {.progress = {.no_ghost = true}}});

    uint32_t right = _add(tree, (int32_t)hud, {.kind = node_kind_t::panel, .name = "haul", .layout = {.width = {size_kind_t::fixed, 220.0f}, .gap = 6.0f, .padding = 12.0f}});
    _add(tree, (int32_t)right, {.kind = node_kind_t::label, .name = "caption", .text = "Recovered"});
    uint32_t coins = _add(tree, (int32_t)right, {.kind = node_kind_t::panel, .name = "coins", .layout = {.width = {size_kind_t::grow, 1.0f}, .gap = 8.0f, .align_y = alignment_t::center, .row = true}, .options = {.panel = {.style = "game.panel.inset"}}});
    _add(tree, (int32_t)coins, {.kind = node_kind_t::sprite, .name = "coin", .constant = 20.0f, .sprite = "adventure/minimap_icon_star_yellow"});
    _add(tree, (int32_t)coins, {.kind = node_kind_t::counter, .name = "score", .value = 0});
    _add(tree, (int32_t)right, {.kind = node_kind_t::label, .name = "hint", .text = "Escape or east to pause"});

    // ---- paused: every remaining kind ---------------------------------------------------------
    uint32_t paused = _add(tree, -1, {.kind = node_kind_t::panel, .name = "paused", .layout = {.width = {size_kind_t::fixed, MENU_WIDTH}, .gap = 10.0f, .padding = 16.0f}});
    _add(tree, (int32_t)paused, {.kind = node_kind_t::label, .name = "banner", .text = "Paused", .options = {.label = {.style = "game.text.title"}}});
    uint32_t tabs = _add(tree, (int32_t)paused,
                         {.kind = node_kind_t::tabs, .name = "tabs", .value = 0, .layout = {.width = {size_kind_t::grow, 1.0f}}, .options = {.tabs = {.stretch = true}}});
    _add(tree, (int32_t)tabs, {.kind = node_kind_t::label, .name = "game", .text = "Game"});
    _add(tree, (int32_t)tabs, {.kind = node_kind_t::label, .name = "audio", .text = "Audio"});
    _add(tree, (int32_t)paused, {.kind = node_kind_t::toggle, .name = "sound", .text = "Sound", .value = 0});
    _add(tree, (int32_t)paused, {.kind = node_kind_t::slider, .name = "volume", .text = "##volume", .value = 2, .minimum = 0.0f, .maximum = 100.0f});
    machine->paused_menu = _add(tree, (int32_t)paused,
                                {.kind = node_kind_t::list,
                                 .name = "menu",
                                 .layout = {.width = {size_kind_t::grow, 1.0f}},
                                 .options = {.list = {.wrap = true, .cancel = true}}});
    machine->resume_row = _add(tree, (int32_t)machine->paused_menu, {.kind = node_kind_t::row, .name = "resume", .text = "Resume"});
    _add(tree, (int32_t)machine->paused_menu, {.kind = node_kind_t::row, .name = "options", .text = "Options", .options = {.row = {.disabled = true}}});
    machine->quit_paused = _add(tree, (int32_t)machine->paused_menu, {.kind = node_kind_t::row, .name = "quit", .text = "Leave the dungeon"});
    // A belt of three slots: two things and an empty place, each node an index into the game's
    // values and the formats it takes. Carried between them with a drag, a click or the pad.
    _add(tree, (int32_t)paused, {.kind = node_kind_t::label, .name = "belt caption", .text = "Belt"});
    uint32_t belt = _add(tree, (int32_t)paused, {.kind = node_kind_t::panel, .name = "belt", .layout = {.gap = 6.0f, .padding = 6.0f, .row = true}, .options = {.panel = {.style = "game.panel.inset"}}});
    const extent_spec_t side = {size_kind_t::fixed, 48.0f};
    machine->belt_first = _add(tree, (int32_t)belt, {.kind = node_kind_t::slot, .name = "first", .text = "##first", .value = 1, .layout = {.width = side, .height = side}, .options = {.slot = {.takes = THING_TAKES, .take_count = 1}}});
    machine->belt_second = _add(tree, (int32_t)belt, {.kind = node_kind_t::slot, .name = "second", .text = "##second", .value = 2, .layout = {.width = side, .height = side}, .options = {.slot = {.takes = THING_TAKES, .take_count = 1}}});
    _add(tree, (int32_t)belt, {.kind = node_kind_t::slot, .name = "third", .text = "##third", .value = 3, .layout = {.width = side, .height = side}, .options = {.slot = {.takes = THING_TAKES, .take_count = 1}}});

    machine->root[(uint32_t)screen_t::title] = title;
    machine->root[(uint32_t)screen_t::playing] = hud;
    machine->root[(uint32_t)screen_t::paused] = paused;
    machine->first_row[(uint32_t)screen_t::title] = machine->start_row;
    machine->first_row[(uint32_t)screen_t::playing] = MAXIMUM_NODES;
    machine->first_row[(uint32_t)screen_t::paused] = machine->resume_row;
    machine->arrived = true;
}

// The whole of the transition table, and every one of its inputs is an event slot the walker
// filled. Nothing here asks a control anything; nothing here is a callback.
static void _advance(machine_t *machine, const walk_t *walk, bool pause_pressed)
{
    screen_t was = machine->screen;
    switch (machine->screen)
    {
    case screen_t::title:
        if (walk->events[machine->start_row].chosen)
        {
            machine->screen = screen_t::playing;
        }
        else if (walk->events[machine->quit_title].chosen)
        {
            machine->quit = true;
        }
        break;
    case screen_t::playing:
        if (pause_pressed)
        {
            machine->screen = screen_t::paused;
        }
        break;
    case screen_t::paused:
        if (walk->events[machine->resume_row].chosen || walk->lists[machine->paused_menu].cancelled)
        {
            machine->screen = screen_t::playing;
        }
        else if (walk->events[machine->quit_paused].chosen)
        {
            machine->screen = screen_t::title;
        }
        break;
    default:
        break;
    }
    machine->arrived = machine->screen != was;
}

// A put-down, carried out by what took it: the two slots' values change places. Read off the
// event slots the walker filled, as every transition is - the tree holds no value, and nothing
// here is a callback. A slot is told `dropped` with the bytes its source was declared with,
// which here are the index of the value the thing lay in.
static void _carry(const walk_t *walk, game_state_t *values)
{
    const tree_t *tree = walk->tree;
    for (uint32_t index = 0; index < tree->count; index++)
    {
        const ui::game::slot_event_t &event = walk->slots[index];
        if (tree->nodes[index].kind != node_kind_t::slot || !event.dropped || !event.drop.data || event.drop.size != sizeof(int32_t))
        {
            continue;
        }
        int32_t from = -1;
        memcpy(&from, event.drop.data, sizeof(from));
        int32_t onto = tree->nodes[index].value;
        if (from >= 0 && from < (int32_t)VALUE_SLOTS && onto >= 0 && onto < (int32_t)VALUE_SLOTS && from != onto)
        {
            uint32_t was = values->indices[onto];
            values->indices[onto] = values->indices[from];
            values->indices[from] = was;
        }
    }
}

// ---- the skin ---------------------------------------------------------------------------------
// One `set_style` per family name out of a sprite sheet document, which is what an app writes.
// A name the sheet has no sprite for is left unset and falls through to the flat default.

struct skin_entry_t
{
    const char *style;
    const char *sprite;
};

static const skin_entry_t SKIN[] = {
    {"game.panel", "panel_brown"},
    {"game.panel.inset", "panel_brown_dark"},
    {"game.button", "button_brown"},
    {"game.button.primary", "button_red"},
    {"game.toggle", "checkbox_brown_empty"},
    {"game.toggle.checked", "checkbox_brown_checked"},
    {"game.slider.track", "progress_blue_border"},
    {"game.slider.fill", "progress_blue"},
    {"game.slider.handle", "checkbox_brown_empty"},
    {"game.progress.track", "panel_brown_dark"}, // a brown well rather than the blue shell the slider uses: a fill has to be legible *against* its track, and progress_blue on progress_blue_border is blue on blue
    {"game.progress.fill", "progress_blue"},
    {"game.progress.ghost", "progress_red"},
    {"game.list.row", "button_grey"},
    {"game.list.cursor", "minimap_arrow_b"},
    {"game.tab", "button_grey"},
    {"game.tab.selected", "button_brown"},
    {"game.tooltip", "panel_grey_bolts"},
    {"game.dialog", "panel_grey_bolts_dark"},
    {"game.slot", "panel_brown_dark"},
};

static void _apply_skin(ui::context_t panel, const ui::sheet_t &sheet)
{
    for (uint32_t index = 0; index < PYCO_COUNT_OF(SKIN); index++)
    {
        if (!ui::sheet_find(sheet, SKIN[index].sprite))
        {
            continue;
        }
        char qualified[128];
        snprintf(qualified, sizeof(qualified), "%s/%s", SHEET_NAME, SKIN[index].sprite);
        ui::named_style_t style = {};
        style.normal.fill = ui::sprite_paint(panel, qualified);
        bool carries_text = strcmp(SKIN[index].style, "game.panel") == 0 || strcmp(SKIN[index].style, "game.button") == 0 ||
                            strcmp(SKIN[index].style, "game.button.primary") == 0;
        if (carries_text)
        {
            // A skin says its text look once, on a container and on the faces that carry a label;
            // `style_t`'s inherited fields take it down from there, which is why `game.text` is
            // left unset - set, it would override the sheets painted in another color.
            style.normal.text = ui::solid({0.26f, 0.17f, 0.09f, 1.0f});
        }
        if (strcmp(SKIN[index].style, "game.button") == 0)
        {
            // The adventure pack ships no hover or pressed art, so a button's states are a
            // **tint**: the region, the insets and the fits come from `normal` and the variant
            // says only what differs, which is what the field-by-field paint merge is for.
            ui::paint_t tint = {};
            tint.kind = ui::paint_kind_t::image;
            tint.color = {0.82f, 0.82f, 0.82f, 1.0f};
            style.active.fill = tint;
            tint.color = {1.0f, 0.95f, 0.72f, 1.0f};
            style.focused.fill = tint;
            tint.color = {1.0f, 1.0f, 1.0f, 0.45f};
            style.disabled.fill = tint;
        }
        if (strcmp(SKIN[index].style, "game.slot") == 0)
        {
            // A slot's states are a tint too, and they are what a carry is read from: at rest a
            // shade under the art, so that lit - under the pointer, or under a carried thing it
            // would take - is the art as drawn; darker where its thing is in the hand; gold
            // under the cursor.
            ui::paint_t tint = {};
            tint.kind = ui::paint_kind_t::image;
            tint.color = {0.80f, 0.80f, 0.80f, 1.0f};
            style.normal.fill = ui::merge_paint(style.normal.fill, tint);
            tint.color = {1.0f, 1.0f, 1.0f, 1.0f};
            style.hovered.fill = tint;
            tint.color = {0.55f, 0.55f, 0.55f, 1.0f};
            style.active.fill = tint;
            tint.color = {1.0f, 0.80f, 0.35f, 1.0f};
            style.focused.fill = tint;
        }
        if (strcmp(SKIN[index].style, "game.list.row") == 0)
        {
            // The other half of the same idea: a state may be a different **region** rather than a
            // tint of the same one, and `blend_style` takes an identity whole from the nearer end
            // for exactly that reason. The cursor's row is a different plate entirely.
            char focused_sprite[128];
            snprintf(focused_sprite, sizeof(focused_sprite), "%s/button_brown", SHEET_NAME);
            style.focused.fill = ui::sprite_paint(panel, focused_sprite);
            ui::paint_t faded = {};
            faded.kind = ui::paint_kind_t::image;
            faded.color = {1.0f, 1.0f, 1.0f, 0.4f};
            style.disabled.fill = faded;
        }
        ui::set_style(panel, SKIN[index].style, style);
    }
}

// ---- the frame --------------------------------------------------------------------------------

static void _declare_frame(ui::builder_t frame, walk_t *walk, machine_t *machine)
{
    using namespace ui;
    // The screen is centred in the window, which is the one thing the tree does not say: where a
    // root goes is the game's, not the screen's.
    begin_box(frame, {.width = grow(), .height = grow(), .align_x = alignment_t::center, .align_y = alignment_t::center, .padding = edges(16.0f)});
    _declare_node(frame, walk, machine->root[(uint32_t)machine->screen], nullptr);
    end_box(frame);
    // What is carried, drawn where it is: once, after the screen, whatever the screen is. It
    // declares nothing unless a thing from a slot is in flight.
    game::hand(frame, {.size = 48.0f});
    // A menu arrives with its cursor on the first row, as every game's does. The id is the one the
    // walker gave the node last frame, so this is a request about a node and not about a control.
    uint32_t row = machine->first_row[(uint32_t)machine->screen];
    if (machine->arrived && row < MAXIMUM_NODES && walk->ids[row])
    {
        focus(frame, walk->ids[row], focus_reason_t::keyboard);
    }
}

// ---- the selftest -----------------------------------------------------------------------------
// The machine driven through the whole real chain: a pushed SDL key event, application's
// translation, the ui's poll hook, the resolve. **Keys and not a pad**, and that is the library's own
// rule rather than a shortcut: the context that takes a pad is the one whose window has the
// keyboard focus, and a hidden window never has it - so a real gamepad event would be refused by
// design. South *is* Enter and east *is* Escape by the time either reaches an item, so this drives
// exactly the path a pad drives from `_resolve_key` onward.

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
    uint32_t failures;
    uint32_t checks;
};

static void _check(selftest_t *test, bool ok, const char *what)
{
    test->checks++;
    if (!ok)
    {
        test->failures++;
        log_error("node_ui selftest: %s", what);
    }
}

// ---- main -------------------------------------------------------------------------------------

// What the frame reads besides the machine's own state: the frame is a function `run` calls, so
// what was `main`'s is a struct's - the selftest's walk among it.
struct loop_t
{
    walk_t *walk;
    machine_t *machine;
    game_state_t *values;
    application::window_t window;
    ui::context_t panel;
#if !defined(PYCO_NO_GRAPHICS)
    graphics::context_t gpu;
#endif
    bool selftest;
    const char *screenshot_path;
    uint64_t screenshot_frame;
    uint32_t close_after;
    bool scripted;     // a run that is driven or counts frames: it keeps no display awake
    bool played_said;  // the screen was `playing` when the display was last said
    bool played_known; // it has been said: the first frame is no edge
    selftest_t test;
    uint32_t step;
};

static void _frame(void *user_data)
{
    loop_t *loop = (loop_t *)user_data;
    walk_t &walk = *loop->walk;
    machine_t &machine = *loop->machine;
    game_state_t &values = *loop->values;
    application::window_t window = loop->window;
    ui::context_t panel = loop->panel;
#if !defined(PYCO_NO_GRAPHICS)
    graphics::context_t gpu = loop->gpu;
#endif
    bool selftest = loop->selftest;
    const char *screenshot_path = loop->screenshot_path;
    uint64_t screenshot_frame = loop->screenshot_frame;
    uint32_t close_after = loop->close_after;
    selftest_t &test = loop->test;
    uint32_t &step = loop->step;
    ui::builder_t frame = ui::begin(panel);
    _declare_frame(frame, &walk, &machine);
    ui::end(frame);

    // A pause key is the **game loop's** and not a component's: while the HUD is up nothing
    // has the keyboard, so there is no control for the chord to route to. East is the pad's
    // twin of it, read the same way - polled, because a pad at rest would fill the queue with
    // jitter.
    //
    // Read **after** the frame, which is the part that is easy to get wrong: `wants_keyboard`
    // describes the resolve that has already run, so asked before `begin` it is last frame's
    // answer - and the frame a menu hands the keyboard back is exactly the frame a person
    // presses pause on. Asked here it is about the very key that just arrived.
    bool pause_pressed = !ui::wants_keyboard(panel) && application::key_pressed(window, application::key_t::escape);
    // ... and the pad's east behind the pad's own gate: `wants_gamepad` says the UI took the
    // pad this frame (a list answering east with `cancelled`, a row chosen by south), and a
    // game reads the pad for itself only on the frames it did not.
    for (uint32_t pad = 0; pad < application::gamepad_count() && !pause_pressed && !ui::wants_gamepad(panel); pad++)
    {
        pause_pressed = application::gamepad_button_pressed(application::gamepad_at(pad), application::gamepad_button_t::east);
    }
    _carry(&walk, &values);
    _advance(&machine, &walk, pause_pressed);
    // The display is kept awake while the game is played - a pad's input is no activity the OS
    // counts - and let sleep on the title and the pause screen; said where the screen moves between
    // the two and on the first frame. A scripted run asks for nothing.
    bool played = machine.screen == screen_t::playing;
    if (!loop->scripted && (!loop->played_known || played != loop->played_said))
    {
        application::keep_display_awake(played);
        loop->played_said = played;
        loop->played_known = true;
    }
    if (machine.quit)
    {
        application::request_quit();
    }

    if (selftest)
    {
        // One step per frame, and each one checks the state *and* the root the next frame
        // will declare - the two halves of "the frame is declare(tree[state.root]) and
        // nothing else". A key pushed on step N is resolved on step N + 1, and a **settling
        // frame** follows every transition: input is resolved at `begin` against the
        // *previous* frame's tree, so the frame after a screen change still resolves against
        // the screen that has gone. That is the core's one-frame rule rather than anything
        // this example could fix, and a game's own machine meets it too - at 60 Hz it is the
        // 16 ms between letting go of Resume and pressing pause again.
        switch (step)
        {
        case 0:
            _check(&test, machine.screen == screen_t::title, "it does not open on the title screen");
            _check(&test, machine.root[(uint32_t)machine.screen] == machine.root[0], "the title screen declares the wrong root");
            _check(&test, walk.ids[machine.start_row] != 0, "the title menu's first row was never declared");
            break;
        case 3:
            _push_key(window, application::key_t::enter, true); // south, by the time it reaches an item
            _push_key(window, application::key_t::enter, false);
            break;
        case 4:
            _check(&test, machine.screen == screen_t::playing, "south on Start did not begin the game");
            _check(&test, machine.root[(uint32_t)machine.screen] == machine.root[1], "the playing screen declares the wrong root");
            break;
        case 8:
            _push_key(window, application::key_t::escape, true); // east, by the time it reaches the game loop
            _push_key(window, application::key_t::escape, false);
            break;
        case 9:
            _check(&test, machine.screen == screen_t::paused, "east while playing did not pause");
            _check(&test, machine.root[(uint32_t)machine.screen] == machine.root[2], "the paused screen declares the wrong root");
            break;
        case 10:
            _check(&test, walk.ids[machine.resume_row] != 0, "the paused menu's first row was never declared");
            break;
        case 13:
            _push_key(window, application::key_t::enter, true);
            _push_key(window, application::key_t::enter, false);
            break;
        case 14:
            _check(&test, machine.screen == screen_t::playing, "Resume did not go back to the game");
            break;
        case 18:
            _push_key(window, application::key_t::escape, true);
            _push_key(window, application::key_t::escape, false);
            break;
        case 19:
            _check(&test, machine.screen == screen_t::paused, "the second pause did not take");
            break;
        case 23:
            // East *inside* the list this time, which the list answers itself through its own
            // `cancel` - a different path from the pause key above, and the game loop's gate
            // (`wants_keyboard`) is what keeps the two from both firing.
            _push_key(window, application::key_t::escape, true);
            _push_key(window, application::key_t::escape, false);
            break;
        case 24:
            _check(&test, machine.screen == screen_t::playing, "east on the paused list did not resume");
            break;
        // ---- the belt: a thing carried between two slot nodes, by the keys a pad is -----
        // Paused again, where the cursor arrives on Resume: two Tabs take it down the menu
        // and onto the belt's first slot, south picks the star up, a Tab carries it onto the
        // second, and south puts it down - on a slot that holds the jewel, so the two change
        // places. All of it read off the slots' own event records.
        case 28:
            _push_key(window, application::key_t::escape, true);
            _push_key(window, application::key_t::escape, false);
            break;
        case 29:
            _check(&test, machine.screen == screen_t::paused, "the third pause did not take");
            break;
        case 32:
        case 33:
            _push_key(window, application::key_t::tab, true);
            _push_key(window, application::key_t::tab, false);
            break;
        case 35:
            _check(&test, values.indices[1] == 1 && values.indices[2] == 2, "the belt changed before anything was carried");
            _push_key(window, application::key_t::enter, true); // south on the first slot: pick the star up
            _push_key(window, application::key_t::enter, false);
            break;
        case 37:
            _check(&test, walk.slots[machine.belt_first].carried, "south on a slot node did not pick its thing up");
            _push_key(window, application::key_t::tab, true); // the cursor, and the thing with it, onto the second
            _push_key(window, application::key_t::tab, false);
            break;
        case 39:
            _check(&test, walk.slots[machine.belt_first].carried && walk.slots[machine.belt_second].over, "the second slot does not offer to take what is carried onto it");
            _push_key(window, application::key_t::enter, true); // south: put it down
            _push_key(window, application::key_t::enter, false);
            break;
        case 41:
            _check(&test, values.indices[1] == 2 && values.indices[2] == 1, "a thing put down on a slot that holds another did not change places with it");
            _check(&test, !walk.slots[machine.belt_first].carried && !walk.slots[machine.belt_second].carried, "the thing is still carried after it was put down");
            break;
        case 42:
        {
            uint32_t diagnostics = 0;
            ui::diagnostics(panel, &diagnostics);
            _check(&test, diagnostics == 0, "the frame has diagnostics: a node named an element twice, or a control has no id");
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
        graphics::commands_t commands = graphics::begin_frame(gpu);
        if (!handle_is_valid(commands.handle))
        {
            return;
        }
        if (graphics::begin_window(commands, window))
        {
            graphics::pass_description_t pass = {};
            pass.color_targets[0].clear = ui::theme(panel).background;
            graphics::begin_pass(commands, pass);
            graphics::end_pass(commands);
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
        ui::present(panel, ui::theme(panel).background);
    }
    if (screenshot_path && application::frame_index() > screenshot_frame)
    {
        application::request_quit();
    }
    if (close_after && application::frame_index() >= close_after)
    {
        application::request_quit();
    }
}

int main(int argument_count, char **arguments)
{
    bool software = false;
    bool inspect = false;
    bool flat = false;
    bool selftest = false;
    bool track_memory = false;
    const char *screenshot_path = nullptr;
    const char *theme_path = nullptr;
    uint64_t screenshot_frame = 8;
    uint32_t close_after = 0;
    screen_t opening = screen_t::title;
    for (int index = 1; index < argument_count; index++)
    {
        const char *argument = arguments[index];
        if (strcmp(argument, "--software") == 0)
        {
            software = true;
        }
        else if (strcmp(argument, "--flat") == 0)
        {
            flat = true;
        }
        else if (strcmp(argument, "--inspect") == 0)
        {
            inspect = true;
        }
        else if (strcmp(argument, "--selftest") == 0)
        {
            selftest = true;
        }
        else if (strcmp(argument, "--track-memory") == 0)
        {
            track_memory = true;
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
        else if (strcmp(argument, "--state") == 0 && index + 1 < argument_count)
        {
            const char *name = arguments[++index];
            for (uint32_t screen = 0; screen < SCREEN_COUNT; screen++)
            {
                if (strcmp(name, SCREEN_NAMES[screen]) == 0)
                {
                    opening = (screen_t)screen;
                }
            }
        }
    }

    allocator_t *allocator = nullptr;
    tracking_allocator_t tracking = {};
    allocator_t tracked = {};
    if (track_memory)
    {
        tracking_init(&tracking);
        tracking_set_scope(&tracking, "node_ui");
        tracked = tracking_allocator(&tracking);
        allocator = &tracked;
    }
    allocator_t *assets = allocator ? allocator : allocator_default();

    if (!application::init({.allocator = allocator}))
    {
        log_error("%s", error());
        return 1;
    }
    application::window_t window = application::make_window({.title = "pyco base - node_ui", .width = 900, .height = 620, .hidden = selftest});
    if (!application::is_valid(window))
    {
        log_error("%s", error());
        return 1;
    }

#if defined(PYCO_NO_GRAPHICS)
    PYCO_UNUSED(software); // the software backend is the only one in this build
    ui::context_t panel = ui::create({.allocator = allocator, .window = window, .gamepad_navigation = true});
#else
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
    // **The pad is the core's**, and this is the whole of what the example does about it: south is
    // Enter, east is Escape and the d-pad walks spatial navigation, so not one node and not one
    // line of the walker knows a controller exists.
    ui::context_t panel = ui::create({.allocator = allocator, .graphics = gpu, .window = window, .gamepad_navigation = true});
#endif
    if (!ui::is_valid(panel))
    {
        log_error("%s", error());
        return 1;
    }
    ui::show_inspector(panel, inspect);
    if (theme_path)
    {
        if (!ui::theme_load(panel, theme_path))
        {
            log_error("%s", error());
        }
    }

    // The skin, from the document the game ships. Both backends: a paint carries a texture and a
    // surface, and a sheet registered both ways serves either renderer.
    ui::sheet_t sheet = {};
    shapes::surface_t sheet_image = {};
#if !defined(PYCO_NO_GRAPHICS)
    graphics::texture_t sheet_texture = {};
#endif
    bool skinned = false;
    if (!flat)
    {
        image_t picture = {};
        if (!ui::sheet_load(NODE_UI_SHEET, &sheet, assets))
        {
            log_error("%s", error());
        }
        else if (!sheet.image_path || !image_load(&picture, assets, sheet.image_path))
        {
            log_error("%s", error());
            ui::sheet_free(&sheet);
        }
        else if (shapes::surface_init(&sheet_image, assets, picture.width, picture.height))
        {
            memcpy(sheet_image.pixels, picture.pixels, (size_t)picture.width * picture.height * 4);
#if !defined(PYCO_NO_GRAPHICS)
            if (ui::backend(panel) == ui::backend_t::gpu)
            {
                sheet_texture = graphics::make_texture(gpu, {.width = sheet_image.width, .height = sheet_image.height, .data = sheet_image.pixels, .data_size = sheet_image.width * sheet_image.height * 4, .label = "adventure"});
                ui::register_sheet(panel, SHEET_NAME, &sheet, sheet_texture);
            }
            else
#endif
            {
                ui::register_sheet(panel, SHEET_NAME, &sheet, &sheet_image);
            }
            _apply_skin(panel, sheet);
            skinned = true;
        }
        image_free(&picture);
    }

    static tree_t tree = {};
    static walk_t walk = {};
    machine_t machine = {};
    game_state_t values = {};
    values.flags[0] = true;
    values.numbers[0] = 0.24f; // health: under the bar's pulse threshold, so the HUD's bar is pulsing
    values.numbers[1] = 0.62f; // stamina
    values.numbers[2] = 70.0f; // volume
    values.health = values.numbers[0];
    values.score = 1350;
    values.indices[1] = 1; // the belt: a star, a jewel and an empty place
    values.indices[2] = 2;
    _build_screens(&tree, &machine);
    machine.screen = opening;
    walk.tree = &tree;
    walk.values = &values;
    walk.skinned = skinned;

    static loop_t loop = {};
    loop.walk = &walk;
    loop.machine = &machine;
    loop.values = &values;
    loop.window = window;
    loop.panel = panel;
#if !defined(PYCO_NO_GRAPHICS)
    loop.gpu = gpu;
#endif
    loop.selftest = selftest;
    loop.screenshot_path = screenshot_path;
    loop.screenshot_frame = screenshot_frame;
    loop.close_after = close_after;
    loop.scripted = selftest || screenshot_path || close_after;
    selftest_t &test = loop.test;
    int32_t result = 0;
    // At rest until there is a reason to draw, at every level: a screen of this
    // machine changes on a key or a pad's button, and what animates on it - the HUD's bar under its
    // pulse threshold - asks for its own frames. A run that counts frames or drives a hidden window
    // says no pacing of its own (decision 9).
    if (!screenshot_path && !close_after && !selftest)
    {
        application::set_pacing({.foreground = application::pacing_on_demand(), .background = application::pacing_on_demand(), .unseen = application::pacing_on_demand()});
    }
    application::run(_frame, &loop);

    if (selftest)
    {
        printf("node_ui selftest: %u check(s), %u failure(s)\n", test.checks, test.failures);
        result = test.failures ? 1 : 0;
    }

    ui::destroy(panel);
    shapes::surface_free(&sheet_image);
    ui::sheet_free(&sheet);
#if !defined(PYCO_NO_GRAPHICS)
    if (graphics::is_valid(gpu))
    {
        graphics::destroy(gpu);
    }
#endif
    application::destroy(window);
    application::shutdown();
    if (track_memory)
    {
        tracking_stats_t stats = tracking_stats(&tracking);
        log_info("node_ui: %llu live block(s), %llu byte(s); peak %llu", (unsigned long long)stats.live_count, (unsigned long long)stats.live_bytes,
                 (unsigned long long)stats.peak_bytes);
        result = (!tracking_check(&tracking) || stats.live_count != 0) ? 1 : result;
        tracking_free(&tracking);
    }
    return result;
}
